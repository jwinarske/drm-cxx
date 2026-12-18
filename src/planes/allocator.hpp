// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "../core/property_store.hpp"
#include "layer.hpp"
#include "matching.hpp"
#include "plane_registry.hpp"

#include <drm-cxx/detail/expected.hpp>
#include <drm-cxx/detail/span.hpp>
#include <drm-cxx/fmt/format_mod.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace drm {
class Device;
class AtomicRequest;
}  // namespace drm

namespace drm::planes {

/// Power-aware placement bonus for a buffer's modifier bandwidth class:
/// Compression → 2, Tiling → 1, Linear → 0. Folded into `score_pair` so the
/// matcher keeps compressed/tiled layers on planes (compositing them costs a GPU
/// decompress) and composites the cheap LINEAR ones when planes are contested.
/// A small tiebreak below the structural scores. Exposed for unit testing.
[[nodiscard]] int bandwidth_class_bonus(std::uint64_t modifier) noexcept;

/// As above, from a precomputed `BandwidthClass` — lets `score_pair` reuse the
/// plane's per-modifier class (Phase 1) instead of re-decoding the modifier bits.
[[nodiscard]] int bandwidth_class_bonus(drm::fmt::BandwidthClass cls) noexcept;

/// Bounded placement tiebreak by a layer's per-frame scanout byte cost
/// (`drm::fmt::scanout_cost_bytes`): a layer that moves more bytes is costlier to
/// demote to composition (which re-reads the source and the canvas), so bias it
/// toward a plane when planes are contested. Bucketed to 0..3 so it stays below
/// the structural scores. Exposed for unit testing.
[[nodiscard]] int cost_bias(std::uint64_t scanout_bytes) noexcept;

struct CandidatePair {
  const PlaneCapabilities* plane;
  Layer* layer;
  int score;
};

// Flat plane→layer assignment table. Backed by a sorted-by-insertion-
// order `std::vector<pair<uint32_t, Layer*>>` with the small subset of
// `unordered_map` API the allocator actually uses. For the ≤8-plane
// CRTCs we see in practice, linear scan beats unordered_map's
// bucket + node allocations, and per-frame copy-assignment becomes a
// `vector::operator=` that reuses destination capacity instead of
// rehashing.
//
// API matches the parts of `std::unordered_map<uint32_t, Layer*>` the
// allocator hits: empty / size / clear / reserve, begin / end (so
// range-for + structured bindings work), count / find / erase, and
// insert_or_assign. Operator[] is deliberately absent — every caller
// uses insert_or_assign already, and dropping the operator avoids the
// "default-construct then assign" trap that nullable pointer values
// would silently absorb.
class PlaneAssignment {
 public:
  using value_type = std::pair<uint32_t, Layer*>;
  using iterator = std::vector<value_type>::iterator;
  using const_iterator = std::vector<value_type>::const_iterator;

  PlaneAssignment() = default;
  PlaneAssignment(const PlaneAssignment&) = default;
  PlaneAssignment(PlaneAssignment&&) noexcept = default;
  PlaneAssignment& operator=(const PlaneAssignment&) = default;
  PlaneAssignment& operator=(PlaneAssignment&&) noexcept = default;
  ~PlaneAssignment() = default;

  [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
  void clear() noexcept { entries_.clear(); }
  void reserve(std::size_t n) { entries_.reserve(n); }

  [[nodiscard]] iterator begin() noexcept { return entries_.begin(); }
  [[nodiscard]] iterator end() noexcept { return entries_.end(); }
  [[nodiscard]] const_iterator begin() const noexcept { return entries_.begin(); }
  [[nodiscard]] const_iterator end() const noexcept { return entries_.end(); }

  [[nodiscard]] std::size_t count(uint32_t plane_id) const noexcept {
    return find(plane_id) != entries_.end() ? 1U : 0U;
  }

  [[nodiscard]] iterator find(uint32_t plane_id) noexcept {
    return std::find_if(entries_.begin(), entries_.end(),
                        [plane_id](const value_type& e) { return e.first == plane_id; });
  }

  [[nodiscard]] const_iterator find(uint32_t plane_id) const noexcept {
    return std::find_if(entries_.begin(), entries_.end(),
                        [plane_id](const value_type& e) { return e.first == plane_id; });
  }

  void insert_or_assign(uint32_t plane_id, Layer* layer) {
    auto it = find(plane_id);
    if (it != entries_.end()) {
      it->second = layer;
    } else {
      entries_.emplace_back(plane_id, layer);
    }
  }

  iterator erase(const_iterator it) noexcept { return entries_.erase(it); }

  std::size_t erase(uint32_t plane_id) noexcept {
    auto it = find(plane_id);
    if (it == entries_.end()) {
      return 0;
    }
    entries_.erase(it);
    return 1;
  }

 private:
  std::vector<value_type> entries_;
};

// Test-commit failure cache: memoize (plane_id, property_hash) -> pass/fail
class TestCache {
 public:
  [[nodiscard]] std::optional<bool> lookup(uint32_t plane_id, std::size_t prop_hash) const;
  void record(uint32_t plane_id, std::size_t prop_hash, bool passed);
  // How many times this combination has been *rejected*. Zero for one that
  // passed, so scoring cannot penalize a plane for succeeding.
  [[nodiscard]] std::size_t failure_count(uint32_t plane_id, std::size_t prop_hash) const;
  void clear() noexcept;

