// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT

#include "renderer.hpp"

#include "../core/device.hpp"
#include "../core/property_store.hpp"
#include "../core/resources.hpp"
#include "../dumb/buffer.hpp"
#include "../modeset/atomic.hpp"
#include "../planes/plane_clip.hpp"
#include "../planes/plane_registry.hpp"
#include "../time/clock.hpp"
#include "cursor.hpp"
#include "cursor_format.hpp"

#include <drm-cxx/detail/expected.hpp>

#include <drm.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>

namespace drm::cursor {

namespace {

// Legacy drmModeSetCursor paths are hard-wired to 64x64 on every driver
// the kernel has shipped since 2.6 — there's no capability query for
// it, just a baked-in assumption.
constexpr std::uint32_t k_legacy_cursor_size = 64;

// Find the index of `crtc_id` in the CRTC array. PlaneRegistry's
// possible_crtcs bitmask is indexed (not id-keyed), so we translate
// once at create() time and cache the result.
std::optional<std::uint32_t> crtc_index_for_id(int fd, std::uint32_t crtc_id) {
  const auto res = drm::get_resources(fd);
  if (!res) {
    return std::nullopt;
  }
  for (int i = 0; i < res->count_crtcs; ++i) {
    if (res->crtcs[i] == crtc_id) {
      return static_cast<std::uint32_t>(i);
    }
  }
  return std::nullopt;
}

// Snapshot the current CRTC binding of a plane so we can prefer free
// planes over already-assigned ones. Returns 0 if the plane is free
// or the query failed (the caller treats 0 as "free enough").
std::uint32_t plane_current_crtc(int fd, std::uint32_t plane_id) {
  auto* p = drmModeGetPlane(fd, plane_id);
  if (p == nullptr) {
    return 0;
  }
  const std::uint32_t current = p->crtc_id;
  drmModeFreePlane(p);
  return current;
}

// Translate the public Rotation enum into the DRM_MODE_ROTATE_* bitmask
// used by the plane's rotation property. Defined here (not in the
// plane-selection anon namespace further down) so stage_position() —
// which now writes the rotation prop on every commit — can see it.
std::uint64_t rotation_to_drm_mask(Rotation r) {
  switch (r) {
    case Rotation::k0:
      return DRM_MODE_ROTATE_0;
    case Rotation::k90:
      return DRM_MODE_ROTATE_90;
    case Rotation::k180:
      return DRM_MODE_ROTATE_180;
    case Rotation::k270:
      return DRM_MODE_ROTATE_270;
  }
  return DRM_MODE_ROTATE_0;
}

// Pull a single pixel from the rotated view of a Frame. Coordinates
// are in the rotated image (rx in [0, rot_w), ry in [0, rot_h)).
// Inverse rotation formulas — kept aligned with the comments in
// blit_frame's per-pixel rotation path.
inline std::uint32_t sample_rotated(const Frame& f, Rotation rot, std::size_t rx,
                                    std::size_t ry) noexcept {
  std::size_t sx = 0;
  std::size_t sy = 0;
  switch (rot) {
    case Rotation::k0:
      sx = rx;
      sy = ry;
      break;
    case Rotation::k90:
      sx = ry;
      sy = f.height - 1 - rx;
      break;
    case Rotation::k180:
      sx = f.width - 1 - rx;
      sy = f.height - 1 - ry;
      break;
    case Rotation::k270:
      sx = f.width - 1 - ry;
      sy = rx;
      break;
  }
  return f.pixels[(sy * f.width) + sx];
}

// Area-weighted box-filter downscale of a (rotated) source image into
// a destination region. ARGB8888 pixels are stored premultiplied (the
// XCursor convention libxcursor preserves on load), so straight
// component averaging is correct without any un-premultiply detour.
//
// Fixed-point 24.8: scale ratios are computed as src*256/dst so
// per-pixel coverage is integer-arithmetic only. Each dst pixel
// reads ⌈ratio⌉² source pixels at most, weighted by the fraction of
// each source pixel that falls inside the dst pixel's preimage box.
//
// Caller guarantees dst_w <= rot_w and dst_h <= rot_h. dst_w == rot_w
// (resp. dst_h == rot_h) on a single axis is fine — the math
// degenerates to a 1-pixel-wide preimage on that axis with weight =
// 256 per source row/column.
inline void box_downscale_rotated(const Frame& f, Rotation rot, std::uint32_t rot_w,
                                  std::uint32_t rot_h, std::uint32_t* dst,
                                  std::size_t dst_stride_px, std::uint32_t dst_w,
                                  std::uint32_t dst_h) noexcept {
  const std::uint64_t fx = (static_cast<std::uint64_t>(rot_w) << 8U) / dst_w;
  const std::uint64_t fy = (static_cast<std::uint64_t>(rot_h) << 8U) / dst_h;

  for (std::uint32_t dy = 0; dy < dst_h; ++dy) {
    const std::uint64_t y0 = static_cast<std::uint64_t>(dy) * fy;
    const std::uint64_t y1 = y0 + fy;
    const std::size_t sy0 = y0 >> 8U;
    const std::size_t sy1 = (y1 + 0xFFU) >> 8U;  // ceil

    for (std::uint32_t dx = 0; dx < dst_w; ++dx) {
      const std::uint64_t x0 = static_cast<std::uint64_t>(dx) * fx;
      const std::uint64_t x1 = x0 + fx;
      const std::size_t sx0 = x0 >> 8U;
      const std::size_t sx1 = (x1 + 0xFFU) >> 8U;

      std::uint64_t acc_a = 0;
      std::uint64_t acc_r = 0;
      std::uint64_t acc_g = 0;
      std::uint64_t acc_b = 0;
      std::uint64_t acc_w = 0;

      for (std::size_t sy = sy0; sy < sy1; ++sy) {
        const std::uint64_t cell_y0 =
            std::max<std::uint64_t>(y0, static_cast<std::uint64_t>(sy) << 8U);
        const std::uint64_t cell_y1 =
            std::min<std::uint64_t>(y1, static_cast<std::uint64_t>(sy + 1) << 8U);
        const std::uint64_t wy = cell_y1 - cell_y0;
        for (std::size_t sx = sx0; sx < sx1; ++sx) {
          const std::uint64_t cell_x0 =
              std::max<std::uint64_t>(x0, static_cast<std::uint64_t>(sx) << 8U);
          const std::uint64_t cell_x1 =
              std::min<std::uint64_t>(x1, static_cast<std::uint64_t>(sx + 1) << 8U);
          const std::uint64_t wx = cell_x1 - cell_x0;
          const std::uint64_t weight = wx * wy;

          const std::uint32_t p = sample_rotated(f, rot, sx, sy);
          acc_a += weight * ((p >> 24U) & 0xFFU);
          acc_r += weight * ((p >> 16U) & 0xFFU);
          acc_g += weight * ((p >> 8U) & 0xFFU);
          acc_b += weight * (p & 0xFFU);
          acc_w += weight;
        }
      }

      const std::uint64_t half = acc_w / 2U;
      const auto a = static_cast<std::uint32_t>((acc_a + half) / acc_w);
      const auto r = static_cast<std::uint32_t>((acc_r + half) / acc_w);
      const auto g = static_cast<std::uint32_t>((acc_g + half) / acc_w);
      const auto b = static_cast<std::uint32_t>((acc_b + half) / acc_w);
      dst[(static_cast<std::size_t>(dy) * dst_stride_px) + dx] =
          (a << 24U) | (r << 16U) | (g << 8U) | b;
    }
  }
}

}  // namespace

struct Renderer::Impl {
  // --- fd + config snapshot -----------------------------------------
  // drm_fd is a non-owning snapshot: the caller's Device (or the
  // Seat-managed fd it wraps) owns the lifetime. Replaced by
  // on_session_resumed(new_fd).
  int drm_fd{-1};
  std::uint32_t crtc_id{0};
  std::uint32_t crtc_index{0};
  std::uint32_t plane_id{0};  // 0 in legacy path
  std::uint32_t reserved_plane_id{0};
  std::uint32_t forced_plane_id{0};
  std::uint32_t preferred_size{0};
  PlanePath path{PlanePath::kLegacy};
  // Buffer pixel format (cursor_format.hpp); ARGB8888 on the legacy path.
  std::uint32_t fourcc{DRM_FORMAT_ARGB8888};
  // zpos written each atomic commit (cursor_zpos), when the plane has one.
  std::optional<std::uint64_t> zpos;
  Rotation rotation{Rotation::k0};
  bool allow_legacy{true};
  drm::Clock* clock{nullptr};

