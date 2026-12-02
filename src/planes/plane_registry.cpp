// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT

#include "plane_registry.hpp"

#include "../core/device.hpp"
#include "multirect.hpp"

#include <drm-cxx/detail/expected.hpp>
#include <drm-cxx/detail/span.hpp>
#include <drm-cxx/fmt/format_mod.hpp>

#include <drm.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace drm::planes {

bool PlaneCapabilities::supports_format(const uint32_t fmt) const {
  return std::find(formats.begin(), formats.end(), fmt) != formats.end();
}

bool PlaneCapabilities::scans_out(const uint32_t fmt, const uint64_t modifier) const {
  const drm::fmt::Modifier m{modifier};
  if (!has_format_modifiers) {
    // No IN_FORMATS: the bare list, linear only.
    return (m.is_linear() || m.is_invalid()) && supports_format(fmt);
  }
  return drm::fmt::layer_fits_plane(format_table, fmt, m);
}

bool PlaneCapabilities::scans_out_linear(const uint32_t fmt) const {
  return scans_out(fmt, DRM_FORMAT_MOD_LINEAR);
}

bool PlaneCapabilities::supports_rotation_value(const uint64_t rotation) const {
  const uint64_t needed = rotation & ~static_cast<uint64_t>(DRM_MODE_ROTATE_0);
  return (rotation_bits & needed) == needed;
}

bool PlaneCapabilities::compatible_with_crtc(const uint32_t crtc_index) const {
  // possible_crtcs is a 32-bit mask; a larger index has no bit (and shifting
  // by it is undefined).
  if (crtc_index >= 32U) {
    return false;
  }
  return (possible_crtcs & (1U << crtc_index)) != 0;
}

drm::fmt::BandwidthClass PlaneCapabilities::bandwidth_class(
    const uint64_t modifier) const noexcept {
  const auto it = std::lower_bound(modifier_classes.begin(), modifier_classes.end(), modifier,
                                   [](const std::pair<uint64_t, drm::fmt::BandwidthClass>& e,
                                      uint64_t m) { return e.first < m; });
  if (it != modifier_classes.end() && it->first == modifier) {
    return it->second;
  }
  // Not an advertised modifier — decode it live rather than guess.
  return drm::fmt::classify(drm::fmt::Modifier{modifier});
}