 private:
  struct Entry {
    // The latest verdict, and how many times this combination has been
    // rejected. Successes do not increment, so the count is a penalty and not
    // a visit tally.
    bool passed{};
    std::size_t failures{0};
  };
  std::map<std::pair<uint32_t, std::size_t>, Entry> cache_;
};

class Allocator {
 public:
  Allocator(const Device& dev, PlaneRegistry& registry);

  // Main entry point. Returns how many layers were hardware-assigned.
  //
  // `external_reserved` lists plane ids the *caller* will arm itself
  // (outside the allocator's plane-assignment loop) and that should
  // therefore be excluded from the disable-unused-planes pass —
  // without it, a plane the scene's composition fallback is about to
  // bind would be written FB_ID=0 / CRTC_ID=0 here only for the
  // caller to overwrite those properties immediately afterward, which
  // is wasteful and depends on kernel last-write-wins semantics. The
  // span is consumed during this call and not retained.
  // `test_only` plumbs the caller's intent to TEST vs COMMIT down to
  // the per-plane snapshot cache (`last_committed_`). On TEST_ONLY
  // we must NOT update the cache — the kernel hasn't actually
  // applied the state, so a subsequent commit (or TEST) that diffs
  // against the snapshot would suppress properties the kernel still
  // requires (most visibly: CRTC_ID + dest/src rect under MODESET).
  drm::expected<std::size_t, std::error_code> apply(
      Output& output, AtomicRequest& req, uint32_t commit_flags,
      drm::span<const uint32_t> external_reserved = {}, bool test_only = false);

  // Configurable test commit budget (default: 16)
  void set_max_test_commits(std::size_t max) noexcept;

  // Force every layer property to be re-emitted on every commit,
  // bypassing the per-plane "last committed" snapshot used by the
  // minimization path. Default false. Toggle on for drivers that
  // refuse to inherit unwritten state across commits — empirically
  // rare but observed on some embedded stacks. Always emits
  // FB_ID/CRTC_*/SRC_* for every assigned layer.
  void set_force_full_property_writes(bool force) noexcept { force_full_writes_ = force; }
  [[nodiscard]] bool force_full_property_writes() const noexcept { return force_full_writes_; }

  // Drop the warm-start cache so the next apply() does a full plane
  // search instead of reusing the previous assignment. The scene calls
  // this when a layer's content-type / update-hint changed: those affect
  // plane scoring but not the layer set, so warm-start (keyed on "same
  // layers, still valid") would otherwise keep the stale assignment and
  // never move the layer to the plane its new hint prefers.
  void invalidate_allocation() noexcept { previous_allocation_valid_ = false; }

  // Erase any cached state that references `layer`. Must be called
  // before the planes::Layer pointed to by `layer` is destroyed,
  // because the allocator's per-plane snapshot stores a raw pointer
  // for layer-identity checks; without invalidation, heap reuse can
  // give a freshly-added layer the same address, fool the diff path
  // into treating the two as the same logical layer, and silently
  // skip property writes the kernel needs.
  void forget_layer(const Layer* layer) noexcept;

