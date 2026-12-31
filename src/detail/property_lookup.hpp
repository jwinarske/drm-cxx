// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <xf86drmMode.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

namespace drm::detail {

// drmModeGetProperty, asked once per property id. A driver attaches the same
// property to many objects, so a walk over all planes otherwise repeats the
// two ioctls behind each call for every plane.
//
// For one walk over one device: ids mean nothing on another fd.
class PropertyLookup {
 public:
  explicit PropertyLookup(int fd) noexcept : fd_(fd) {}

  // Null when the kernel refuses the id. Owned by this object.
  [[nodiscard]] const drmModePropertyRes* get(std::uint32_t id) {
    const auto it = known_.find(id);
    if (it != known_.end()) {
      return it->second.get();
    }
    Property prop(drmModeGetProperty(fd_, id), drmModeFreeProperty);
    if (!prop) {
      return nullptr;
    }
    return known_.emplace(id, std::move(prop)).first->second.get();
  }

 private:
  using Property = std::unique_ptr<drmModePropertyRes, decltype(&drmModeFreeProperty)>;

  int fd_;
  std::unordered_map<std::uint32_t, Property> known_;
};

}  // namespace drm::detail