  // --- dumb buffers (ping-pong) -------------------------------------
  // Two ARGB8888 dumb buffers on the atomic path so SW pre-rotation
  // and animation re-blits don't race scanout. blit_frame writes to
  // the back buffer (the one the kernel isn't currently scanning out
  // of); the next stage_position emits its FB_ID and the atomic flip
  // hands scanout to it at vblank. Without this, drivers that pull
  // cursor pixels straight from the surface each frame (amdgpu DC)
  // visibly tear during the rewrite for ~1 vblank between blit_frame
  // and the commit taking effect — i915 happens to mask the race in
  // its cursor pipeline, but we can't rely on that. Linear ARGB8888,
  // stride driver-chosen (consult .stride()). Legacy uses buffers[0]
  // only; drmModeSetCursor uploads on first install + would need
  // re-install for content updates anyway, and rotation is rejected.
  std::array<drm::dumb::Buffer, 2> buffers;
  std::size_t active_idx{0};
  // True iff back_buffer() holds pixels that haven't been published
  // to scanout yet. Set by blit_frame on the atomic path; cleared
  // (with a buffer-index swap) when commit_position succeeds.
  bool dirty_back{false};

  [[nodiscard]] drm::dumb::Buffer& active_buffer() noexcept { return buffers.at(active_idx); }
  [[nodiscard]] const drm::dumb::Buffer& active_buffer() const noexcept {
    return buffers.at(active_idx);
  }
  [[nodiscard]] drm::dumb::Buffer& back_buffer() noexcept { return buffers.at(active_idx ^ 1U); }
  [[nodiscard]] const drm::dumb::Buffer& back_buffer() const noexcept {
    return buffers.at(active_idx ^ 1U);
  }
  // The buffer the next atomic commit will publish via FB_ID. When
  // back_buffer() is dirty (blit_frame ran since the last successful
  // commit) this is back_buffer(); otherwise it's active_buffer() —
  // a position-only commit re-emits the FB already on screen. On the
  // legacy path it is always active_buffer(): there is only one
  // buffer and drmModeSetCursor handles uploads.
  [[nodiscard]] drm::dumb::Buffer& commit_buffer() noexcept {
    return (dirty_back && path != PlanePath::kLegacy) ? back_buffer() : active_buffer();
  }
  [[nodiscard]] const drm::dumb::Buffer& commit_buffer() const noexcept {
    return (dirty_back && path != PlanePath::kLegacy) ? back_buffer() : active_buffer();
  }

  // --- cached plane props (atomic paths only) -----------------------
  drm::PropertyStore props;

  // HOTSPOT_X / HOTSPOT_Y are optional (virtualized drivers only). We
  // resolve their property ids once at create + session-resume time so
  // the per-event stage_position doesn't pay for a lookup that is
  // almost always going to miss on bare metal. nullopt = the plane
  // does not expose this property at all.
  std::optional<std::uint32_t> hotspot_x_prop;
  std::optional<std::uint32_t> hotspot_y_prop;

  // "rotation" is optional on the plane: planes that don't expose it
  // can only run Rotation::k0. Cached alongside the hotspot ids so
  // set_rotation() can validate without a property_id scan on the
  // set path, and stage_position() can write the current value as
  // part of its normal property list instead of a separate setup
  // commit. Resurveyed at every session resume because property ids
  // can change when the DRM fd is replaced.
  std::optional<std::uint32_t> rotation_prop;

  // Bitmask of DRM_MODE_ROTATE_* values the plane actually accepts.
  // The "rotation" property being present (rotation_prop set) is not
  // enough — i915's cursor plane exposes the property but advertises
  // only ROTATE_0 | ROTATE_180 in its enum, while ROTATE_90/270 fail
  // atomic_check. We probe the property's enum_blob at create + resume
  // and consult this mask in effective_sw_rotation() so unsupported
  // rotations transparently fall back to software pre-rotation in
  // blit_frame instead of EINVAL'ing on commit. 0 when rotation_prop
  // is unset (legacy/no-rotation planes); always includes ROTATE_0
  // when set, since every plane that has the property accepts k0.
  std::uint64_t rotation_supported_mask{0};

  // "zpos" id, resolved with the others when `zpos` is set.
  std::optional<std::uint32_t> zpos_prop;

  // --- cursor binding + animation -----------------------------------
  // shared_ptr so multi-CRTC compositors can load once and hand the
  // same Cursor to every per-head Renderer. Const-qualified because
  // Cursor is immutable after load; the shared_ptr owns a const object
  // so concurrent reads across threads are safe without any locking
  // on the Cursor itself. last_frame points into the shared Cursor's
  // pixel storage — safe because that storage is allocated once at
  // Cursor::load time and never resized, and this Renderer keeps a
  // strong reference for as long as last_frame is in use.
  std::shared_ptr<const Cursor> cursor;
  drm::Clock::time_point anim_start;
  const Frame* last_frame{nullptr};

  // Pixels actually written into the buffer by the most recent
  // blit_frame, *after* rotation and (when the rotated frame exceeds
  // the buffer) box-filter downscale. last_frame's raw dimensions are
  // not enough on their own: a 72×72 bitmap blit'd into a 64×64
  // buffer is downscaled to 64×64, and buffer_hotspot needs the
  // post-scale figure to compute the hotspot in buffer space. Set on
  // every blit_frame call; consulted by buffer_hotspot.
  std::uint32_t last_blit_w{0};
  std::uint32_t last_blit_h{0};

  // --- commit / visibility state ------------------------------------
  // first_commit_needed starts true; the first successful commit
  // clears it. on_session_resumed() re-sets it so the post-resume
  // commit re-arms every plane property + ALLOW_MODESET.
  bool first_commit_needed{true};
  bool visible{true};
  bool paused{false};
  int last_x{0};
  int last_y{0};

  // --- buffer + resource management ---------------------------------
  drm::expected<void, std::error_code> alloc_buffer(std::uint32_t w, std::uint32_t h);
  void free_buffer();

  // --- rendering -----------------------------------------------------
  void blit_frame(const Frame& f);

  // Advance animation to `now`. Returns true iff the selected frame
  // differs from last_frame (caller should re-upload / re-commit).
  bool advance(drm::Clock::time_point now);

  // --- position commit (self-commit mode) ---------------------------
  drm::expected<void, std::error_code> commit_position(int crtc_x, int crtc_y);

  // --- position staging (caller-commit mode) ------------------------
  drm::expected<void, std::error_code> stage_position(drm::AtomicRequest& req, int crtc_x,
                                                      int crtc_y) const;

  // Probe the just-cached plane properties for the optional fields
  // the Renderer tracks per-Impl — currently HOTSPOT_X / HOTSPOT_Y
  // (virtualized drivers only) and rotation (hardware-specific).
  // Each `*_prop` slot becomes nullopt if the plane does not expose
  // that property. Called from create() and on_session_resumed()
  // right after props.cache_properties().
  void probe_plane_properties() noexcept;

  // Probe which buffer side length the kernel actually accepts for
  // this plane. DRM_CAP_CURSOR_WIDTH is an upper bound, not a list of
  // accepted sizes — i915 only takes 64, amdgpu DC only 64/128/256,
  // and other drivers each enforce their own table inside
  // atomic_check. There's no uAPI to enumerate them, so we walk the
  // common {256, 128, 64} ladder descending from `preferred`,
  // alloc + DRM_MODE_ATOMIC_TEST_ONLY each candidate, and keep the
  // first that passes. On all-fail (typically: CRTC not yet armed at
  // create time, so the test fails for unrelated reasons) we
  // re-allocate at `preferred` and let the runtime commit surface the
  // actual error. Caller owns the returned buffer state — on success
  // `buffer` is the size we settled on; on all-fail it's `preferred`.
  // Atomic paths only; legacy SetCursor has no TEST equivalent and is
  // hard-coded at 64 by every driver.
  std::uint32_t probe_acceptable_size(std::uint32_t preferred);