  // Diagnostic counters from the most recent apply() call. Reset to
  // zero at the top of every apply(), so a caller observing these
  // immediately after a successful apply() sees that frame's totals.
  // Intended for CommitReport plumbing and benchmark assertions.
  struct Diagnostics {
    // Total property writes added to the caller's AtomicRequest by
    // the apply path: per-layer property-write skips that the
    // minimization filter let through, plus the disable-unused-planes
    // FB_ID=0 / CRTC_ID=0 emissions, plus internal compositor-layer
    // arming when the legacy composition_layer path fires.
    std::size_t properties_written{0};
    // Subset of properties_written: the count of FB_ID writes (any
    // value, zero or non-zero). Isolated because FB attachment is the
    // most expensive kernel-side action a commit can carry.
    std::size_t fbs_attached{0};
    // DRM_MODE_ATOMIC_TEST_ONLY commits issued during this apply() while
    // probing for a viable plane assignment. 1 in steady state (warm
    // re-validation of the cached assignment); higher when the cache
    // misses and full_search has to preseed/greedy/backtrack. 0 when the
    // FB-only fast path skipped re-validation entirely.
    std::size_t test_commits_issued{0};
    // True when apply() reused the cached allocation and skipped the TEST_ONLY
    // because only content (FB_ID / damage / fence) changed on already-placed
    // layers. Implies test_commits_issued == 0 for the frame.
    bool fb_delta_fast_path{false};
  };
  [[nodiscard]] Diagnostics diagnostics() const noexcept { return diagnostics_; }

  // Optional hook invoked before every internal TEST commit. Lets the
  // caller decorate each freshly built test request with state that must
  // be present for the TEST to succeed but isn't carried inside the
  // per-plane layer properties. Typical use: on the very first atomic
  // commit the CRTC is still inactive, so a plane-only request would
  // fail with EINVAL; the caller installs a preparer that attaches
  // MODE_ID / ACTIVE / connector.CRTC_ID when `flags` include
  // DRM_MODE_ATOMIC_ALLOW_MODESET. Returning an error aborts the TEST.
  using TestPreparer =
      std::function<drm::expected<void, std::error_code>(AtomicRequest&, uint32_t flags)>;
  void set_test_preparer(TestPreparer preparer);

  // Plane order instead of zpos: when no non-cursor plane on the CRTC exposes
  // zpos, the kernel stacks planes by id. The allocator then maps layers in
  // zpos order onto planes in id order, and the layers it cannot place form
  // one contiguous zpos run whose canvas plane sits between its neighbors.
  // canvas_plane() is that plane for the last apply() (nullopt otherwise, or
  // when nothing is composited); the caller arms the canvas there.
  [[nodiscard]] std::optional<uint32_t> canvas_plane() const noexcept { return canvas_plane_; }

  // Where planes take zpos: the zpos the canvas must take for the last apply()
  // when a placed layer overlapping a composited one has to cover the canvas
  // (it sits just under the lowest such layer); nullopt when the canvas can
  // stack on top. zpos_stack() is the zpos written per armed plane, pinned
  // planes included, with room left for that slot.
  [[nodiscard]] std::optional<uint64_t> canvas_zpos() const noexcept { return canvas_zpos_; }
  [[nodiscard]] const std::vector<std::pair<uint32_t, uint64_t>>& zpos_stack() const noexcept {
    return zpos_stack_;
  }

  // Composite keep/drop ordering: content-class priority dominates,
  // application priority breaks ties within a class. layer_priority()
  // (<= 100) is scaled above the uint8_t app_priority range so a higher
  // content class always outranks any app_priority. Used to order layers
  // for placement and to choose which layer to drop under plane pressure.
  [[nodiscard]] static int keep_priority(const Layer& layer);
  // Which planes can carry the canvas, for the plane-order path. Unset: any
  // non-cursor plane.
  void set_canvas_host_filter(std::function<bool(const PlaneCapabilities&)> filter) {
    canvas_host_ = std::move(filter);
  }

 private:
  // §13.3 Warm-start: try previous frame's allocation. When `skip_test` is set
  // (FB-only fast path), the internal TEST_ONLY re-validation is bypassed and
  // the cached assignment is re-emitted directly; the real commit's
  // atomic_check is then the sole arbiter.
  drm::expected<std::size_t, std::error_code> apply_previous_allocation(
      Output& output, AtomicRequest& req, uint32_t flags, uint32_t crtc_index, bool test_only,
      bool skip_test = false);

