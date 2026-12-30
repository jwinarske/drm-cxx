// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <drm-cxx/detail/expected.hpp>
#include <drm-cxx/detail/span.hpp>
#include <drm-cxx/fmt/format_mod.hpp>

#include <cstdint>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace drm {
class Device;
}  // namespace drm

namespace drm::planes {

enum class DRMPlaneType : uint8_t {
  PRIMARY,
  OVERLAY,
  CURSOR,
};

/// Plane `COLOR_ENCODING` enum. Selects the YCbCr → RGB matrix the
/// display engine applies when scanning out a YUV format. Ignored by
/// the kernel for RGB formats. Writing a value that the plane doesn't
/// expose (because the property's enum table omits it) is silently
/// skipped at commit time — `PlaneCapabilities` caches the integer
/// each driver assigns to each entry, so callers can detect unsupported
/// values up front via the `color_encoding_*` optionals.
enum class ColorEncoding : uint8_t {
  BT_601,
  BT_709,
  BT_2020,
};

/// Plane `COLOR_RANGE` enum. Selects whether YCbCr 8-bit data is
/// interpreted as full-range (0..255) or limited-range (16..235 for
/// luma, 16..240 for chroma). Most camera and broadcast YCbCr is
/// limited-range; PC-generated YCbCr is sometimes full-range.
enum class ColorRange : uint8_t {
  Limited,
  Full,
};

/// Map a 16-bit layer alpha onto the range a plane advertises.
///
/// Alpha is a fraction of full opacity, so this rescales rather than clamps:
/// a layer at half alpha must become half of @p alpha_max, not @p alpha_max
/// itself. Clamping would turn every partially transparent layer opaque on a
/// plane advertising 8-bit alpha -- a silent visual bug. Rounds to nearest so
/// full opacity lands exactly on @p alpha_max, and is the identity for a plane
/// advertising the full 16 bits.
///
/// Writing an out-of-range alpha is not a soft failure: the kernel rejects the
/// whole atomic commit with EINVAL, which surfaces as a dropped layer that
/// mentions nothing about alpha.
[[nodiscard]] constexpr std::uint64_t rescale_alpha(std::uint64_t value,
                                                    std::uint64_t alpha_max) noexcept {
  constexpr std::uint64_t k_alpha_full = 0xFFFFU;
  const std::uint64_t clamped = value < k_alpha_full ? value : k_alpha_full;
  if (alpha_max >= k_alpha_full) {
    return clamped;
  }
  return ((clamped * alpha_max) + (k_alpha_full / 2U)) / k_alpha_full;
}

struct PlaneCapabilities {
  uint32_t id{};
  uint32_t possible_crtcs{};
  DRMPlaneType type{DRMPlaneType::OVERLAY};
  std::vector<uint32_t> formats;
  /// Canonical queryable view of the plane's IN_FORMATS: the (fourcc, modifier)
  /// pairs the plane can scan out. Built directly from the IN_FORMATS blob at
  /// enumeration; when the driver exposes no IN_FORMATS this records LINEAR for
  /// each advertised format (LINEAR-only). The allocator's edge predicate and
  /// scoring query this via `drm::fmt::layer_fits_plane()`.
  drm::fmt::FormatTable format_table;
  /// Precomputed bandwidth class for each distinct advertised modifier, sorted by
  /// modifier, so the allocator hot path never re-decodes modifier bits. Filled
  /// by `build_format_metadata()`; query via `bandwidth_class()`.
  std::vector<std::pair<uint64_t, drm::fmt::BandwidthClass>> modifier_classes;
  std::optional<uint64_t> zpos_min;
  std::optional<uint64_t> zpos_max;
  /// For a multirect "virtual" plane (the second rectangle of a hardware pipe
  /// some controllers publish as its own plane), the id of the parent plane it
  /// is only valid alongside; nullopt for ordinary planes. Read from the
  /// driver's read-only `capabilities` blob (`primary_smart_plane_id=`).
  std::optional<uint32_t> multirect_parent;
  /// Driver-private plane properties drm-cxx does not drive and writes 0 to
  /// ("no configuration") when it arms the plane, so state another client left
  /// there cannot reject or alter our frames: the downstream SDE driver's
  /// scaler_v2, csc_v1, excl_rect_v1 and LUT blobs. Property ids.
  std::vector<uint32_t> reset_on_arm_props;
  /// Supported rotation/reflect angles as a mask of DRM_MODE_ROTATE_* |
  /// DRM_MODE_REFLECT_* bits, harvested from the `"rotation"` bitmask
  /// property; 0 when the plane exposes no rotation property. A plane can
  /// have `supports_rotation == true` yet omit 90/270 here (0/180- or
  /// reflect-only), which is why the allocator gates on these bits.
  uint64_t rotation_bits{0};
  bool supports_rotation{false};
  /// Not a measured capability: KMS advertises no "can scale" property, and
  /// every atomic plane has SRC_W, so enumerate sets this on every plane. The
  /// atomic TEST decides whether a scaled layer fits (and the allocator's
  /// failure cache then deprioritizes a plane that refused it). false only when
  /// set explicitly, e.g. a fixture modelling a plane that cannot scale.
  bool supports_scaling{false};
  bool has_format_modifiers{false};
  /// True when the plane exposes the `"pixel blend mode"` enum property.
  /// Absence means the plane has no blend control and scanout is
  /// hardwired by the driver — typically opaque pixel-replace, so a
  /// transparent (alpha=0) source pixel paints opaque black over
  /// whatever lies beneath in the plane stack.
  bool has_pixel_blend_mode{false};
  /// True when the plane exposes the `"alpha"` u16 per-plane alpha
  /// property. Independent of `has_pixel_blend_mode` — some hardware
  /// exposes one without the other.
  bool has_per_plane_alpha{false};