void PlaneCapabilities::build_format_metadata() {
  // parse_in_formats_blob() fills format_table directly from the IN_FORMATS blob
  // (and sets has_format_modifiers). A plane that exposes no IN_FORMATS leaves it
  // empty; synthesize LINEAR-only for each advertised format so the allocator can
  // still place linear buffers on it.
  if (format_table.all().empty() && !formats.empty()) {
    std::vector<std::pair<uint32_t, uint64_t>> linear_pairs;
    linear_pairs.reserve(formats.size());
    for (const uint32_t fmt : formats) {
      linear_pairs.emplace_back(fmt, DRM_FORMAT_MOD_LINEAR);
    }
    format_table = drm::fmt::FormatTable::from_pairs(linear_pairs);
  }

  // Precompute one bandwidth class per distinct advertised modifier.
  modifier_classes.clear();
  for (const drm::fmt::FormatMod& fm : format_table.all()) {
    modifier_classes.emplace_back(fm.modifier.value, drm::fmt::classify(fm.modifier));
  }
  std::sort(modifier_classes.begin(), modifier_classes.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  modifier_classes.erase(
      std::unique(modifier_classes.begin(), modifier_classes.end(),
                  [](const auto& a, const auto& b) { return a.first == b.first; }),
      modifier_classes.end());
}

namespace {

// Downstream SDE plane properties whose 0 means "no configuration": a scaler
// or colour-conversion setup, an exclusion rectangle, a LUT. drm-cxx drives
// none of them, so it zeroes them on arming (PlaneCapabilities::
// reset_on_arm_props) rather than inherit another client's.
bool is_reset_on_arm(const char* name) {
  static constexpr std::array<std::string_view, 8> k_names{"scaler_v2",
                                                           "csc_v1",
                                                           "excl_rect_v1",
                                                           "lut_ed",
                                                           "lut_cir",
                                                           "lut_sep",
                                                           "SDE_VIG_3D_LUT_GAMUT_V5",
                                                           "SDE_VIG_1D_LUT_IGC_V5"};
  return std::find(k_names.begin(), k_names.end(), std::string_view(name)) != k_names.end();
}

DRMPlaneType parse_plane_type(const int fd, const uint32_t plane_id) {
  auto* props = drmModeObjectGetProperties(fd, plane_id, DRM_MODE_OBJECT_PLANE);
  if (props == nullptr) {
    return DRMPlaneType::OVERLAY;
  }

  const auto prop_ids = drm::span<const uint32_t>(props->props, props->count_props);
  const auto prop_vals = drm::span<const uint64_t>(props->prop_values, props->count_props);

  DRMPlaneType result = DRMPlaneType::OVERLAY;
  for (uint32_t i = 0; i < props->count_props; ++i) {
    auto* prop = drmModeGetProperty(fd, prop_ids[i]);
    if (prop == nullptr) {
      continue;
    }

    if (std::strcmp(prop->name, "type") == 0) {
      if (const auto val = prop_vals[i]; val == DRM_PLANE_TYPE_PRIMARY) {
        result = DRMPlaneType::PRIMARY;
      } else if (val == DRM_PLANE_TYPE_CURSOR) {
        result = DRMPlaneType::CURSOR;
      } else {
        result = DRMPlaneType::OVERLAY;
      }
      drmModeFreeProperty(prop);
      break;
    }
    drmModeFreeProperty(prop);
  }
  drmModeFreeObjectProperties(props);
  return result;
}

void parse_in_formats_blob(const int fd, const uint32_t blob_id, PlaneCapabilities& caps) {
  auto* blob = drmModeGetPropertyBlob(fd, blob_id);
  if (blob == nullptr) {
    return;
  }
  // Decode the raw IN_FORMATS blob straight into the canonical FormatTable, which
  // sorts + de-dups internally and parses alignment-safely (the same path
  // FormatTable::from_plane uses). has_format_modifiers records that the driver
  // exposed a real IN_FORMATS blob, distinct from the LINEAR-only synthesis
  // build_format_metadata() applies to planes that expose none.
  caps.format_table = drm::fmt::FormatTable::from_blob(blob->data, blob->length);
  caps.has_format_modifiers = !caps.format_table.all().empty();

  drmModeFreePropertyBlob(blob);
}

void detect_plane_capabilities(const int fd, const uint32_t plane_id, PlaneCapabilities& caps) {
  auto* props = drmModeObjectGetProperties(fd, plane_id, DRM_MODE_OBJECT_PLANE);
  if (props == nullptr) {
    return;
  }

  const auto prop_ids = drm::span<const uint32_t>(props->props, props->count_props);
  const auto prop_vals = drm::span<const uint64_t>(props->prop_values, props->count_props);

  for (uint32_t i = 0; i < props->count_props; ++i) {
    auto* prop = drmModeGetProperty(fd, prop_ids[i]);
    if (prop == nullptr) {
      continue;
    }

    if (std::strcmp(prop->name, "zpos") == 0) {
      // For range properties, extract min/max
      if (((prop->flags & DRM_MODE_PROP_RANGE) != 0U) && prop->count_values >= 2) {
        const auto prop_values = drm::span<const uint64_t>(prop->values, prop->count_values);
        caps.zpos_min = prop_values[0];
        caps.zpos_max = prop_values[1];
      } else {
        caps.zpos_min = prop_vals[i];
        caps.zpos_max = prop_vals[i];
      }
    } else if (std::strcmp(prop->name, "rotation") == 0) {
      caps.supports_rotation = true;
      // Bitmask property: each enum names one DRM_MODE_ROTATE_*/REFLECT_*
      // bit at index en.value. Harvest the union so callers can tell a
      // 90/270-capable plane from a 0/180-or-reflect-only one.
      if ((prop->flags & DRM_MODE_PROP_BITMASK) != 0U) {
        const auto enums = drm::span<const drm_mode_property_enum>(prop->enums, prop->count_enums);
        for (const auto& en : enums) {
          if (en.value < 64U) {
            caps.rotation_bits |= (uint64_t{1} << en.value);
          }
        }
      }
    } else if (std::strcmp(prop->name, "capabilities") == 0 &&
               (prop->flags & DRM_MODE_PROP_BLOB) != 0U && prop_vals[i] != 0U) {
      // Driver-private text blob; only its multirect marker is consumed.
      if (auto* blob = drmModeGetPropertyBlob(fd, static_cast<uint32_t>(prop_vals[i]));
          blob != nullptr) {
        caps.multirect_parent = detail::parse_multirect_parent(
            std::string_view(static_cast<const char*>(blob->data), blob->length));
        drmModeFreePropertyBlob(blob);
      }
    } else if (is_reset_on_arm(prop->name)) {
      caps.reset_on_arm_props.push_back(prop->prop_id);
    } else if (std::strcmp(prop->name, "SRC_W") == 0) {
      // Every atomic plane has SRC_W; nothing in KMS says whether it scales.
      // Assume it can and let the TEST decide (see supports_scaling).
      caps.supports_scaling = true;
    } else if (std::strcmp(prop->name, "IN_FORMATS") == 0) {
      // The property value is a blob id; the blob carries (format,
      // modifier) pairs the plane can scan out. Drivers that don't expose
      // IN_FORMATS (older kernels, some embedded stacks) leave
      // has_format_modifiers false, and build_format_metadata() then
      // synthesizes a LINEAR-only FormatTable from the bare format list.
      parse_in_formats_blob(fd, static_cast<uint32_t>(prop_vals[i]), caps);
    } else if (std::strcmp(prop->name, "pixel blend mode") == 0) {
      // Enum property: kernel exposes blend modes as named integers.
      // Each driver registers its own ordering, so the integer for
      // "Pre-multiplied" varies — cache the per-plane mapping here so
      // arm_composition_canvas can write the right value.
      caps.has_pixel_blend_mode = true;
      if ((prop->flags & DRM_MODE_PROP_ENUM) != 0U) {
        const auto enums = drm::span<const drm_mode_property_enum>(prop->enums, prop->count_enums);
        for (const auto& en : enums) {
          if (std::strcmp(en.name, "Pre-multiplied") == 0) {
            caps.blend_mode_premultiplied = en.value;
          } else if (std::strcmp(en.name, "Coverage") == 0) {
            caps.blend_mode_coverage = en.value;
          } else if (std::strcmp(en.name, "None") == 0) {
            caps.blend_mode_none = en.value;
          }
        }
      }
    } else if (std::strcmp(prop->name, "alpha") == 0) {
      caps.has_per_plane_alpha = true;
      // Honor the advertised maximum rather than assuming the 16-bit
      // full-scale the DRM docs describe; see PlaneCapabilities::alpha_max.
      if ((prop->flags & DRM_MODE_PROP_RANGE) != 0U && prop->count_values >= 2) {
        caps.alpha_max = prop->values[1];
      }
    } else if (std::strcmp(prop->name, "COLOR_ENCODING") == 0) {
      caps.has_color_encoding = true;
      if ((prop->flags & DRM_MODE_PROP_ENUM) != 0U) {
        const auto enums = drm::span<const drm_mode_property_enum>(prop->enums, prop->count_enums);
        for (const auto& en : enums) {
          if (std::strcmp(en.name, "ITU-R BT.601 YCbCr") == 0) {
            caps.color_encoding_bt601 = en.value;
          } else if (std::strcmp(en.name, "ITU-R BT.709 YCbCr") == 0) {
            caps.color_encoding_bt709 = en.value;
          } else if (std::strcmp(en.name, "ITU-R BT.2020 YCbCr") == 0) {
            caps.color_encoding_bt2020 = en.value;
          }
        }
      }
    } else if (std::strcmp(prop->name, "COLOR_RANGE") == 0) {
      caps.has_color_range = true;
      if ((prop->flags & DRM_MODE_PROP_ENUM) != 0U) {
        const auto enums = drm::span<const drm_mode_property_enum>(prop->enums, prop->count_enums);
        for (const auto& en : enums) {
          if (std::strcmp(en.name, "YCbCr limited range") == 0) {
            caps.color_range_limited = en.value;
          } else if (std::strcmp(en.name, "YCbCr full range") == 0) {
            caps.color_range_full = en.value;
          }
        }
      }
    } else if (std::strcmp(prop->name, "PLANE_DEGAMMA_LUT") == 0) {
      caps.has_plane_degamma_lut = true;
    } else if (std::strcmp(prop->name, "PLANE_DEGAMMA_LUT_SIZE") == 0) {
      // Immutable range property: upper bound is the LUT row count
      // the driver expects in the blob. Mirrors CRTC
      // *_LUT_SIZE handling.
      if (((prop->flags & DRM_MODE_PROP_RANGE) != 0U) && prop->count_values >= 1) {
        caps.plane_degamma_lut_size = static_cast<std::uint32_t>(prop_vals[i]);
      }
    } else if (std::strcmp(prop->name, "PLANE_CTM") == 0) {
      caps.has_plane_ctm = true;
    } else if (std::strcmp(prop->name, "PLANE_HDR_MULT") == 0) {
      caps.has_plane_hdr_mult = true;
    }

    drmModeFreeProperty(prop);
  }
  drmModeFreeObjectProperties(props);
}

}  // namespace

drm::expected<PlaneRegistry, std::error_code> PlaneRegistry::enumerate(const Device& dev) {
  int const fd = dev.fd();

  auto* plane_res = drmModeGetPlaneResources(fd);
  if (plane_res == nullptr) {
    return drm::unexpected<std::error_code>(std::error_code(errno, std::system_category()));
  }

  PlaneRegistry registry;
  registry.planes_.reserve(plane_res->count_planes);

  const auto plane_ids = drm::span<const uint32_t>(plane_res->planes, plane_res->count_planes);

  // Cursor size limits are device-wide caps; they bound CURSOR planes only.
  // 0 when the driver reports none (the allocator's guard then stays off).
  std::uint64_t cursor_w = 0;
  std::uint64_t cursor_h = 0;
  if (drmGetCap(fd, DRM_CAP_CURSOR_WIDTH, &cursor_w) != 0) {
    cursor_w = 0;
  }
  if (drmGetCap(fd, DRM_CAP_CURSOR_HEIGHT, &cursor_h) != 0) {
    cursor_h = 0;
  }

  for (uint32_t i = 0; i < plane_res->count_planes; ++i) {
    auto* plane = drmModeGetPlane(fd, plane_ids[i]);
    if (plane == nullptr) {
      continue;
    }

    PlaneCapabilities caps;
    caps.id = plane->plane_id;
    caps.possible_crtcs = plane->possible_crtcs;
    caps.formats.assign(plane->formats, plane->formats + plane->count_formats);
    caps.type = parse_plane_type(fd, plane->plane_id);
    if (caps.type == DRMPlaneType::CURSOR) {
      caps.cursor_max_w = static_cast<uint32_t>(cursor_w);
      caps.cursor_max_h = static_cast<uint32_t>(cursor_h);
    }

    detect_plane_capabilities(fd, plane->plane_id, caps);
    caps.build_format_metadata();

    drmModeFreePlane(plane);
    registry.planes_.push_back(std::move(caps));
  }

  drmModeFreePlaneResources(plane_res);

  // Per-CRTC blend limits from the CRTC's `capabilities` blob, where the
  // driver publishes one (downstream SDE). Best-effort: absent means none.
  if (auto* res = drmModeGetResources(fd); res != nullptr) {
    const auto crtcs = drm::span<const uint32_t>(res->crtcs, res->count_crtcs);
    for (std::size_t c = 0; c < crtcs.size(); ++c) {
      auto* props = drmModeObjectGetProperties(fd, crtcs[c], DRM_MODE_OBJECT_CRTC);
      if (props == nullptr) {
        continue;
      }
      const auto ids = drm::span<const uint32_t>(props->props, props->count_props);
      const auto vals = drm::span<const uint64_t>(props->prop_values, props->count_props);
      for (std::size_t i = 0; i < ids.size(); ++i) {
        auto* prop = drmModeGetProperty(fd, ids[i]);
        if (prop == nullptr) {
          continue;
        }
        if (std::strcmp(prop->name, "capabilities") == 0 &&
            (prop->flags & DRM_MODE_PROP_BLOB) != 0U && vals[i] != 0U) {
          if (auto* blob = drmModeGetPropertyBlob(fd, static_cast<uint32_t>(vals[i]));
              blob != nullptr) {
            if (const auto limit = detail::parse_blend_limit(
                    std::string_view(static_cast<const char*>(blob->data), blob->length))) {
              registry.blend_limits_[static_cast<uint32_t>(c)] = *limit;
            }
            drmModeFreePropertyBlob(blob);
          }
        }
        drmModeFreeProperty(prop);
      }
      drmModeFreeObjectProperties(props);
    }
    drmModeFreeResources(res);
  }
  return registry;
}

std::optional<uint32_t> PlaneRegistry::blend_limit(uint32_t crtc_index) const {
  if (const auto it = blend_limits_.find(crtc_index); it != blend_limits_.end()) {
    return it->second;
  }
  return std::nullopt;
}

void PlaneRegistry::set_blend_limit(uint32_t crtc_index, uint32_t planes) {
  blend_limits_[crtc_index] = planes;
}

PlaneRegistry PlaneRegistry::from_capabilities(std::vector<PlaneCapabilities> caps) {
  PlaneRegistry registry;
  registry.planes_ = std::move(caps);
  // Callers (tests / replay) supply raw format_modifiers or formats; derive the
  // FormatTable + bandwidth-class metadata the same way enumerate() does.
  for (auto& plane : registry.planes_) {
    plane.build_format_metadata();
  }
  return registry;
}

drm::span<const PlaneCapabilities> PlaneRegistry::all() const noexcept {
  return planes_;
}

const std::vector<const PlaneCapabilities*>& PlaneRegistry::for_crtc(uint32_t crtc_index) const {
  if (auto it = for_crtc_cache_.find(crtc_index); it != for_crtc_cache_.end()) {
    return it->second;
  }
  std::vector<const PlaneCapabilities*> result;
  for (const auto& p : planes_) {
    if (p.compatible_with_crtc(crtc_index) &&
        !std::binary_search(excluded_.begin(), excluded_.end(), p.id)) {
      result.push_back(&p);
    }
  }
  return for_crtc_cache_.emplace(crtc_index, std::move(result)).first->second;
}

void PlaneRegistry::set_excluded_planes(drm::span<const uint32_t> plane_ids) {
  // Steady state: the same sorted set again, checked without allocating.
  if (std::is_sorted(plane_ids.begin(), plane_ids.end()) &&
      std::equal(plane_ids.begin(), plane_ids.end(), excluded_.begin(), excluded_.end())) {
    return;
  }
  std::vector<uint32_t> next(plane_ids.begin(), plane_ids.end());
  std::sort(next.begin(), next.end());
  next.erase(std::unique(next.begin(), next.end()), next.end());
  if (next == excluded_) {
    return;
  }
  excluded_ = std::move(next);
  // Refill each cached view in place: callers hold references to them.
  for (auto& [crtc_index, view] : for_crtc_cache_) {
    view.clear();
    for (const auto& p : planes_) {
      if (p.compatible_with_crtc(crtc_index) &&
          !std::binary_search(excluded_.begin(), excluded_.end(), p.id)) {
        view.push_back(&p);
      }
    }
  }
}

}  // namespace drm::planes