  // True when every plane in previous_allocation_ still maps to the same layer
  // and that layer's property_hash() matches what was committed for it — i.e.
  // only FB_ID / IN_FENCE_FD / scene-side damage could have changed. The
  // precondition for skipping the TEST_ONLY. Relies on scratch_current_set_
  // being populated (done at the top of apply()).
  [[nodiscard]] bool is_fb_only_frame() const;

  // Full search with all improvements
  drm::expected<std::size_t, std::error_code> full_search(Output& output, AtomicRequest& req,
                                                          uint32_t flags, uint32_t crtc_index,
                                                          bool test_only);

  // §13.5 Bipartite pre-solve
  std::vector<std::pair<Layer*, const PlaneCapabilities*>> bipartite_preseed(
      Output& output, uint32_t crtc_index) const;

  std::vector<std::pair<Layer*, const PlaneCapabilities*>> bipartite_preseed_group(
      const std::vector<Layer*>& layers, const std::vector<const PlaneCapabilities*>& planes,
      uint32_t crtc_index) const;

  // §13.2 Best-first search order
  std::vector<CandidatePair> rank_candidates(Output& output, uint32_t crtc_index) const;

  [[nodiscard]] std::vector<CandidatePair> rank_candidates_group(
      const std::vector<Layer*>& layers, const std::vector<const PlaneCapabilities*>& planes,
      uint32_t crtc_index) const;

  [[nodiscard]] int score_pair(const PlaneCapabilities& plane, const Layer& layer) const;

  // §13.6 Content-type layer priority
  static int layer_priority(const Layer& layer);

  // §13.1 Static compatibility check (necessary conditions only)
  static bool plane_statically_compatible(const PlaneCapabilities& plane, const Layer& layer,
                                          uint32_t crtc_index);

  // True if a prior single-plane TEST_ONLY proved this layer's (fourcc, modifier)
  // can't scan out on this plane (a lying IN_FORMATS advertisement). Consulted
  // alongside the property-hash failure_cache when filtering edge candidates.
  [[nodiscard]] bool probe_rejected(uint32_t crtc_index, uint32_t plane_id,
                                    const Layer& layer) const;

  // §13.1 Static upper bound
  static int static_upper_bound(drm::span<Layer* const> remaining_layers,
                                const std::vector<const PlaneCapabilities*>& available_planes,
                                uint32_t crtc_index);

  // §13.7 Spatial intersection splitting. Groups come back highest
  // keep_priority first, ties in input order (planes/layer_groups.hpp).
  static bool layers_intersect(const Layer& a, const Layer& b);
  static std::vector<std::vector<Layer*>> split_independent_groups(std::vector<Layer*>& layers);

  // Backtracking search
  bool backtrack(std::vector<Layer*>& layers, const std::vector<const PlaneCapabilities*>& planes,
                 PlaneAssignment& assignment, std::size_t depth, std::size_t best_so_far,
                 AtomicRequest& req, uint32_t flags, uint32_t crtc_index);

  // Place a single layer set on a single plane set. Runs preseed →
  // greedy → backtrack-drop-one (lowest keep-priority first) and returns
  // the largest subset that passes a TEST commit; empty when no
  // non-empty subset survives or the per-frame TEST budget is hit.
  // Used both by the per-group pass and by the scene-wide partial
  // fallback in full_search.
  PlaneAssignment place_group(const std::vector<Layer*>& layers,
                              const std::vector<const PlaneCapabilities*>& planes, uint32_t flags,
                              uint32_t crtc_index);

  // True when no non-cursor plane on the CRTC exposes zpos (see canvas_plane).
  [[nodiscard]] bool stacks_by_plane_id(uint32_t crtc_index) const;
  // On a CRTC that blends fewer planes than it offers (PlaneRegistry::
  // blend_limit), keeps the scratch_placeable_ layers most worth a plane within
  // the limit, one stage left for the canvas when anything composites, and
  // moves the rest to scratch_over_limit_ for composition.
  void cap_to_blend_limit(const Output& output, uint32_t crtc_index);

  // Plane-order placement of zpos-sorted `layers`: placed layers on planes in
  // id order, the rest one contiguous run on canvas_plane_ (when
  // `with_canvas`). Maximizes placed layers, then keeps the higher
  // keep_priority; a failed TEST retries with one placed layer fewer.
  PlaneAssignment place_in_plane_order(const std::vector<Layer*>& layers,
                                       const std::vector<const PlaneCapabilities*>& planes,
                                       bool with_canvas, uint32_t flags, uint32_t crtc_index);