  /// Largest value the plane's `"alpha"` property accepts, read from the
  /// property's advertised range. The DRM docs describe alpha as 16-bit, and
  /// 0xFFFF is the common maximum, but it is not guaranteed: vendor drivers
  /// ship 8-bit alpha and advertise [0, 255]. Writing 0xFFFF there makes the
  /// kernel reject the whole atomic commit with EINVAL -- which surfaces as a
  /// silently dropped layer, not as an alpha problem. Defaults to 0xFFFF for
  /// planes whose range cannot be read.
  std::uint64_t alpha_max{0xFFFFU};
  /// Cached enum integer for `"pixel blend mode" = "Pre-multiplied"`,
  /// when the plane advertises that enum value. The integer is
  /// driver-defined — the kernel hands back enum values in the order
  /// the driver registered them, so callers must look up by name.
  /// Use this to write the property via an atomic commit. nullopt
  /// when the property doesn't expose the value at all (rare).
  std::optional<uint64_t> blend_mode_premultiplied;
  /// As `blend_mode_premultiplied`, for `"Coverage"` (straight-alpha
  /// SRC_OVER). Most drivers expose both Coverage and Pre-multiplied;
  /// callers should prefer Pre-multiplied to match the canvas's
  /// internal premultiplied output convention.
  std::optional<uint64_t> blend_mode_coverage;
  /// As `blend_mode_premultiplied`, for `"None"` (pixel-replace, no
  /// blend). Surfaced for diagnostic / explicit-replace use cases.
  std::optional<uint64_t> blend_mode_none;
  /// True when the plane exposes the `"COLOR_ENCODING"` enum property.
  /// Only YCbCr-capable planes set this — RGB-only planes leave it
  /// false and `LayerScene` skips writing the property for them.
  bool has_color_encoding{false};
  /// Cached enum integer for each `COLOR_ENCODING` entry. nullopt when
  /// the plane lacks that specific entry (e.g. older drivers expose
  /// only BT.601 + BT.709, no BT.2020).
  std::optional<uint64_t> color_encoding_bt601;
  std::optional<uint64_t> color_encoding_bt709;
  std::optional<uint64_t> color_encoding_bt2020;
  /// True when the plane exposes the `"COLOR_RANGE"` enum property.
  bool has_color_range{false};
  /// Cached enum integer for each `COLOR_RANGE` entry. nullopt when
  /// the plane lacks that specific entry.
  std::optional<uint64_t> color_range_limited;
  std::optional<uint64_t> color_range_full;
  /// per-plane color pipeline (pre-blending CMS) on
  /// hardware that exposes it (amdgpu RDNA3+ via kernel 6.5+,
  /// Intel Battlemage / DG2). When all three are true the plane
  /// can apply per-layer EOTF inversion, gamut conversion, and an
  /// SDR-luminance multiplier *before* the kernel blends layers in
  /// linear-light, which is the only correct way to mix HDR + SDR
  /// layers on a single CRTC. Drivers that lack one or more of
  /// these properties (e.g. RDNA2, vkms, older i915) leave the
  /// corresponding flag false; LayerScene falls back to either the
  /// CRTC-side pipeline or pre-composition.
  bool has_plane_degamma_lut{false};
  bool has_plane_ctm{false};
  /// True when the plane exposes the `"PLANE_HDR_MULT"` u32
  /// property — a 16.16 fixed-point scalar multiplied with the
  /// post-DEGAMMA linear values. Used to lift SDR layers'
  /// luminance into the HDR blend space (e.g.
  /// `sdr_white_nits / 10000.0` on a PQ pipeline).
  bool has_plane_hdr_mult{false};
  /// Number of `drm_color_lut` entries `PLANE_DEGAMMA_LUT` expects.
  /// Zero when `has_plane_degamma_lut` is false.
  uint32_t plane_degamma_lut_size{};
  uint32_t cursor_max_w{};
  uint32_t cursor_max_h{};

