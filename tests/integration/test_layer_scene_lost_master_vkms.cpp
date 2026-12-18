// SPDX-FileCopyrightText: (c) 2026 The drm-cxx Contributors
// SPDX-License-Identifier: MIT
//
// LayerScene after the seat loses DRM master (a VT switch: the kernel revokes
// master before libseat's pause callback arrives). A frame that needs a fresh
// plane search must fail with EACCES rather than send its layers to
// composition. Composition there builds a composition target -- a GPU
// compositor with its own EGL display and render-node fds where EGL is
// available -- for a frame that can never be committed, and it stays for the
// life of the scene.
//
// Runs against VKMS (`sudo modprobe vkms enable_overlay=1`) and self-skips
// when it isn't loaded, or when the kernel won't let this process drop and
// retake master. Set DRM_CXX_TEST_CARD=/dev/dri/cardN for real hardware.

#include "vkms_node.hpp"

#include <drm-cxx/core/device.hpp>
#include <drm-cxx/detail/expected.hpp>
#include <drm-cxx/planes/plane_registry.hpp>
#include <drm-cxx/scene/commit_report.hpp>
#include <drm-cxx/scene/dumb_buffer_source.hpp>
#include <drm-cxx/scene/layer_desc.hpp>
#include <drm-cxx/scene/layer_handle.hpp>
#include <drm-cxx/scene/layer_scene.hpp>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <system_error>
#include <utility>

namespace {

struct Output {
  std::uint32_t crtc_id{0};
  std::uint32_t crtc_index{0};
  std::uint32_t connector_id{0};
  drmModeModeInfo mode{};
};

std::optional<Output> pick_output(int fd) {
  auto* res = drmModeGetResources(fd);
  if (res == nullptr) {
    return std::nullopt;
  }
  std::optional<Output> out;
  for (int i = 0; i < res->count_connectors && !out.has_value(); ++i) {
    auto* conn = drmModeGetConnector(fd, res->connectors[i]);
    if (conn == nullptr) {
      continue;
    }
    if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0 &&
        conn->count_encoders > 0) {
      if (auto* enc = drmModeGetEncoder(fd, conn->encoders[0]); enc != nullptr) {
        for (int c = 0; c < res->count_crtcs; ++c) {
          if ((enc->possible_crtcs & (1U << static_cast<unsigned>(c))) != 0) {
            out = Output{res->crtcs[c], static_cast<std::uint32_t>(c), conn->connector_id,
                         conn->modes[0]};
            break;
          }
        }
        drmModeFreeEncoder(enc);
      }
    }
    drmModeFreeConnector(conn);
  }
  drmModeFreeResources(res);
  return out;
}

drm::expected<drm::scene::LayerHandle, std::error_code> add_layer(drm::scene::LayerScene& scene,
                                                                  drm::Device& dev, std::uint32_t w,
                                                                  std::uint32_t h, std::int32_t x,
                                                                  int zpos) {
  auto src = drm::scene::DumbBufferSource::create(dev, w, h, DRM_FORMAT_ARGB8888);
  if (!src) {
    return drm::unexpected<std::error_code>(src.error());
  }
  drm::scene::LayerDesc desc;
  desc.source = std::move(*src);
  desc.display.src_rect = drm::scene::Rect{0, 0, w, h};
  desc.display.dst_rect = drm::scene::Rect{x, 0, w, h};
  desc.display.zpos = zpos;
  return scene.add_layer(std::move(desc));
}

}  // namespace

TEST(LayerSceneLostMasterVkms, AFullSearchOnLostMasterDoesNotComposite) {
  const auto node = drm::test::find_test_card_or_vkms();
  if (!node) {
    GTEST_SKIP() << "VKMS not loaded";
  }
  auto dev = drm::Device::open(*node);
  ASSERT_TRUE(dev.has_value()) << dev.error().message();
  ASSERT_TRUE(dev->enable_universal_planes().has_value());
  ASSERT_TRUE(dev->enable_atomic().has_value());
  const int fd = dev->fd();
  const auto out = pick_output(fd);
  ASSERT_TRUE(out.has_value());

  auto registry = drm::planes::PlaneRegistry::enumerate(*dev);
  ASSERT_TRUE(registry.has_value());
  bool overlay = false;
  for (const auto* cap : registry->for_crtc(out->crtc_index)) {
    overlay = overlay || (cap->type == drm::planes::DRMPlaneType::OVERLAY &&
                          cap->scans_out_linear(DRM_FORMAT_ARGB8888));
  }
  if (!overlay) {
    GTEST_SKIP() << "no ARGB8888 overlay plane on this CRTC";
  }

  drm::scene::LayerScene::Config cfg;
  cfg.crtc_id = out->crtc_id;
  cfg.connector_id = out->connector_id;
  cfg.mode = out->mode;
  auto scene = drm::scene::LayerScene::create(*dev, cfg);
  ASSERT_TRUE(scene.has_value()) << scene.error().message();
  ASSERT_TRUE(add_layer(**scene, *dev, out->mode.hdisplay, out->mode.vdisplay, 0, 0).has_value());
  int built = 0;
  (*scene)->set_commit_hook([&](drm::AtomicRequest&) -> drm::expected<void, std::error_code> {
    ++built;
    return {};
  });
  auto first = (*scene)->commit();
  ASSERT_TRUE(first.has_value()) << first.error().message();
  ASSERT_EQ(built, 1);

  if (drmDropMaster(fd) != 0) {
    GTEST_SKIP() << "this process may not drop master";
  }
  // A new layer skips the warm start, so the allocator runs a full search,
  // every TEST of which now fails on the revoked master.
  ASSERT_TRUE(add_layer(**scene, *dev, 64, 64, 32, 1).has_value());
  auto lost = (*scene)->commit();
  ASSERT_FALSE(lost.has_value());
  EXPECT_EQ(lost.error(), std::errc::permission_denied);
  EXPECT_EQ(built, 1) << "a frame was built, its layers composited, for a revoked master";

  ASSERT_EQ(drmSetMaster(fd), 0);
  ASSERT_TRUE((*scene)->on_session_resumed(*dev).has_value());
  auto back = (*scene)->commit();
  ASSERT_TRUE(back.has_value()) << back.error().message();
  EXPECT_EQ(back->layers_assigned, 2U);
  EXPECT_EQ(back->layers_composited, 0U);
}