  // `assignment` + `canvas` still stack the layers in zpos order (warm start).
  [[nodiscard]] static bool plane_order_consistent(const Output& output,
                                                   const PlaneAssignment& assignment,
                                                   std::optional<uint32_t> canvas);

  // Pick the layer with the fewest statically compatible planes among
  // `planes` (lowest keep_priority breaks ties). Returns the
  // bottleneck layer the scene-wide fallback should drop next, or
  // nullptr when `layers` is empty.
  static const Layer* pick_most_constrained(const std::vector<Layer*>& layers,
                                            const std::vector<const PlaneCapabilities*>& planes,
                                            uint32_t crtc_index);

  // Test-commit a tentative assignment. Builds a fresh AtomicRequest
  // internally that (a) disables every CRTC-compatible non-cursor plane
  // absent from `assignment`, then (b) applies each assigned layer's
  // properties. Running TEST without the disabled would inherit stale
  // state from the previously committed plane (old FB, CRTC_ID, zpos),
  // producing spurious EINVAL when migrating a layer between planes on
  // the same CRTC — two active planes, same zpos, same CRTC.
  // Returns `std::error_code{}` on success, the kernel's actual ioctl
  // error otherwise. Callers that only care pass/fail can rely on the
  // `error_code`'s implicit bool conversion (`if (auto ec = ...; !ec)`
  // for "passed"). Preserving the real errno matters specifically for
  // `apply_previous_allocation`, which propagates EACCES upward so the
  // caller can soft-pause on master loss instead of seeing every test
  // failure flattened into EAGAIN.
  std::error_code try_test_commit(const PlaneAssignment& assignment, uint32_t flags,
                                  uint32_t crtc_index);

  // Apply layer properties to a plane in the atomic request — full
  // write path, no minimization. Used by try_test_commit (its
  // throwaway request has no kernel state to inherit from) and by the
  // legacy composition-layer arming.
  /// Narrow a property value to the plane's advertised range; see the
  /// definition for why alpha needs it.
  [[nodiscard]] std::uint64_t clamp_to_plane(uint32_t plane_id, std::string_view name,
                                             std::uint64_t value) const;

  drm::expected<void, std::error_code> apply_layer_to_plane(
      const Layer& layer, uint32_t plane_id, AtomicRequest& req,
      std::optional<uint64_t> zpos = std::nullopt) const;

  // Real-commit variant: writes only properties whose value differs
  // from the previous frame's snapshot for this plane (or every
  // property when the plane is freshly assigned, the layer pointer
  // changed, or `force_full_writes_` is on). Updates the snapshot on
  // success and bumps the apply-time diagnostics counters.
  drm::expected<void, std::error_code> apply_layer_to_plane_real(
      const Layer& layer, uint32_t plane_id, AtomicRequest& req, bool test_only,
      std::optional<uint64_t> zpos = std::nullopt);

  // The zpos to write per plane for `assignment`: stack_zpos (zpos_order.hpp)
  // over its planes plus the planes the scene arms itself (pinned layers,
  // whose assigned plane survives apply()'s reset), with the canvas slot of
  // canvas_bounds() when one is needed. `renumbered` holds only the planes
  // whose zpos changes (empty when the stack does not fit), `written` every
  // armed plane's zpos.
  struct ZposStack {
    std::vector<std::pair<uint32_t, uint64_t>> renumbered;
    std::vector<std::pair<uint32_t, uint64_t>> written;
    std::optional<uint64_t> canvas;
  };
  [[nodiscard]] ZposStack stacked_zpos(const PlaneAssignment& assignment) const;
  // Records the stack of the assignment apply() arms (canvas_zpos, zpos_stack).
  void record_stack(const ZposStack& stack, bool any_composited);

  // One canvas stacks at one zpos, so a placed layer overlapping a composited
  // one must stay on the side of the canvas its zpos asks for: `below` is the
  // highest zpos that must stay under the canvas, `above` the lowest that must
  // cover it. Infeasible when a placed layer would have to be on both sides.
  struct CanvasBounds {
    std::optional<uint64_t> below;
    std::optional<uint64_t> above;
    [[nodiscard]] bool feasible() const noexcept { return !below || !above || *below < *above; }
  };
  [[nodiscard]] CanvasBounds canvas_bounds(const PlaneAssignment& assignment) const;
  // Places every layer outside one contiguous zpos run of at least the
  // n - `placed` composited layers, the run with the lowest total keep_priority
  // for each size (the highest on a tie), smallest first. nullopt when no run
  // leaves the canvas bounds feasible within the TEST budget.
  std::optional<PlaneAssignment> place_around_run(
      const Output& output, std::size_t placed, const std::vector<const PlaneCapabilities*>& planes,
      uint32_t flags, uint32_t crtc_index);
  // Moves placed layers into the composition until canvas_bounds() is
  // feasible: each round the lowest keep_priority layer caught between the
  // bounds. False when only pinned layers are caught.
  bool resolve_canvas_bounds(PlaneAssignment& assignment) const;