  // Translate a CRTC coordinate to the plane-destination coordinate,
  // accounting for the current frame's hotspot and the centering
  // offset when the frame is smaller than the backing buffer.
  [[nodiscard]] std::pair<int, int> hotspot_adjust(int crtc_x, int crtc_y) const;

  // Rotation applied in software by blit_frame. Returns Rotation::k0
  // when either (a) the user requested k0 or (b) the plane exposes
  // the hardware rotation property — in both cases blit_frame lays
  // pixels out in source orientation and rotation_prop (if present)
  // does the actual rotation at scanout. Non-k0 is returned only
  // when the plane can't rotate in hardware and we have to pre-rotate
  // the pixel buffer ourselves.
  [[nodiscard]] Rotation effective_sw_rotation() const noexcept;

  // Hotspot coordinate expressed in the backing buffer's own
  // coordinate space, accounting for both the centering offset and
  // any software rotation applied in blit_frame. Used by
  // hotspot_adjust (to translate the CRTC position into the plane's
  // top-left corner) and by stage_position (to write HOTSPOT_X /
  // HOTSPOT_Y for virtualized driver planes). Returns {0, 0} when
  // no frame has been blit yet.
  struct BufferHotspot {
    int x{0};
    int y{0};
  };
  [[nodiscard]] BufferHotspot buffer_hotspot() const noexcept;
};

// ---------------------------------------------------------------------------
// Impl: buffer lifecycle
// ---------------------------------------------------------------------------

drm::expected<void, std::error_code> Renderer::Impl::alloc_buffer(std::uint32_t w,
                                                                  std::uint32_t h) {
  // Legacy drmModeSetCursor takes a raw GEM handle and never a KMS FB
  // ID, so we skip drmModeAddFB2 in that path — the allocation is
  // otherwise identical. Positional init keeps this C++17-pedantic
  // clean (designated initializers are C++20).
  drm::dumb::Config cfg;
  cfg.width = w;
  cfg.height = h;
  cfg.drm_format = fourcc;
  cfg.bpp = 32;
  cfg.add_fb = (path != PlanePath::kLegacy);
  auto dev = drm::Device::from_fd(drm_fd);
  // Atomic paths allocate both ping-pong buffers; legacy uses buffers[0]
  // only. Reset bookkeeping so a re-alloc (resize during probe, or
  // resume) starts from a known active=0, no-dirty state.
  active_idx = 0;
  dirty_back = false;
  const std::size_t alloc_count = (path == PlanePath::kLegacy) ? 1U : 2U;
  for (std::size_t i = 0; i < alloc_count; ++i) {
    auto r = drm::dumb::Buffer::create(dev, cfg);
    if (!r) {
      // Roll back any earlier successful allocation in this call so
      // probe_acceptable_size sees a clean .empty() on retry.
      for (auto& b : buffers) {
        b = drm::dumb::Buffer{};
      }
      return drm::unexpected<std::error_code>(r.error());
    }
    buffers.at(i) = std::move(*r);
  }
  // drm::dumb::Buffer already zero-fills the mapping during create().
  return {};
}

void Renderer::Impl::free_buffer() {
  for (auto& b : buffers) {
    b = drm::dumb::Buffer{};
  }
  active_idx = 0;
  dirty_back = false;
}

std::uint32_t Renderer::Impl::probe_acceptable_size(std::uint32_t preferred) {
  // Common ladder, large-to-small. Anything above the user's stated
  // preferred is skipped — they asked for a smaller cursor, we won't
  // upsize it just because the driver could.
  static constexpr std::uint32_t k_ladder[] = {256U, 128U, 64U};

  for (const std::uint32_t cand : k_ladder) {
    if (cand > preferred) {
      continue;
    }
    if (auto a = alloc_buffer(cand, cand); !a) {
      continue;
    }
    const drm::Device dev = drm::Device::from_fd(drm_fd);
    drm::AtomicRequest req(dev);
    if (!req.valid()) {
      free_buffer();
      continue;
    }
    // stage_position writes only the cursor plane's properties; HOTSPOT
    // is skipped because last_frame is still null (no set_cursor yet).
    if (auto r = stage_position(req, 0, 0); !r) {
      free_buffer();
      continue;
    }
    if (auto r = req.test(); r) {
      return cand;
    }
    free_buffer();
  }

  // No candidate passed. Fall back to `preferred` (clamped to the 64
  // floor) so we still have a buffer to hand to the caller; the first
  // real commit will surface the kernel's rejection if there is one.
  // Most likely cause: the caller hasn't done modeset yet, so the
  // TEST_ONLY commits fail for reasons unrelated to cursor sizing.
  const std::uint32_t fallback = (preferred >= 64U) ? preferred : 64U;
  (void)alloc_buffer(fallback, fallback);
  return fallback;
}

// ---------------------------------------------------------------------------
// Impl: rendering
// ---------------------------------------------------------------------------

void Renderer::Impl::blit_frame(const Frame& f) {
  // Atomic paths write to the back buffer so scanout (still pulling
  // from the active one) doesn't see torn pixels. Legacy has a single
  // buffer and drmModeSetCursor handles upload; rewriting in place is
  // unavoidable but rotation is rejected on legacy anyway, so the
  // race window is narrow and only mid-animation updates touch it.
  auto& dst_buf = (path == PlanePath::kLegacy) ? active_buffer() : back_buffer();
  if (dst_buf.empty()) {
    return;
  }
  auto* const dst =
      reinterpret_cast<std::uint32_t*>(  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
          dst_buf.data());
  const auto stride_px = static_cast<std::size_t>(dst_buf.stride() / 4);

  // Wipe the full buffer — a smaller-than-buffer frame must not leak
  // stale pixels around its edges (prior frames in an animation or a
  // different shape from a shape-cycle call). Rotation changes also
  // rely on this wipe: the post-rotation sprite may not overlap the
  // pre-rotation sprite's footprint, and any stale pixels outside
  // the new footprint would otherwise ghost on screen.
  for (std::size_t y = 0; y < dst_buf.height(); ++y) {
    std::memset(dst + (y * stride_px), 0, static_cast<std::size_t>(dst_buf.width()) * 4);
  }

  // Rotated sprite dimensions: k90 and k270 swap width and height,
  // k0 and k180 keep them. `last_frame` is set before we return so
  // buffer_hotspot() can see the current frame.
  const Rotation rot = effective_sw_rotation();
  const bool swap_dims = (rot == Rotation::k90 || rot == Rotation::k270);
  const std::uint32_t rot_w = swap_dims ? f.height : f.width;
  const std::uint32_t rot_h = swap_dims ? f.width : f.height;

  // Decide whether to downscale. libxcursor returns the closest size
  // available in the theme, not necessarily ≤ requested — Adwaita
  // ships {24, 30, 36, 48, 72, 96} for example, so a 64-pixel
  // request hands us a 72-pixel bitmap. A multi-output compositor
  // sharing one Cursor across heads with different DPIs has the same
  // pattern from the other direction. Either way: when the rotated
  // source is bigger than the buffer on either axis, scale it down
  // (preserving aspect by shrinking each axis independently to its
  // own buffer dim) so the entire sprite fits and stays centered. When
  // it already fits, take the existing fast/rotation paths.
  const bool needs_downscale = (rot_w > dst_buf.width()) || (rot_h > dst_buf.height());

  std::uint32_t blit_w = std::min(rot_w, dst_buf.width());
  std::uint32_t blit_h = std::min(rot_h, dst_buf.height());
  if (needs_downscale) {
    // Aspect ratios in fixed-point (no FP). Pick the more aggressive
    // shrink ratio to drive both axes so the sprite stays
    // proportional even if only one axis exceeded the buffer.
    const std::uint64_t rx = (static_cast<std::uint64_t>(dst_buf.width()) << 16U) / rot_w;
    const std::uint64_t ry = (static_cast<std::uint64_t>(dst_buf.height()) << 16U) / rot_h;
    const std::uint64_t r = std::min(rx, ry);
    // Round to nearest (add 0.5 in 16.16 before the shift) so a
    // 72→64 shrink lands on 64, not 63 — truncation here would leave
    // one column / row of black around the sprite for free.
    constexpr std::uint64_t k_half = 1ULL << 15U;
    blit_w = static_cast<std::uint32_t>(((static_cast<std::uint64_t>(rot_w) * r) + k_half) >> 16U);
    blit_h = static_cast<std::uint32_t>(((static_cast<std::uint64_t>(rot_h) * r) + k_half) >> 16U);
    blit_w = std::min(blit_w, dst_buf.width());
    blit_h = std::min(blit_h, dst_buf.height());
    if (blit_w == 0) {
      blit_w = 1;
    }
    if (blit_h == 0) {
      blit_h = 1;
    }
  }

  const std::size_t x_off = (dst_buf.width() > blit_w) ? (dst_buf.width() - blit_w) / 2 : 0;
  const std::size_t y_off = (dst_buf.height() > blit_h) ? (dst_buf.height() - blit_h) / 2 : 0;

  if (needs_downscale) {
    // Box-filter sampler reads through sample_rotated so rotation +
    // scale compose without an intermediate buffer.
    box_downscale_rotated(f, rot, rot_w, rot_h, dst + (y_off * stride_px) + x_off, stride_px,
                          blit_w, blit_h);
  } else if (rot == Rotation::k0) {
    // Fast path: full-row memcpy when no pre-rotation is needed.
    for (std::size_t y = 0; y < blit_h; ++y) {
      const std::size_t src_offset = y * static_cast<std::size_t>(f.width);
      std::memcpy(dst + ((y + y_off) * stride_px) + x_off, f.pixels.data() + src_offset,
                  static_cast<std::size_t>(blit_w) * 4);
    }
  } else {
    // Software pre-rotation — per-pixel remap. Each destination pixel
    // pulls from the source via the inverse rotation so pixel reads
    // and writes go through the fast (sequential-write) direction.
    // Cost is trivially low at cursor sizes: 64x64 = 4 K iterations,
    // each a handful of integer ops plus one 32-bit load+store.
    //
    // Inverse-rotation formulas (clockwise naming):
    //   k90 fwd (sx,sy) → (H-1-sy, sx); inverse dst(dx,dy) → src(dy, H-1-dx)
    //   k180 fwd (sx,sy) → (W-1-sx, H-1-sy); inverse (W-1-dx, H-1-dy)
    //   k270 fwd (sx,sy) → (sy, W-1-sx); inverse dst(dx,dy) → src(W-1-dy, dx)
    const std::size_t src_w = f.width;
    const std::size_t src_h = f.height;
    for (std::size_t dy = 0; dy < blit_h; ++dy) {
      for (std::size_t dx = 0; dx < blit_w; ++dx) {
        std::size_t sx = 0;
        std::size_t sy = 0;
        switch (rot) {
          case Rotation::k90:
            sx = dy;
            sy = src_h - 1 - dx;
            break;
          case Rotation::k180:
            sx = src_w - 1 - dx;
            sy = src_h - 1 - dy;
            break;
          case Rotation::k270:
            sx = src_w - 1 - dy;
            sy = dx;
            break;
          case Rotation::k0:
            // Handled by the fast path above — unreachable here.
            break;
        }
        dst[((dy + y_off) * stride_px) + (dx + x_off)] = f.pixels[(sy * src_w) + sx];
      }
    }
  }

  // The plane takes the same channels in another order (cursor_format.hpp).
  if (fourcc != DRM_FORMAT_ARGB8888) {
    for (std::size_t y = y_off; y < y_off + blit_h; ++y) {
      for (std::size_t x = x_off; x < x_off + blit_w; ++x) {
        dst[(y * stride_px) + x] = detail::from_argb(dst[(y * stride_px) + x], fourcc);
      }
    }
  }

  last_frame = &f;
  last_blit_w = blit_w;
  last_blit_h = blit_h;
  // Mark the back buffer dirty so the next stage_position emits its
  // FB_ID and the next successful commit swaps active↔back. Legacy
  // owns a single buffer; commit_buffer() always picks active there.
  if (path != PlanePath::kLegacy) {
    dirty_back = true;
  }
}

bool Renderer::Impl::advance(drm::Clock::time_point now) {
  if (!cursor || !cursor->animated()) {
    return false;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - anim_start);
  const Frame& f = cursor->frame_at(elapsed);
  if (&f == last_frame) {
    return false;
  }
  blit_frame(f);
  return true;
}

std::pair<int, int> Renderer::Impl::hotspot_adjust(int crtc_x, int crtc_y) const {
  if (last_frame == nullptr) {
    return {crtc_x, crtc_y};
  }
  const auto h = buffer_hotspot();
  return {crtc_x - h.x, crtc_y - h.y};
}

Rotation Renderer::Impl::effective_sw_rotation() const noexcept {
  // Legacy path doesn't support any rotation at all; set_rotation and
  // create() both reject non-k0 up front, so this is defensive.
  if (path == PlanePath::kLegacy) {
    return Rotation::k0;
  }
  // Hardware rotation requires both the property and the specific
  // value to be in the plane's supported bitmask. i915 cursor planes
  // expose the prop but only list rotate-0/180; rotate-90/270 fall
  // through to software pre-rotation here. When neither path can run
  // hardware (no prop) every non-k0 also lands in software.
  if (rotation_prop && (rotation_supported_mask & rotation_to_drm_mask(rotation)) != 0U) {
    return Rotation::k0;
  }
  return rotation;
}

Renderer::Impl::BufferHotspot Renderer::Impl::buffer_hotspot() const noexcept {
  if (last_frame == nullptr) {
    return {};
  }

  // Apply the same rotation to the hotspot that blit_frame applied to
  // the pixels. For hardware rotation (effective_sw_rotation == k0 even
  // though impl_->rotation != k0) we still ship the source-orientation
  // hotspot: the kernel rotates both the pixels and the hotspot together
  // via the rotation property, so what HOTSPOT_X/Y sees is pre-rotation.
  const Rotation rot = effective_sw_rotation();
  const int fw = static_cast<int>(last_frame->width);
  const int fh = static_cast<int>(last_frame->height);
  int rx = last_frame->xhot;
  int ry = last_frame->yhot;
  std::uint32_t rw = last_frame->width;
  std::uint32_t rh = last_frame->height;
  switch (rot) {
    case Rotation::k0:
      break;
    case Rotation::k90:
      rx = fh - 1 - last_frame->yhot;
      ry = last_frame->xhot;
      rw = last_frame->height;
      rh = last_frame->width;
      break;
    case Rotation::k180:
      rx = fw - 1 - last_frame->xhot;
      ry = fh - 1 - last_frame->yhot;
      break;
    case Rotation::k270:
      rx = last_frame->yhot;
      ry = fw - 1 - last_frame->xhot;
      rw = last_frame->height;
      rh = last_frame->width;
      break;
  }

  // Scale the hotspot the same way blit_frame scaled the pixels.
  // last_blit_w/h reflect post-rotation, post-downscale dimensions;
  // when no downscale happened they equal min(rw, buffer.width()).
  // The integer-divide rounding here is the same one box_downscale
  // applies to its sampling — in both cases the hotspot tracks where
  // the visible tip ends up in buffer space.
  if (last_blit_w != 0 && last_blit_w != rw) {
    rx = static_cast<int>((static_cast<std::int64_t>(rx) * last_blit_w) / rw);
  }
  if (last_blit_h != 0 && last_blit_h != rh) {
    ry = static_cast<int>((static_cast<std::int64_t>(ry) * last_blit_h) / rh);
  }
  const std::uint32_t bw = (last_blit_w != 0) ? last_blit_w : rw;
  const std::uint32_t bh = (last_blit_h != 0) ? last_blit_h : rh;
  // Both ping-pong buffers share dimensions; commit_buffer() picks
  // whichever one stage_position will publish next, keeping the
  // hotspot consistent with the FB the kernel will scan out.
  const auto& cb = commit_buffer();
  const int x_off = (cb.width() > bw) ? static_cast<int>((cb.width() - bw) / 2) : 0;
  const int y_off = (cb.height() > bh) ? static_cast<int>((cb.height() - bh) / 2) : 0;
  return {rx + x_off, ry + y_off};
}

void Renderer::Impl::probe_plane_properties() noexcept {
  hotspot_x_prop.reset();
  hotspot_y_prop.reset();
  rotation_prop.reset();
  rotation_supported_mask = 0;
  zpos_prop.reset();
  if (path == PlanePath::kLegacy) {
    return;
  }
  if (zpos.has_value()) {
    if (auto id = props.property_id(plane_id, "zpos")) {
      zpos_prop = *id;
    }
  }
  if (auto id = props.property_id(plane_id, "HOTSPOT_X")) {
    hotspot_x_prop = *id;
  }
  if (auto id = props.property_id(plane_id, "HOTSPOT_Y")) {
    hotspot_y_prop = *id;
  }
  if (auto id = props.property_id(plane_id, "rotation")) {
    rotation_prop = *id;
    // The rotation prop is a BITMASK type: each enum entry's `value`
    // is the bit *index* (0..63), and a plane advertises support by
    // listing bits in its enums table. Unlisted bits will EINVAL at
    // atomic_check. i915's cursor plane is the live offender —
    // exposes only rotate-0 and rotate-180 — so we have to ask the
    // kernel rather than trust property-presence alone.
    if (auto* p = drmModeGetProperty(drm_fd, *id); p != nullptr) {
      for (int i = 0; i < p->count_enums; ++i) {
        rotation_supported_mask |= (1ULL << p->enums[i].value);
      }
      drmModeFreeProperty(p);
    }
    // Defensive floor: every kernel-shipped rotation prop includes
    // rotate-0. If the enum walk somehow returned nothing (driver bug
    // or a malformed prop), pretend k0 works so the rest of the code
    // can rely on the mask being non-zero whenever rotation_prop is.
    if (rotation_supported_mask == 0) {
      rotation_supported_mask = DRM_MODE_ROTATE_0;
    }
  }
}

// ---------------------------------------------------------------------------
// Impl: commit + stage
// ---------------------------------------------------------------------------

drm::expected<void, std::error_code> Renderer::Impl::stage_position(drm::AtomicRequest& req,
                                                                    int crtc_x, int crtc_y) const {
  const auto [px, py] = hotspot_adjust(crtc_x, crtc_y);

  auto add = [&](const char* name, std::uint64_t val) -> drm::expected<void, std::error_code> {
    auto prop_id = props.property_id(plane_id, name);
    if (!prop_id) {
      return drm::unexpected<std::error_code>(prop_id.error());
    }
    return req.add_property(plane_id, *prop_id, val);
  };

  // Full plane state every commit: drivers accept property-subset
  // commits, but a cursor plane that toggled off during a hide() needs
  // every field re-armed to go visible again, and it's cheaper to just
  // always write them than to track a dirty bitmap.
  //
  // commit_buffer() picks the back buffer when blit_frame has run
  // since the last successful commit, otherwise the active one. Both
  // ping-pong buffers share dimensions so CRTC_W/H and SRC_W/H read
  // the same regardless; FB_ID is what actually swaps.
  const auto& cb = commit_buffer();
  // rotation — optional (some planes don't expose it). Written on
  // every commit so the value is re-armed on the first post-resume
  // commit (fresh fd lost the prior kernel state) and so set_rotation
  // doesn't need its own commit path. When the requested rotation
  // isn't in the plane's supported mask, we send ROTATE_0 — blit_frame
  // pre-rotated the pixels in software for that case (see
  // effective_sw_rotation), so the scanout hardware just sees a k0
  // sprite.
  std::uint64_t hw_rotation = 0;
  if (rotation_prop) {
    const std::uint64_t want = rotation_to_drm_mask(rotation);
    hw_rotation = ((rotation_supported_mask & want) != 0U) ? want : DRM_MODE_ROTATE_0;
  }

  // Source rect is in 16.16 fixed-point; CRTC rect is plain pixels.
  drm::planes::detail::PlaneSpan x{px, cb.width(), 0,
                                   static_cast<std::uint64_t>(cb.width()) << 16U};
  drm::planes::detail::PlaneSpan y{py, cb.height(), 0,
                                   static_cast<std::uint64_t>(cb.height()) << 16U};
  // An overlay standing in for a cursor is clipped at the CRTC's top and
  // left edges: some drivers refuse a negative CRTC_X/CRTC_Y. Cursor planes
  // are not: i915 and amdgpu take a negative position there but refuse any
  // source offset.
  if (path == PlanePath::kAtomicOverlay && drm::planes::detail::clip_applies(hw_rotation, fourcc)) {
    (void)drm::planes::detail::clip_leading(x);
    (void)drm::planes::detail::clip_leading(y);
  }
  if (auto r = add("FB_ID", cb.fb_id()); !r) {
    return r;
  }
  if (auto r = add("CRTC_ID", crtc_id); !r) {
    return r;
  }
  if (auto r = add("CRTC_X", static_cast<std::uint64_t>(x.dst)); !r) {
    return r;
  }
  if (auto r = add("CRTC_Y", static_cast<std::uint64_t>(y.dst)); !r) {
    return r;
  }
  if (auto r = add("CRTC_W", x.dst_len); !r) {
    return r;
  }
  if (auto r = add("CRTC_H", y.dst_len); !r) {
    return r;
  }
  if (auto r = add("SRC_X", x.src); !r) {
    return r;
  }
  if (auto r = add("SRC_Y", y.src); !r) {
    return r;
  }
  if (auto r = add("SRC_W", x.src_len); !r) {
    return r;
  }
  if (auto r = add("SRC_H", y.src_len); !r) {
    return r;
  }
  if (rotation_prop) {
    if (auto r = req.add_property(plane_id, *rotation_prop, hw_rotation); !r) {
      return r;
    }
  }

  if (zpos_prop && zpos.has_value()) {
    if (auto r = req.add_property(plane_id, *zpos_prop, *zpos); !r) {
      return r;
    }
  }

  // HOTSPOT_X / HOTSPOT_Y — virtualized-driver hint. Only written if
  // the plane exposes the properties (probed once at create/resume).
  // Pre-blit (last_frame == nullptr) we skip the write — there's no
  // meaningful hotspot yet and we'd rather leave the prior value
  // than clobber it with a stale zero. buffer_hotspot() handles the
  // centering offset and, when we're pre-rotating in software, also
  // accounts for rotation — so HOTSPOT_X/Y always describes where the
  // tip lives in the buffer as it is actually pixel-blit.
  if (last_frame != nullptr) {
    const auto h = buffer_hotspot();
    // xhot/yhot are int in the XCursor format but are always >= 0 in
    // practice (libxcursor surfaces them as XCursorDim, unsigned).
    // Clamp defensively so a malformed file can't overflow the cast.
    const std::uint64_t hx = static_cast<std::uint64_t>(std::max(0, h.x));
    const std::uint64_t hy = static_cast<std::uint64_t>(std::max(0, h.y));
    if (hotspot_x_prop) {
      if (auto r = req.add_property(plane_id, *hotspot_x_prop, hx); !r) {
        return r;
      }
    }
    if (hotspot_y_prop) {
      if (auto r = req.add_property(plane_id, *hotspot_y_prop, hy); !r) {
        return r;
      }
    }
  }
  return {};
}

drm::expected<void, std::error_code> Renderer::Impl::commit_position(int crtc_x, int crtc_y) {
  if (path == PlanePath::kLegacy) {
    const auto [px, py] = hotspot_adjust(crtc_x, crtc_y);
    // Legacy install: point the CRTC at our GEM handle and place it in one
    // call. drmModeSetCursor alone shows the sprite where this CRTC last had
    // it, for a refresh or more when the move that follows has to wait.
    // Subsequent moves are cheap drmModeMoveCursor calls.
    if (first_commit_needed) {
      auto& ab = active_buffer();
      drm_mode_cursor install{};
      install.flags = DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE;
      install.crtc_id = crtc_id;
      install.x = px;
      install.y = py;
      install.width = ab.width();
      install.height = ab.height();
      install.handle = ab.handle();
      if (drmIoctl(drm_fd, DRM_IOCTL_MODE_CURSOR, &install) != 0) {
        return drm::unexpected<std::error_code>(std::error_code(errno, std::system_category()));
      }
      first_commit_needed = false;
      return {};
    }
    if (drmModeMoveCursor(drm_fd, crtc_id, px, py) != 0) {
      return drm::unexpected<std::error_code>(std::error_code(errno, std::system_category()));
    }
    return {};
  }

  // Atomic paths build a one-plane request and commit it.
  const drm::Device dev = drm::Device::from_fd(drm_fd);
  drm::AtomicRequest req(dev);
  if (!req.valid()) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::not_enough_memory));
  }
  if (auto r = stage_position(req, crtc_x, crtc_y); !r) {
    return r;
  }
  // First commit needs ALLOW_MODESET since we're enabling the plane;
  // later commits are plain flips. Blocking, because non-blocking
  // cursor commits contend with vblank pacing and EBUSY rapidly when
  // mouse events outpace the refresh rate.
  const std::uint32_t flags = first_commit_needed ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0U;
  if (auto r = req.commit(flags); !r) {
    return r;
  }
  first_commit_needed = false;
  // Publish the back buffer: scanout was reading from the (now-old)
  // active one, which the kernel held a reference to until the flip
  // landed. Swapping indices makes the buffer we just committed the
  // one a no-blit position commit will re-emit, while the next blit
  // will write into the buffer that's now safely off-screen.
  if (dirty_back) {
    active_idx ^= 1U;
    dirty_back = false;
  }
  return {};
}