  /// `fmt` is in the plane's bare format list, in some layout. Use scans_out()
  /// for a given buffer: a plane can list a format it scans out only
  /// compressed (RK3566 Cluster windows: AFBC alone in IN_FORMATS).
  [[nodiscard]] bool supports_format(uint32_t fmt) const;
  /// The plane scans out `fmt` with `modifier`: its IN_FORMATS table, or the
  /// bare list as LINEAR-only on a plane without IN_FORMATS. The allocator's
  /// placement predicate (fmt::layer_fits_plane).
  [[nodiscard]] bool scans_out(uint32_t fmt, uint64_t modifier) const;
  /// scans_out() for a linear buffer (dumb buffers, the composition canvas).
  [[nodiscard]] bool scans_out_linear(uint32_t fmt) const;

  [[nodiscard]] bool compatible_with_crtc(uint32_t crtc_index) const;

  /// Whether the plane can apply `rotation` (DRM_MODE_ROTATE_* |
  /// DRM_MODE_REFLECT_*). DRM_MODE_ROTATE_0 is the identity, which every plane
  /// scans out whether or not it has a rotation property; only the bits
  /// beyond it must appear in rotation_bits.
  [[nodiscard]] bool supports_rotation_value(uint64_t rotation) const;

  /// The precomputed bandwidth class for `modifier` (normally one of this plane's
  /// advertised modifiers). Falls back to a live `fmt::classify()` for a modifier
  /// not in the advertised set. O(log N) lookup.
  [[nodiscard]] drm::fmt::BandwidthClass bandwidth_class(uint64_t modifier) const noexcept;

  /// Populate `format_table` and `modifier_classes` from `format_modifiers` (or,
  /// when IN_FORMATS is absent, from the bare `formats` list as LINEAR-only).
  /// Called once per plane at registry construction; safe to re-run.
  void build_format_metadata();
};

class PlaneRegistry {
 public:
  static drm::expected<PlaneRegistry, std::error_code> enumerate(const Device& dev);

  // Build a registry directly from a caller-supplied capability list.
  // Used by synthetic-source consumers (notably unit tests for helpers
  // that take a `const PlaneRegistry&`) and by replay/snapshot tools
  // that have a serialized capability set rather than a live device.
  // The resulting registry behaves identically to one returned by
  // `enumerate` — `all()` and `for_crtc()` see the supplied entries.
  static PlaneRegistry from_capabilities(std::vector<PlaneCapabilities> caps);

  // Copying would invalidate the for_crtc cache (its pointers would
  // dangle into the source's `planes_`), and the enumerate-then-move
  // construction pattern is the only consumer; explicit delete keeps
  // accidental copies from compiling. Move preserves vector buffer
  // pointers, so the cache survives a move intact.
  PlaneRegistry() = default;
  PlaneRegistry(const PlaneRegistry&) = delete;
  PlaneRegistry& operator=(const PlaneRegistry&) = delete;
  PlaneRegistry(PlaneRegistry&&) noexcept = default;
  PlaneRegistry& operator=(PlaneRegistry&&) noexcept = default;
  ~PlaneRegistry() = default;

  /// A second registry of the same planes and blend limits, for another
  /// owner. Asks the kernel nothing; no plane is excluded from it.
  [[nodiscard]] PlaneRegistry clone() const;

  [[nodiscard]] drm::span<const PlaneCapabilities> all() const noexcept;

  /// Planes compatible with `crtc_index`, less the excluded ones. The
  /// returned reference is stable for the lifetime of the registry —
  /// `for_crtc` lazily populates a per-CRTC cache on first call so
  /// repeated lookups for the same CRTC are O(1) and allocation-free.
  /// Its contents change when set_excluded_planes() changes the set.
  [[nodiscard]] const std::vector<const PlaneCapabilities*>& for_crtc(uint32_t crtc_index) const;

  /// Planes for_crtc() leaves out: ones another user of the device holds
  /// (another scene in a SceneSet, on a plane several CRTCs share).
  /// Replaces the set; an empty span clears it. all() is unaffected.
  void set_excluded_planes(drm::span<const uint32_t> plane_ids);

  /// How many planes `crtc_index` can blend at once, when the driver says: one
  /// per mixer stage, from the CRTC's read-only `capabilities` blob
  /// (`max_blendstages`, less the base and secure-UI stages; the downstream
  /// SDE driver). Fewer than the planes it offers on such hardware. nullopt
  /// when the driver publishes no limit.
  [[nodiscard]] std::optional<uint32_t> blend_limit(uint32_t crtc_index) const;
  /// Set it by hand: fixtures, and registries built from_capabilities().
  void set_blend_limit(uint32_t crtc_index, uint32_t planes);

 private:
  std::vector<PlaneCapabilities> planes_;
  // Per-CRTC blend limits by CRTC index; absent when the driver gives none.
  std::unordered_map<uint32_t, uint32_t> blend_limits_;
  // Plane ids for_crtc() leaves out, sorted.
  std::vector<uint32_t> excluded_;
  // Lazy per-CRTC view; mutable so const lookups can populate it.
  // Pointers reference elements in `planes_`, whose addresses are
  // stable for the registry's lifetime (vector is built once in
  // enumerate() and never reallocated thereafter).
  mutable std::unordered_map<uint32_t, std::vector<const PlaneCapabilities*>> for_crtc_cache_;
};

}  // namespace drm::planes