  // Emit FB_ID=0 / CRTC_ID=0 on every CRTC-compatible non-cursor plane
  // that isn't in `keep`. Used both inside try_test_commit (so TESTs
  // reflect the final committed state) and after a winning assignment is
  // applied to the caller's request (so the COMMIT also clears dropped
  // planes instead of letting them inherit stale state).
  //
  // `track_state` controls whether the call also updates the
  // minimization snapshot and bumps diagnostic counters. True from
  // real-commit paths (apply()'s post-search disable pass and
  // apply_previous_allocation's warm-start disable pass); false from
  // try_test_commit, whose AtomicRequest is throwaway and whose
  // assignment is speculative. Non-const because true-mode mutates
  // last_committed_ and diagnostics_.
  void disable_unused_planes(AtomicRequest& req, uint32_t crtc_index, const PlaneAssignment& keep,
                             bool track_state, bool test_only);

  // True when the plane's advertised zpos range is degenerate
  // (zpos_min == zpos_max), i.e. the slot is fixed and zpos is not
  // actually settable. Some drivers (e.g. vc4's PRIMARY, range [0,0])
  // expose such a property WITHOUT the DRM_MODE_PROP_IMMUTABLE flag, so
  // is_immutable() doesn't catch it; the kernel's atomic_check still
  // rejects any write with EINVAL. The apply paths skip the zpos write
  // for these planes so a fixed-slot plane (notably a UI layer assigned
  // to the primary) doesn't poison the whole commit.
  [[nodiscard]] bool zpos_is_fixed(uint32_t plane_id) const;

  // Stacking order (see planes/zpos_order.hpp). A layer may sit on a
  // fixed-slot plane whatever its zpos, so placement must check that the
  // placed layers still stack in the order they request — per candidate
  // pair while building an assignment, and wholesale for a precomputed one.
  [[nodiscard]] bool fits_stacking(const PlaneAssignment& assignment, uint32_t plane_id,
                                   const Layer& layer) const;
  [[nodiscard]] bool stacking_consistent(const PlaneAssignment& assignment) const;

  // Multirect pairing (see planes/multirect.hpp): a virtual plane may only be
  // used while its parent is in the same assignment. fits_multirect() checks a
  // candidate against what is already assigned; multirect_complete() a whole
  // precomputed assignment.
  [[nodiscard]] const PlaneCapabilities* caps_of(uint32_t plane_id) const;
  [[nodiscard]] bool fits_multirect(const PlaneAssignment& assignment, uint32_t plane_id) const;
  [[nodiscard]] bool multirect_complete(const PlaneAssignment& assignment) const;

  const Device& dev_;
  PlaneRegistry& registry_;
  PropertyStore prop_store_;

  // Cache of the Output's CRTC id → its index in drmModeRes::crtcs[],
  // resolved via drmModeGetResources. Avoids that ioctl on every apply()
  // (the index is stable for the fd's lifetime). Keyed by crtc id so a
  // caller that retargets the Output to a different CRTC re-resolves.
  std::optional<uint32_t> cached_crtc_index_;
  uint32_t cached_crtc_index_id_{0};

  // §13.3 Previous allocation state
  bool previous_allocation_valid_{false};
  PlaneAssignment previous_allocation_;
  // Plane-order path's canvas plane: this apply() and the one cached with
  // previous_allocation_.
  std::optional<uint32_t> canvas_plane_;
  std::optional<uint32_t> previous_canvas_plane_;
  // Zpos path: the canvas slot and the written stack of the last apply().
  std::optional<uint64_t> canvas_zpos_;
  std::vector<std::pair<uint32_t, uint64_t>> zpos_stack_;
  // Layer count at the last real apply(); a drop means planes were freed.
  std::size_t committed_layer_count_{0};
  std::function<bool(const PlaneCapabilities&)> canvas_host_;