// ---------------------------------------------------------------------------
// Plane selection + rotation setup
// ---------------------------------------------------------------------------

namespace {

struct SelectedPlane {
  std::uint32_t plane_id{0};
  PlanePath path{PlanePath::kLegacy};
  std::uint32_t cursor_max_w{0};
  std::uint32_t cursor_max_h{0};
  // The CRTC cursor plane the legacy ioctls drive, when legacy was preferred
  // over it.
  std::uint32_t legacy_plane_id{0};
  // Pixel format of the buffers (cursor_format.hpp); ARGB8888 on legacy.
  std::uint32_t fourcc{DRM_FORMAT_ARGB8888};
  // zpos to write on the atomic paths (cursor_zpos); nullopt leaves it.
  std::optional<std::uint64_t> zpos;
};

drm::expected<SelectedPlane, std::error_code> select_plane(const drm::Device& dev,
                                                           std::uint32_t crtc_index,
                                                           std::uint32_t forced_plane_id,
                                                           bool allow_legacy, bool prefer_legacy) {
  auto registry = drm::planes::PlaneRegistry::enumerate(dev);
  if (!registry) {
    return drm::unexpected<std::error_code>(registry.error());
  }

  // forced_plane_id bypasses the scan entirely — validate the plane
  // exists and carries a cursor format on this CRTC, then take it on trust.
  if (forced_plane_id != 0) {
    for (const auto& cap : registry->all()) {
      if (cap.id != forced_plane_id) {
        continue;
      }
      const auto fmt = detail::cursor_format(cap);
      if (!cap.compatible_with_crtc(crtc_index) || !fmt.has_value()) {
        return drm::unexpected<std::error_code>(std::make_error_code(std::errc::invalid_argument));
      }
      const auto path = cap.type == drm::planes::DRMPlaneType::CURSOR ? PlanePath::kAtomicCursor
                                                                      : PlanePath::kAtomicOverlay;
      return SelectedPlane{cap.id,
                           path,
                           cap.cursor_max_w,
                           cap.cursor_max_h,
                           0,
                           *fmt,
                           detail::cursor_zpos(cap, registry->blend_limit(crtc_index))};
    }
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::no_such_device));
  }

  const auto candidates = registry->for_crtc(crtc_index);

  // First choice: a CURSOR plane with a cursor format. These are
  // per-CRTC hardware scanout units with no z-ordering fuss, so they beat
  // overlay selection every time they exist.
  for (const auto* cap : candidates) {
    if (cap->type != drm::planes::DRMPlaneType::CURSOR) {
      continue;
    }
    if (const auto fmt = detail::cursor_format(*cap); fmt.has_value()) {
      if (prefer_legacy && allow_legacy) {
        // The legacy ioctls drive this same plane, asynchronously.
        return SelectedPlane{0, PlanePath::kLegacy, 0, 0, cap->id};
      }
      return SelectedPlane{cap->id,
                           PlanePath::kAtomicCursor,
                           cap->cursor_max_w,
                           cap->cursor_max_h,
                           0,
                           *fmt,
                           detail::cursor_zpos(*cap, registry->blend_limit(crtc_index))};
    }
  }

  // Second choice: an OVERLAY plane with a cursor format, preferring one not
  // already bound to another CRTC. Some platforms only expose a
  // handful of overlays; grabbing a free one matters when the
  // compositor wants the rest for layers. A multirect virtual plane is
  // skipped: the driver refuses it unless its parent is armed too.
  const drm::planes::PlaneCapabilities* chosen_overlay = nullptr;
  std::uint32_t chosen_fourcc = DRM_FORMAT_ARGB8888;
  for (const auto* cap : candidates) {
    const auto fmt = detail::cursor_format(*cap);
    if (cap->type != drm::planes::DRMPlaneType::OVERLAY || !fmt.has_value() ||
        cap->multirect_parent.has_value()) {
      continue;
    }
    if (plane_current_crtc(dev.fd(), cap->id) == 0) {
      chosen_overlay = cap;
      chosen_fourcc = *fmt;
      break;
    }
    if (chosen_overlay == nullptr) {
      chosen_overlay = cap;
      chosen_fourcc = *fmt;
    }
  }
  if (chosen_overlay != nullptr) {
    return SelectedPlane{chosen_overlay->id,
                         PlanePath::kAtomicOverlay,
                         0,
                         0,
                         0,
                         chosen_fourcc,
                         detail::cursor_zpos(*chosen_overlay, registry->blend_limit(crtc_index))};
  }

  if (allow_legacy) {
    return SelectedPlane{0, PlanePath::kLegacy, 0, 0};
  }

  return drm::unexpected<std::error_code>(std::make_error_code(std::errc::no_such_device));
}

}  // namespace

