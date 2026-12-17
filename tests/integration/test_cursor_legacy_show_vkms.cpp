// SPDX-FileCopyrightText: (c) 2026 The drm-cxx Contributors
// SPDX-License-Identifier: MIT
//
// The legacy cursor is shown where it was asked to be. drmModeSetCursor alone
// shows it where its CRTC last had it, until a move that can wait a refresh or
// more (vc4, with the sprite partly past the left edge): a pointer entering a
// display flashed at the spot it had left it from.
//
// The cursor ioctls are recorded here and not passed on, so this needs no DRM
// master and changes no display. Runs against VKMS and self-skips when it
// isn't loaded.

#include "vkms_node.hpp"

#include <drm-cxx/core/device.hpp>
#include <drm-cxx/cursor/cursor.hpp>
#include <drm-cxx/cursor/renderer.hpp>
#include <drm-cxx/detail/span.hpp>

#include <drm.h>
#include <drm_mode.h>
#include <xf86drmMode.h>

#include <cstdint>
#include <dlfcn.h>
#include <gtest/gtest.h>
#include <utility>
#include <vector>

namespace {

struct CursorCall {
  bool sets_image{false};
  bool moves{false};
  std::uint32_t handle{0};
  int x{0};
  int y{0};
};

std::vector<CursorCall>& calls() {
  static std::vector<CursorCall> recorded;
  return recorded;
}

}  // namespace

// The executable's definitions are found before libdrm's.
extern "C" int drmModeSetCursor(int /*fd*/, std::uint32_t /*crtc*/, std::uint32_t handle,
                                std::uint32_t /*w*/, std::uint32_t /*h*/) {
  calls().push_back({true, false, handle, 0, 0});
  return 0;
}

extern "C" int drmModeMoveCursor(int /*fd*/, std::uint32_t /*crtc*/, int x, int y) {
  calls().push_back({false, true, 0, x, y});
  return 0;
}

extern "C" int drmIoctl(int fd, unsigned long request, void* arg) {
  if (request == DRM_IOCTL_MODE_CURSOR) {
    const auto* c = static_cast<const drm_mode_cursor*>(arg);
    calls().push_back({(c->flags & DRM_MODE_CURSOR_BO) != 0, (c->flags & DRM_MODE_CURSOR_MOVE) != 0,
                       c->handle, c->x, c->y});
    return 0;
  }
  using Fn = int (*)(int, unsigned long, void*);
  static const auto next = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "drmIoctl"));
  return next(fd, request, arg);
}

namespace {

// The one call that put an image on the CRTC, or null.
const CursorCall* the_call_that_shows() {
  const CursorCall* found = nullptr;
  for (const auto& c : calls()) {
    if (c.sets_image && c.handle != 0) {
      if (found != nullptr) {
        return nullptr;
      }
      found = &c;
    }
  }
  return found;
}

TEST(CursorLegacyShow, TheImageAndItsPositionGoInOneCall) {
  const auto node = drm::test::find_vkms_node();
  if (!node.has_value()) {
    GTEST_SKIP() << "no vkms card";
  }
  auto dev = drm::Device::open(*node);
  ASSERT_TRUE(dev.has_value());
  ASSERT_TRUE(dev->enable_universal_planes().has_value());
  (void)dev->enable_atomic();
  auto* res = drmModeGetResources(dev->fd());
  ASSERT_NE(res, nullptr);
  const std::uint32_t crtc = res->count_crtcs > 0 ? res->crtcs[0] : 0;
  drmModeFreeResources(res);
  ASSERT_NE(crtc, 0U);

  drm::cursor::RendererConfig cfg;
  cfg.crtc_id = crtc;
  cfg.prefer_legacy = true;
  auto renderer = drm::cursor::Renderer::create(*dev, cfg);
  if (!renderer.has_value()) {
    GTEST_SKIP() << "no legacy cursor here: " << renderer.error().message();
  }
  const std::vector<std::uint32_t> pixels(64UL * 64UL, 0xFFFFFFFFU);
  auto sprite = drm::cursor::Cursor::from_argb(
      drm::span<const std::uint32_t>(pixels.data(), pixels.size()), 64, 64, 0, 0);
  ASSERT_TRUE(sprite.has_value());
  ASSERT_TRUE(renderer->set_cursor(std::move(*sprite)).has_value());

  calls().clear();
  ASSERT_TRUE(renderer->move_to(40, 50).has_value());
  ASSERT_TRUE(renderer->move_to(41, 51).has_value());
  ASSERT_TRUE(renderer->hide().has_value());
  ASSERT_FALSE(calls().empty());
  EXPECT_EQ(calls().back().handle, 0U);

  // Placed while hidden, as a pointer coming back to this display is.
  calls().clear();
  ASSERT_TRUE(renderer->move_to(-10, 300).has_value());
  EXPECT_TRUE(calls().empty()) << "a hidden cursor was driven";
  ASSERT_TRUE(renderer->show().has_value());
  const CursorCall* shown = the_call_that_shows();
  ASSERT_NE(shown, nullptr);
  EXPECT_TRUE(shown->moves) << "shown where the CRTC last had it";
  EXPECT_EQ(shown->x, -10);
  EXPECT_EQ(shown->y, 300);

  // Moves after that do not set the image again.
  calls().clear();
  ASSERT_TRUE(renderer->move_to(5, 301).has_value());
  ASSERT_EQ(calls().size(), 1U);
  EXPECT_FALSE(calls().front().sets_image);
  EXPECT_EQ(calls().front().x, 5);
  EXPECT_EQ(calls().front().y, 301);
}

}  // namespace