  // §13.4 Test-commit failure cache
  TestCache failure_cache_;
  // Modifier-level probe cache: when a single-plane TEST_ONLY fails for a
  // (crtc, plane, fourcc, modifier) that passed IN_FORMATS, it is recorded
  // Rejected so a lying IN_FORMATS entry (e.g. over-advertised AFBC) costs one
  // probe, not a dropped edge re-probed every frame. Persists for the allocator's
  // lifetime like failure_cache_; keyed on stable ids, so entries left behind by a
  // hotplug are inert (never looked up again).
  drm::fmt::ModifierProbeCache probe_cache_;

  std::size_t max_test_commits_{16};
  std::size_t test_commits_this_frame_{0};
  // Set when a TEST of this apply() came back EACCES: the seat lost master,
  // so every later TEST fails too and says nothing about the planes.
  bool master_lost_{false};

  TestPreparer test_preparer_;

  // Owning copy of the caller's external_reserved set, populated at
  // the top of apply() and cleared on exit. Previously held as a
  // `drm::span` aliasing caller storage — fine in the current call
  // shape, but the contract wasn't enforceable: any future refactor
  // that moved apply() onto a coroutine or threadpool could see the
  // caller's vector reallocate between span capture and span read.
  // Reserved planes are O(1) per scene (typically 0–2), so the copy
  // cost is negligible. Vector picked over fixed-size array so a
  // caller passing >N reserved planes doesn't silently truncate.
  std::vector<uint32_t> external_reserved_;

  // Per-plane snapshot of the layer + property map that was committed
  // last time this plane was armed. apply_layer_to_plane_real diffs
  // the new layer's properties against the snapshot and skips writes
  // whose value would be unchanged. Cleared for a plane when
  // disable_unused_planes detaches it (next assignment is a fresh
  // activation), and wholesale on every plane reassignment.
  struct LastCommitted {
    const Layer* layer{nullptr};
    Layer::PropertySnapshot properties;
    // property_hash() at commit time (excludes FB_ID / IN_FENCE_FD). The
    // FB-only fast path compares a layer's current hash against this to prove
    // geometry, format, and modifier are unchanged since the kernel last
    // accepted them, so the redundant TEST_ONLY can be skipped.
    std::size_t hash{0};
  };
  std::unordered_map<uint32_t, LastCommitted> last_committed_;
  // Planes another client left lit on this CRTC (the fbdev console restores
  // its framebuffer on last close). Read while nothing is committed; the
  // disable pass turns off the ones a frame does not use (#342).
  std::vector<uint32_t> foreign_lit_;
  void read_foreign_lit(uint32_t crtc_index, uint32_t crtc_id);
  [[nodiscard]] bool is_foreign_lit(uint32_t plane_id) const;
  void drop_foreign_lit(uint32_t plane_id) noexcept;

  // True to disable per-property minimization. See
  // set_force_full_property_writes.
  bool force_full_writes_{false};

  // Per-frame scratch reused across apply() calls. Capacity carries
  // forward, but contents are reset / cleared at the top of each
  // user of these so a fresh call sees the same invariants as a
  // local. Mutable so the const bipartite_preseed_group path can
  // still re-shape scratch_matching_ without giving up its
  // const-correctness contract.
  mutable BipartiteMatching scratch_matching_;
  std::vector<Layer*> scratch_placeable_;
  // Layers cap_to_blend_limit() sent to composition this frame.
  std::vector<Layer*> scratch_over_limit_;

  // Set of Layer*s present in the current apply() call's
  // `output.layers()`. Populated at the top of apply(); read by the
  // has_new_layer pre-pass and by apply_previous_allocation's stale-
  // layer prune. Replaces the previous O(N×M) nested-loop membership
  // checks with O(1) lookups; the set itself is O(N) to build and
  // reuses its bucket array across frames.
  std::unordered_set<const Layer*> scratch_current_set_;
  // canvas_bounds() scratch.
  mutable std::vector<const Layer*> scratch_bounds_placed_;
  mutable std::vector<const Layer*> scratch_bounds_composited_;

  // Reset at the top of every apply() and bumped from
  // apply_layer_to_plane_real / the real-commit disable_unused_planes
  // path. Read by callers via diagnostics() after a successful apply.
  Diagnostics diagnostics_{};
};

}  // namespace drm::planes