// ---------------------------------------------------------------------------
// create()
// ---------------------------------------------------------------------------

drm::expected<Renderer, std::error_code> Renderer::create(Device& dev, const RendererConfig& cfg) {
  if (cfg.crtc_id == 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::invalid_argument));
  }

  auto idx = crtc_index_for_id(dev.fd(), cfg.crtc_id);
  if (!idx) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::no_such_device));
  }

  auto selected = select_plane(dev, *idx, cfg.forced_plane_id, cfg.allow_legacy, cfg.prefer_legacy);
  if (!selected) {
    return drm::unexpected<std::error_code>(selected.error());
  }

  auto impl = std::make_unique<Impl>();
  impl->drm_fd = dev.fd();
  impl->crtc_id = cfg.crtc_id;
  impl->crtc_index = *idx;
  impl->plane_id = selected->plane_id;
  impl->reserved_plane_id =
      selected->path == PlanePath::kLegacy ? selected->legacy_plane_id : selected->plane_id;
  impl->forced_plane_id = cfg.forced_plane_id;
  impl->preferred_size = cfg.preferred_size;
  impl->path = selected->path;
  impl->fourcc = selected->fourcc;
  impl->zpos = selected->zpos;
  impl->rotation = cfg.rotation;
  impl->allow_legacy = cfg.allow_legacy;
  impl->clock = (cfg.clock != nullptr) ? cfg.clock : &drm::default_clock();

  // Buffer size. Atomic paths take the driver's cursor cap (if the
  // caller didn't pin a size) so HW-accelerated CURSOR planes get the
  // dimensions they want. Legacy is always 64 — the old drmModeSetCursor
  // call has no cap query and every driver hard-codes it.
  std::uint32_t w = cfg.preferred_size;
  std::uint32_t h = cfg.preferred_size;
  if (selected->path == PlanePath::kLegacy) {
    if (w == 0) {
      w = k_legacy_cursor_size;
    }
    if (h == 0) {
      h = k_legacy_cursor_size;
    }
  } else {
    if (w == 0) {
      std::uint64_t cap_w = 0;
      drmGetCap(dev.fd(), DRM_CAP_CURSOR_WIDTH, &cap_w);
      w = (cap_w != 0) ? static_cast<std::uint32_t>(cap_w) : k_legacy_cursor_size;
    }
    if (h == 0) {
      std::uint64_t cap_h = 0;
      drmGetCap(dev.fd(), DRM_CAP_CURSOR_HEIGHT, &cap_h);
      h = (cap_h != 0) ? static_cast<std::uint32_t>(cap_h) : k_legacy_cursor_size;
    }
  }

  // Legacy path: drmModeSetCursor has no TEST_ONLY, so fail fast with a
  // cursor *disable* (handle 0) as a probe. It's a harmless no-op on a
  // driver that actually has a legacy/emulated cursor (returns 0), but the
  // kernel rejects it with -ENXIO/-EINVAL on a controller that has no cursor
  // hardware at all (i.MX LCDIF/LCDIFv3, tilcdc) — exactly the case where
  // select_plane fell through to legacy because no CURSOR/OVERLAY plane
  // exists. Failing create() here lets the caller fall back to a composited
  // cursor instead of getting a Renderer that dies on its first show. A
  // permission failure (no DRM master) is reported distinctly so the caller
  // doesn't mistake "not master" for "no cursor hardware".
  if (impl->path == PlanePath::kLegacy) {
    if (drmModeSetCursor(dev.fd(), impl->crtc_id, 0, 0, 0) != 0) {
      const int probe_errno = errno;
      const bool denied = probe_errno == EACCES || probe_errno == EPERM;
      return drm::unexpected<std::error_code>(
          std::make_error_code(denied ? std::errc::permission_denied : std::errc::no_such_device));
    }
    if (auto r = impl->alloc_buffer(w, h); !r) {
      return drm::unexpected<std::error_code>(r.error());
    }
    if (cfg.rotation != Rotation::k0) {
      impl->free_buffer();
      return drm::unexpected<std::error_code>(std::make_error_code(std::errc::not_supported));
    }
  } else {
    // Atomic paths: cache properties first because the size probe
    // needs them to build a TEST_ONLY commit, then probe what the
    // kernel will actually accept. The probe owns the buffer alloc;
    // we just discover the dimension here for diagnostics.
    if (auto r = impl->props.cache_properties(dev.fd(), impl->plane_id, DRM_MODE_OBJECT_PLANE);
        !r) {
      return drm::unexpected<std::error_code>(r.error());
    }
    impl->probe_plane_properties();

    // The probe walks {256, 128, 64} downward from w. SRC and CRTC
    // sides match (see stage_position) so a square buffer is what
    // both the kernel atomic_check and the renderer's blit path
    // expect — h tracks w throughout.
    (void)impl->probe_acceptable_size(w);
    if (impl->active_buffer().empty()) {
      // Probe + fallback both failed to allocate — only happens on
      // CREATE_DUMB / ADDFB2 errors, which are the same failure modes
      // alloc_buffer would have surfaced before.
      return drm::unexpected<std::error_code>(std::make_error_code(std::errc::no_buffer_space));
    }

    // Rotation: hardware rotation is driven through the cached
    // rotation_prop by stage_position; planes that don't expose it
    // fall back to software pre-rotation inside blit_frame. Either
    // path handles non-k0 on atomic planes, so no up-front rejection
    // — only legacy SetCursor (handled above) has no rotation knob.
  }

  return Renderer(std::move(impl));
}

