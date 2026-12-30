// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT

#include "planes/allocator.hpp"
#include "planes/plane_registry.hpp"

#include <drm-cxx/fmt/format_mod.hpp>

#include <drm_fourcc.h>
#include <drm_mode.h>

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <utility>
#include <vector>

TEST(PlaneCapabilitiesTest, SupportsFormat) {
  drm::planes::PlaneCapabilities caps;
  caps.formats = {0x34325258, 0x34325241};  // XRGB8888, ARGB8888

  EXPECT_TRUE(caps.supports_format(0x34325258));
  EXPECT_TRUE(caps.supports_format(0x34325241));
  EXPECT_FALSE(caps.supports_format(0x36314752));  // RGB565
}

TEST(PlaneCapabilitiesTest, LayerFitsPlaneFromInFormats) {
  // IN_FORMATS present: the (format, modifier) pairs are authoritative. Exact
  // pairs match; INVALID is LINEAR-equivalent; a vendor tiling matches only where
  // it is listed; a format absent from the table is rejected.
  constexpr uint64_t k_afbc_like = (1ULL << 56) | 1;
  drm::planes::PlaneCapabilities caps;
  caps.formats = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_RGB565};
  caps.format_table = drm::fmt::FormatTable::from_pairs(std::vector<std::pair<uint32_t, uint64_t>>{
      {DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
      {DRM_FORMAT_XRGB8888, k_afbc_like},
      {DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
  });
  caps.has_format_modifiers = true;
  caps.build_format_metadata();

  const auto fits = [&](uint32_t f, uint64_t m) {
    return drm::fmt::layer_fits_plane(caps.format_table, f, drm::fmt::Modifier{m});
  };
  EXPECT_TRUE(fits(DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR));
  EXPECT_TRUE(fits(DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID));  // INVALID == LINEAR
  EXPECT_TRUE(fits(DRM_FORMAT_XRGB8888, k_afbc_like));             // vendor tiling listed
  EXPECT_TRUE(fits(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
  EXPECT_FALSE(fits(DRM_FORMAT_ARGB8888, k_afbc_like));          // tiling not listed for ARGB
  EXPECT_FALSE(fits(DRM_FORMAT_RGB565, DRM_FORMAT_MOD_LINEAR));  // format not in the table
}

TEST(PlaneCapabilitiesTest, LayerFitsPlaneLinearOnlyWhenNoInFormats) {
  // No IN_FORMATS: build_format_metadata synthesizes LINEAR for each bare format.
  // LINEAR / INVALID fit; a non-trivial modifier does not; an absent format does not.
  drm::planes::PlaneCapabilities caps;
  caps.formats = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888};
  caps.has_format_modifiers = false;
  caps.build_format_metadata();

  const auto fits = [&](uint32_t f, uint64_t m) {
    return drm::fmt::layer_fits_plane(caps.format_table, f, drm::fmt::Modifier{m});
  };
  EXPECT_TRUE(fits(DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR));
  EXPECT_TRUE(fits(DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID));
  EXPECT_TRUE(fits(DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
  constexpr uint64_t k_afbc_like = (1ULL << 56) | 1;
  EXPECT_FALSE(fits(DRM_FORMAT_XRGB8888, k_afbc_like));          // no IN_FORMATS evidence
  EXPECT_FALSE(fits(DRM_FORMAT_RGB565, DRM_FORMAT_MOD_LINEAR));  // format not advertised
}

TEST(PlaneCapabilitiesTest, FormatTableLinearOnlyWhenNoInFormats) {
  // No IN_FORMATS: build_format_metadata records LINEAR for each bare format.
  drm::planes::PlaneCapabilities caps;
  caps.formats = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888};
  caps.has_format_modifiers = false;
  caps.build_format_metadata();

  EXPECT_TRUE(
      caps.format_table.supports(DRM_FORMAT_XRGB8888, drm::fmt::Modifier{DRM_FORMAT_MOD_LINEAR}));
  EXPECT_TRUE(
      caps.format_table.supports(DRM_FORMAT_ARGB8888, drm::fmt::Modifier{DRM_FORMAT_MOD_LINEAR}));
  constexpr uint64_t k_afbc_like = (1ULL << 56) | 1;
  EXPECT_FALSE(caps.format_table.supports(DRM_FORMAT_XRGB8888, drm::fmt::Modifier{k_afbc_like}));
  EXPECT_EQ(caps.bandwidth_class(DRM_FORMAT_MOD_LINEAR), drm::fmt::BandwidthClass::Linear);
}

TEST(PlaneCapabilitiesTest, BandwidthClassMatchesClassify) {
  // Precomputed per-modifier class equals a live classify() for each advertised
  // modifier, and an unadvertised modifier falls back to classify() (not Linear).
  constexpr uint64_t k_afbc_like = (1ULL << 56) | 1;
  drm::planes::PlaneCapabilities caps;
  caps.format_table = drm::fmt::FormatTable::from_pairs(std::vector<std::pair<uint32_t, uint64_t>>{
      {DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
      {DRM_FORMAT_XRGB8888, k_afbc_like},
  });
  caps.has_format_modifiers = true;
  caps.build_format_metadata();

  EXPECT_EQ(caps.bandwidth_class(DRM_FORMAT_MOD_LINEAR),
            drm::fmt::classify(drm::fmt::Modifier{DRM_FORMAT_MOD_LINEAR}));
  EXPECT_EQ(caps.bandwidth_class(k_afbc_like), drm::fmt::classify(drm::fmt::Modifier{k_afbc_like}));
  constexpr uint64_t k_unadvertised = (uint64_t{0x02} << 56) | 9;
  EXPECT_EQ(caps.bandwidth_class(k_unadvertised),
            drm::fmt::classify(drm::fmt::Modifier{k_unadvertised}));
}

TEST(PlaneCapabilitiesTest, CrtcCompatibility) {
  drm::planes::PlaneCapabilities caps;
  caps.possible_crtcs = 0b0101;  // CRTCs 0 and 2

  EXPECT_TRUE(caps.compatible_with_crtc(0));
  EXPECT_FALSE(caps.compatible_with_crtc(1));
  EXPECT_TRUE(caps.compatible_with_crtc(2));
  EXPECT_FALSE(caps.compatible_with_crtc(3));
}

// Index 32 and up has no bit in the 32-bit mask: false, not bit (index % 32).
TEST(PlaneCapabilitiesTest, CrtcIndexBeyondMaskIsIncompatible) {
  drm::planes::PlaneCapabilities caps;
  caps.possible_crtcs = 0xFFFFFFFFU;
  EXPECT_TRUE(caps.compatible_with_crtc(31));
  EXPECT_FALSE(caps.compatible_with_crtc(32));
  EXPECT_FALSE(caps.compatible_with_crtc(33));
  EXPECT_FALSE(caps.compatible_with_crtc(0xFFFFFFFFU));
}

TEST(PlaneCapabilitiesTest, DefaultValues) {
  drm::planes::PlaneCapabilities const caps;

  EXPECT_EQ(caps.id, 0U);
  EXPECT_EQ(caps.possible_crtcs, 0U);
  EXPECT_EQ(caps.type, drm::planes::DRMPlaneType::OVERLAY);
  EXPECT_TRUE(caps.formats.empty());
  EXPECT_FALSE(caps.zpos_min.has_value());
  EXPECT_FALSE(caps.zpos_max.has_value());
  EXPECT_FALSE(caps.supports_rotation);
  EXPECT_FALSE(caps.supports_scaling);
}

TEST(PowerAwareBias, BandwidthClassBonus) {
  using drm::planes::bandwidth_class_bonus;
  // LINEAR composites cheaply — no placement bonus.
  EXPECT_EQ(bandwidth_class_bonus(DRM_FORMAT_MOD_LINEAR), 0);
  // Tiled: better DRAM locality — small bonus.
  EXPECT_EQ(bandwidth_class_bonus(DRM_FORMAT_MOD_BROADCOM_VC4_T_TILED), 1);
  // Compressed (AFBC / DCC): biggest saving — direct scanout avoids a GPU
  // decompress, so the matcher should most strongly keep it on a plane.
  EXPECT_EQ(bandwidth_class_bonus(DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_16x16)), 2);
  EXPECT_EQ(bandwidth_class_bonus(DRM_FORMAT_MOD_QCOM_COMPRESSED), 2);
  // The ordering (compressed > tiled > linear) is what biases placement.
  EXPECT_GT(bandwidth_class_bonus(DRM_FORMAT_MOD_QCOM_COMPRESSED),
            bandwidth_class_bonus(DRM_FORMAT_MOD_BROADCOM_VC4_T_TILED));
  EXPECT_GT(bandwidth_class_bonus(DRM_FORMAT_MOD_BROADCOM_VC4_T_TILED),
            bandwidth_class_bonus(DRM_FORMAT_MOD_LINEAR));

  // The BandwidthClass overload (used with the plane's precomputed class) maps
  // identically to the modifier overload.
  using drm::fmt::BandwidthClass;
  EXPECT_EQ(bandwidth_class_bonus(BandwidthClass::Linear), 0);
  EXPECT_EQ(bandwidth_class_bonus(BandwidthClass::Tiling), 1);
  EXPECT_EQ(bandwidth_class_bonus(BandwidthClass::Compression), 2);
}

TEST(PowerAwareBias, CostBias) {
  using drm::planes::cost_bias;
  constexpr std::uint64_t k_mb = std::uint64_t{1024} * 1024;
  // Bucketed 0..3 by per-frame scanout bytes: tiny overlays get nothing, a 1080p
  // RGBA frame (~8 MB) biases toward a plane, a 4K frame (~33 MB) most of all.
  EXPECT_EQ(cost_bias(0), 0);
  EXPECT_EQ(cost_bias(k_mb / 2), 0);                        // < 1 MB
  EXPECT_EQ(cost_bias(2U * k_mb), 1);                       // small overlay
  EXPECT_EQ(cost_bias(std::uint64_t(1920) * 1080 * 4), 2);  // 1080p RGBA ~8 MB
  EXPECT_EQ(cost_bias(std::uint64_t(3840) * 2160 * 4), 3);  // 4K RGBA ~33 MB
  // Monotonic and bounded at 3.
  EXPECT_GE(cost_bias(std::uint64_t(7680) * 4320 * 4), cost_bias(std::uint64_t(1920) * 1080 * 4));
  EXPECT_EQ(cost_bias(std::uint64_t(1) << 40), 3);  // saturates
}

// The scoring penalty counts rejections, not visits. It used to subtract the
// raw hit count, which grew on success too -- so a plane the kernel kept
// accepting decayed at the same rate as one it kept rejecting, and the search
// walked away from the only plane that worked. Measured on a display with one
// usable primary out of five: the accepted plane was chosen ten times and then
// never again while the allocator cycled seven overlays, all rejected.
TEST(TestCacheTest, SuccessesAreNotCountedAsFailures) {
  drm::planes::TestCache cache;
  constexpr std::size_t kHash = 0x1234;

  for (int i = 0; i < 5; ++i) {
    cache.record(97, kHash, true);
  }
  EXPECT_EQ(cache.failure_count(97, kHash), 0U)
      << "a plane the kernel accepts must carry no penalty, however often it "
         "is used";
  EXPECT_EQ(cache.lookup(97, kHash), std::optional<bool>(true));
}

TEST(TestCacheTest, FailuresAccumulate) {
  drm::planes::TestCache cache;
  constexpr std::size_t kHash = 0x1234;

  cache.record(100, kHash, false);
  EXPECT_EQ(cache.failure_count(100, kHash), 1U);
  cache.record(100, kHash, false);
  EXPECT_EQ(cache.failure_count(100, kHash), 2U);
  EXPECT_EQ(cache.lookup(100, kHash), std::optional<bool>(false));
}

// A combination that starts failing and then succeeds stops being penalized:
// the verdict is the latest one, not a tally of history. Without this a plane
// that was rejected while some other state was wrong would stay penalized
// after the real cause was fixed.
TEST(TestCacheTest, LatestVerdictWins) {
  drm::planes::TestCache cache;
  constexpr std::size_t kHash = 0x1234;

  cache.record(97, kHash, false);
  cache.record(97, kHash, false);
  EXPECT_EQ(cache.failure_count(97, kHash), 2U);

  cache.record(97, kHash, true);
  EXPECT_EQ(cache.failure_count(97, kHash), 0U);
  EXPECT_EQ(cache.lookup(97, kHash), std::optional<bool>(true));
}

// Untouched combinations are unknown, not failed.
TEST(TestCacheTest, UnknownIsNotAFailure) {
  drm::planes::TestCache cache;
  EXPECT_EQ(cache.failure_count(999, 0x1U), 0U);
  EXPECT_FALSE(cache.lookup(999, 0x1U).has_value());
}

namespace {

// RK3566 Cluster window: ARGB8888/XRGB8888 listed, but IN_FORMATS gives each
// only an AFBC modifier, no LINEAR (#364).
drm::planes::PlaneCapabilities afbc_only_plane() {
  constexpr std::uint64_t k_afbc = 0x0800000000000001ULL;
  drm::planes::PlaneCapabilities caps;
  caps.formats = {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888};
  caps.format_table =
      drm::fmt::FormatTable::from_pairs(std::vector<std::pair<std::uint32_t, std::uint64_t>>{
          {DRM_FORMAT_ARGB8888, k_afbc}, {DRM_FORMAT_XRGB8888, k_afbc}});
  caps.has_format_modifiers = true;
  caps.build_format_metadata();
  return caps;
}

}  // namespace

TEST(PlaneCapabilitiesTest, ScansOutReadsInFormats) {
  constexpr std::uint64_t k_afbc = 0x0800000000000001ULL;
  const auto caps = afbc_only_plane();
  EXPECT_TRUE(caps.supports_format(DRM_FORMAT_ARGB8888));
  EXPECT_FALSE(caps.scans_out_linear(DRM_FORMAT_ARGB8888));
  EXPECT_TRUE(caps.scans_out(DRM_FORMAT_ARGB8888, k_afbc));
}

TEST(PlaneCapabilitiesTest, ScansOutWithoutInFormatsIsLinearOnly) {
  drm::planes::PlaneCapabilities caps;
  caps.formats = {DRM_FORMAT_XRGB8888};
  EXPECT_TRUE(caps.scans_out_linear(DRM_FORMAT_XRGB8888));
  EXPECT_FALSE(caps.scans_out(DRM_FORMAT_XRGB8888, 0x0800000000000001ULL));
  EXPECT_FALSE(caps.scans_out_linear(DRM_FORMAT_ARGB8888));
}

// DRM_MODE_ROTATE_0 is the identity: a plane without a rotation property
// (rotation_bits 0, as on tidss) still takes an unrotated layer, and only the
// bits beyond it need support.
TEST(PlaneCapabilitiesTest, RotateZeroNeedsNoRotationProperty) {
  const drm::planes::PlaneCapabilities none;
  EXPECT_TRUE(none.supports_rotation_value(0));
  EXPECT_TRUE(none.supports_rotation_value(DRM_MODE_ROTATE_0));
  EXPECT_FALSE(none.supports_rotation_value(DRM_MODE_ROTATE_90));
  EXPECT_FALSE(none.supports_rotation_value(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X));

  drm::planes::PlaneCapabilities flips;
  flips.supports_rotation = true;
  flips.rotation_bits = DRM_MODE_ROTATE_0 | DRM_MODE_ROTATE_180 | DRM_MODE_REFLECT_X;
  EXPECT_TRUE(flips.supports_rotation_value(DRM_MODE_ROTATE_0));
  EXPECT_TRUE(flips.supports_rotation_value(DRM_MODE_ROTATE_180));
  EXPECT_TRUE(flips.supports_rotation_value(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X));
  EXPECT_FALSE(flips.supports_rotation_value(DRM_MODE_ROTATE_90));
  EXPECT_FALSE(flips.supports_rotation_value(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y));
}

// set_excluded_planes leaves planes out of for_crtc and refills the cached
// view in place: a reference taken earlier sees the change.
TEST(PlaneRegistryTest, ExcludedPlanesLeaveForCrtcInPlace) {
  std::vector<drm::planes::PlaneCapabilities> caps(3);
  for (std::uint32_t i = 0; i < caps.size(); ++i) {
    caps[i].id = 10 + i;
    caps[i].possible_crtcs = 0x3;
  }
  auto reg = drm::planes::PlaneRegistry::from_capabilities(std::move(caps));
  const auto& view = reg.for_crtc(0);
  ASSERT_EQ(view.size(), 3U);
  const std::array<std::uint32_t, 1> claimed{11};
  reg.set_excluded_planes(claimed);
  ASSERT_EQ(view.size(), 2U);
  EXPECT_EQ(view[0]->id, 10U);
  EXPECT_EQ(view[1]->id, 12U);
  EXPECT_EQ(reg.for_crtc(1).size(), 2U) << "a view built after the change";
  EXPECT_EQ(reg.all().size(), 3U);
  reg.set_excluded_planes({});
  EXPECT_EQ(view.size(), 3U);
}

// A clone holds the planes and blend limits, not the exclusions, and shares
// nothing with the registry it came from.
TEST(PlaneRegistryTest, CloneOutlivesItsSource) {
  std::vector<drm::planes::PlaneCapabilities> caps(2);
  for (std::uint32_t i = 0; i < caps.size(); ++i) {
    caps[i].id = 10 + i;
    caps[i].possible_crtcs = 0x1;
  }
  std::optional<drm::planes::PlaneRegistry> reg(
      drm::planes::PlaneRegistry::from_capabilities(std::move(caps)));
  reg->set_blend_limit(0, 5);
  const std::array<std::uint32_t, 1> claimed{11};
  reg->set_excluded_planes(claimed);
  ASSERT_EQ(reg->for_crtc(0).size(), 1U);

  const auto copy = reg->clone();
  reg.reset();
  ASSERT_EQ(copy.for_crtc(0).size(), 2U);
  EXPECT_EQ(copy.for_crtc(0)[1]->id, 11U);
  EXPECT_EQ(copy.blend_limit(0), std::optional<std::uint32_t>(5));
}