// ---------------------------------------------------------------------------
// Renderer special members + set_cursor
// ---------------------------------------------------------------------------

Renderer::Renderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Renderer::Renderer(Renderer&&) noexcept = default;
Renderer& Renderer::operator=(Renderer&&) noexcept = default;

Renderer::~Renderer() {
  if (!impl_ || impl_->drm_fd < 0) {
    return;
  }
  // Best-effort teardown: hide the cursor from the CRTC so the next
  // process doesn't inherit our sprite, then release the dumb buffer
  // + FB. We skip both if we're paused (a seat-revoked fd -ENODEVs on
  // every ioctl) or if nothing was ever installed (first_commit_needed
  // still true — atomic FB_ID=0 on a plane the kernel never saw us
  // use can return EINVAL).
  if (!impl_->paused && !impl_->first_commit_needed) {
    if (impl_->path == PlanePath::kLegacy) {
      drmModeSetCursor(impl_->drm_fd, impl_->crtc_id, 0, 0, 0);
    } else {
      const drm::Device tmp_dev = drm::Device::from_fd(impl_->drm_fd);
      drm::AtomicRequest req(tmp_dev);
      if (req.valid()) {
        if (auto fb = impl_->props.property_id(impl_->plane_id, "FB_ID")) {
          (void)req.add_property(impl_->plane_id, *fb, 0);
        }
        if (auto c = impl_->props.property_id(impl_->plane_id, "CRTC_ID")) {
          (void)req.add_property(impl_->plane_id, *c, 0);
        }
        (void)req.commit(0);
      }
    }
  }
  impl_->free_buffer();
}

drm::expected<void, std::error_code> Renderer::set_cursor(Cursor cursor) {
  // The single-owner path wraps the moved-in Cursor in a shared_ptr so
  // the two set_cursor overloads can share one assignment + first-blit
  // implementation. Allocation happens once per set_cursor call, which
  // is a shape-swap path (middle-click, digit-key) rather than a
  // per-event hot path.
  return set_cursor(std::make_shared<Cursor>(std::move(cursor)));
}

drm::expected<void, std::error_code> Renderer::set_cursor(std::shared_ptr<const Cursor> cursor) {
  if (!cursor) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::invalid_argument));
  }
  impl_->cursor = std::move(cursor);
  impl_->anim_start = impl_->clock->now();

  // Blit the first frame eagerly so the next commit has real pixels.
  // last_frame points into the shared Cursor's frame vector, whose
  // storage is stable for the Cursor's lifetime — the shared_ptr we
  // just assigned keeps it alive until the next set_cursor or until
  // this Renderer is destroyed.
  impl_->blit_frame(impl_->cursor->first());
  impl_->first_commit_needed = true;

  // Legacy needs an explicit re-upload of the new buffer contents
  // if we'd already installed it in a prior session — same-handle
  // re-uploads after a SetCursor are driver-dependent. Do nothing
  // here; commit_position() re-calls SetCursor on first_commit_needed.
  return {};
}

std::shared_ptr<const Cursor> Renderer::current_cursor() const noexcept {
  return impl_->cursor;
}

// ---------------------------------------------------------------------------
// move_to / tick / stage
// ---------------------------------------------------------------------------

drm::expected<void, std::error_code> Renderer::move_to(int crtc_x, int crtc_y) {
  if (!impl_->cursor) {
    return drm::unexpected<std::error_code>(
        std::make_error_code(std::errc::operation_not_permitted));
  }
  impl_->last_x = crtc_x;
  impl_->last_y = crtc_y;
  if (impl_->paused || !impl_->visible) {
    return {};
  }
  // Advance animation as a side effect so a caller that only drives
  // move_to() still gets animated cursors while the pointer is in
  // motion. tick() remains the authoritative path for idle animation.
  (void)impl_->advance(impl_->clock->now());
  return impl_->commit_position(crtc_x, crtc_y);
}

drm::expected<bool, std::error_code> Renderer::tick() {
  return tick(impl_->clock->now());
}

drm::expected<bool, std::error_code> Renderer::tick(drm::Clock::time_point now) {
  if (!impl_->cursor) {
    return drm::unexpected<std::error_code>(
        std::make_error_code(std::errc::operation_not_permitted));
  }
  if (impl_->paused || !impl_->visible) {
    return false;
  }
  if (!impl_->advance(now)) {
    return false;
  }
  if (auto r = impl_->commit_position(impl_->last_x, impl_->last_y); !r) {
    return drm::unexpected<std::error_code>(r.error());
  }
  return true;
}

drm::expected<bool, std::error_code> Renderer::stage(AtomicRequest& req, int crtc_x, int crtc_y,
                                                     bool& first_commit) {
  return stage(req, crtc_x, crtc_y, first_commit, impl_->clock->now());
}

drm::expected<bool, std::error_code> Renderer::stage(AtomicRequest& req, int crtc_x, int crtc_y,
                                                     bool& first_commit,
                                                     drm::Clock::time_point now) {
  if (!impl_->cursor) {
    return drm::unexpected<std::error_code>(
        std::make_error_code(std::errc::operation_not_permitted));
  }
  if (impl_->path == PlanePath::kLegacy) {
    // stage() is an atomic-only API — there's no way to coalesce
    // drmModeSetCursor into an AtomicRequest.
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::not_supported));
  }
  impl_->last_x = crtc_x;
  impl_->last_y = crtc_y;
  const bool reblit = impl_->advance(now);
  if (auto r = impl_->stage_position(req, crtc_x, crtc_y); !r) {
    return drm::unexpected<std::error_code>(r.error());
  }
  // The out-param tells the caller whether to OR ALLOW_MODESET into
  // its commit flags. We clear unconditionally after reporting: if the
  // caller's commit fails, the kernel state didn't advance, and the
  // caller must retry with ALLOW_MODESET set explicitly (the first
  // plane-enable always requires it regardless of our bookkeeping).
  first_commit = impl_->first_commit_needed;
  impl_->first_commit_needed = false;
  // Eagerly swap the ping-pong index so a follow-up blit_frame writes
  // into the buffer the caller's commit is *about* to retire from
  // scanout, not the one the request just published. The caller owns
  // the commit, so we can't observe success — if their commit fails,
  // the kernel still scans the (now-)back buffer and a subsequent
  // blit there will tear, no worse than the prior single-buffer
  // behavior. Successful commits — the common case — get the full
  // tear-free guarantee.
  if (impl_->dirty_back) {
    impl_->active_idx ^= 1U;
    impl_->dirty_back = false;
  }
  return reblit;
}

// ---------------------------------------------------------------------------
// show / hide
// ---------------------------------------------------------------------------

drm::expected<void, std::error_code> Renderer::hide() {
  if (!impl_->visible) {
    return {};
  }
  impl_->visible = false;
  if (impl_->paused) {
    return {};
  }
  if (impl_->path == PlanePath::kLegacy) {
    if (drmModeSetCursor(impl_->drm_fd, impl_->crtc_id, 0, 0, 0) != 0) {
      return drm::unexpected<std::error_code>(std::error_code(errno, std::system_category()));
    }
    // Any subsequent show() must re-upload the buffer — legacy
    // SetCursor(0) detaches the handle entirely.
    impl_->first_commit_needed = true;
    return {};
  }

  const drm::Device tmp_dev = drm::Device::from_fd(impl_->drm_fd);
  drm::AtomicRequest req(tmp_dev);
  if (!req.valid()) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::not_enough_memory));
  }
  auto add = [&](const char* name, std::uint64_t val) -> drm::expected<void, std::error_code> {
    auto prop_id = impl_->props.property_id(impl_->plane_id, name);
    if (!prop_id) {
      return drm::unexpected<std::error_code>(prop_id.error());
    }
    return req.add_property(impl_->plane_id, *prop_id, val);
  };
  if (auto r = add("FB_ID", 0); !r) {
    return r;
  }
  if (auto r = add("CRTC_ID", 0); !r) {
    return r;
  }
  if (auto r = req.commit(0); !r) {
    return r;
  }
  // Next show() resurrects the plane, which is a fresh enable from
  // the kernel's perspective — demands ALLOW_MODESET again.
  impl_->first_commit_needed = true;
  return {};
}

drm::expected<void, std::error_code> Renderer::show() {
  if (impl_->visible) {
    return {};
  }
  impl_->visible = true;
  if (!impl_->cursor || impl_->paused) {
    return {};
  }
  return impl_->commit_position(impl_->last_x, impl_->last_y);
}

// ---------------------------------------------------------------------------
// Session hooks
// ---------------------------------------------------------------------------

void Renderer::on_session_paused() noexcept {
  impl_->paused = true;
}

drm::expected<void, std::error_code> Renderer::on_session_resumed(int new_fd) {
  if (new_fd < 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::bad_file_descriptor));
  }

  // Old fd's kernel state is gone — we can't DESTROY_DUMB or RmFB on
  // it. But the mmap VMA persists past DRM-fd close (fd close doesn't
  // auto-munmap; VMAs hold their own file ref), so we must release it
  // explicitly or leak one VMA per VT switch on long-lived compositors.
  // drm::dumb::Buffer::forget() munmaps locally and drops the GEM/FB
  // handles without issuing ioctls against the dead fd. Snapshot the
  // dimensions from the active buffer (both ping-pong buffers share
  // size) so we can re-allocate on the new fd; both must be forgotten.
  const auto prev_w = impl_->active_buffer().width();
  const auto prev_h = impl_->active_buffer().height();
  for (auto& b : impl_->buffers) {
    b.forget();
  }
  impl_->props.clear();
  impl_->drm_fd = new_fd;

  if (auto r = impl_->alloc_buffer(prev_w, prev_h); !r) {
    return drm::unexpected<std::error_code>(r.error());
  }
  if (impl_->path != PlanePath::kLegacy) {
    if (auto r = impl_->props.cache_properties(new_fd, impl_->plane_id, DRM_MODE_OBJECT_PLANE);
        !r) {
      return drm::unexpected<std::error_code>(r.error());
    }
    impl_->probe_plane_properties();
  }

  impl_->paused = false;
  impl_->first_commit_needed = true;

  // Re-blit whatever frame the animation is on right now, so the
  // first post-resume commit carries the correct pixels. Skipped
  // when no cursor is bound (caller will call set_cursor() later).
  if (impl_->cursor) {
    const Cursor& bound = *impl_->cursor;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(impl_->clock->now() -
                                                                               impl_->anim_start);
    const Frame& f = bound.animated() ? bound.frame_at(elapsed) : bound.first();
    impl_->blit_frame(f);

    if (impl_->visible) {
      return impl_->commit_position(impl_->last_x, impl_->last_y);
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// Introspection
// ---------------------------------------------------------------------------

PlanePath Renderer::path() const noexcept {
  return impl_->path;
}

std::uint32_t Renderer::plane_id() const noexcept {
  return impl_->plane_id;
}

std::uint32_t Renderer::reserved_plane_id() const noexcept {
  return impl_->reserved_plane_id;
}

Rotation Renderer::rotation() const noexcept {
  return impl_->rotation;
}

drm::expected<void, std::error_code> Renderer::set_rotation(Rotation rotation) {
  if (impl_->rotation == rotation) {
    return {};
  }
  // Legacy drmModeSetCursor has no rotation channel at all — the
  // buffer is uploaded by handle, not by pixel content we control
  // past that point. Atomic planes handle both modes: hardware
  // rotation via the cached rotation_prop, or software pre-rotation
  // in blit_frame when the plane doesn't expose it.
  if (rotation != Rotation::k0 && impl_->path == PlanePath::kLegacy) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::not_supported));
  }

  // Snapshot whether SW pre-rotation was/will be in play across the
  // change. effective_sw_rotation() reads impl_->rotation, so we have
  // to sample old before mutating then sample new after. Re-blit
  // whenever either side does software work — old SW path means the
  // buffer is pre-rotated for the old angle; new SW path means we
  // need pixels laid out for the new one. The HW→HW transition (i915
  // 0↔180 for example) needs no re-blit; the kernel rotates at
  // scanout from the same source bytes.
  const Rotation old_eff = impl_->effective_sw_rotation();
  impl_->rotation = rotation;
  const Rotation new_eff = impl_->effective_sw_rotation();
  if ((old_eff != Rotation::k0 || new_eff != Rotation::k0) && impl_->last_frame != nullptr) {
    impl_->blit_frame(*impl_->last_frame);
  }

  // Commit immediately if there's something to display so the new
  // rotation takes effect without waiting for the next mouse event.
  // If no cursor is bound, the cursor is hidden, or the session is
  // paused, the stored value picks up on the next commit after
  // set_cursor() / show() / on_session_resumed() — stage_position
  // always re-emits the rotation prop when cached, and blit_frame
  // re-rotates when it isn't.
  if (impl_->cursor && impl_->visible && !impl_->paused) {
    return impl_->commit_position(impl_->last_x, impl_->last_y);
  }
  return {};
}

bool Renderer::has_hotspot_properties() const noexcept {
  return impl_->hotspot_x_prop.has_value() && impl_->hotspot_y_prop.has_value();
}

bool Renderer::has_hardware_rotation() const noexcept {
  // Per-rotation semantic: true iff the *current* rotation is being
  // driven by the kernel scanout, not pre-rotated by blit_frame. For
  // a plane like i915's cursor that only advertises 0/180 in its
  // bitmask, this returns true at k0/k180 and false at k90/k270 even
  // though the property itself is present. Matches the diagnostic
  // contract example callers want ("is HW handling this?") rather
  // than the static "does the property exist?" reading.
  return impl_->effective_sw_rotation() == Rotation::k0 && impl_->rotation_prop.has_value();
}

}  // namespace drm::cursor
