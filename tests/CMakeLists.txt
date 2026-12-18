# SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
# SPDX-License-Identifier: MIT

# Prefer a consumer-provided gtest; otherwise fetch it.
find_package(GTest CONFIG QUIET)
if(NOT GTest_FOUND)
  include(FetchContent)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
    GIT_SHALLOW    TRUE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(BUILD_GMOCK   OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif()

include(GoogleTest)

set(DRM_CXX_TESTS
  test_format
  test_property_store
  test_device
  test_atomic_builder
  test_sync_fence
  test_matching
  test_layer
  test_output
  test_plane_allocator
  test_zpos_order
  test_layer_groups
  test_cursor_format
  test_multirect
  test_source_mirror
  test_plane_clip
  test_plane_alpha
  test_mode
  test_display
  test_color_pipeline_curves
  test_connector_capabilities
  test_hdr_metadata
  test_hdr_metadata_cache
  test_output_signaling
  test_tone_mapper
  test_gbm
  test_dumb_buffer
  test_buffer_mapping
  test_format_mod
  test_negotiate
  test_buffer_ring
  test_frame_economy
  test_vk_handle
  test_scanout_target
  test_driver_profile
  test_mode_list
  test_dma_buf_source_cache
  test_dumb_scanout_sink
  test_acquire_fence
  test_v4l2_plane_layout
  test_log)

if(DRM_CXX_HAS_INPUT)
  list(APPEND DRM_CXX_TESTS
    test_input
    test_key_repeater)
endif()

if(DRM_CXX_HAS_XCURSOR)
  list(APPEND DRM_CXX_TESTS
    test_cursor_theme
    test_cursor_cursor)
endif()

if(DRM_CXX_HAS_BLEND2D)
  list(APPEND DRM_CXX_TESTS
    test_capture_snapshot
    test_csd_theme
    test_csd_surface
    test_csd_shadow_cache
    test_csd_renderer
    test_csd_animator
    test_csd_overlay_reservation
    test_csd_presenter_plane
    test_csd_presenter_composite
    test_csd_presenter_fb
    test_csd_probe_presenter)
endif()

list(APPEND DRM_CXX_TESTS test_add_framebuffer_spans)

foreach(_t ${DRM_CXX_TESTS})
  add_executable(${_t} unit/${_t}.cpp)
  target_link_libraries(${_t} PRIVATE
    drm-cxx::drm-cxx
    GTest::gtest
    GTest::gtest_main)
  gtest_discover_tests(${_t})
endforeach()

# write_jpg round-trip test — links libjpeg directly to decode what the
# encoder produced, so it's wired explicitly (the foreach targets only link
# drm-cxx). Gated on both Blend2D (Image) and libjpeg, matching the source.
if(DRM_CXX_HAS_BLEND2D AND DRM_CXX_HAS_LIBJPEG)
  add_executable(test_capture_jpg unit/test_capture_jpg.cpp)
  target_link_libraries(test_capture_jpg PRIVATE
    drm-cxx::drm-cxx
    PkgConfig::libjpeg
    GTest::gtest
    GTest::gtest_main)
  gtest_discover_tests(test_capture_jpg)
endif()

# DumbRingSource integration test — plain CHECK harness (not gtest), lives under
# integration/, needs a dumb-capable card (skips if none). Wired explicitly.
add_executable(test_dumb_ring_source integration/test_dumb_ring_source.cpp)
target_link_libraries(test_dumb_ring_source PRIVATE drm-cxx::drm-cxx)
add_test(NAME test_dumb_ring_source COMMAND test_dumb_ring_source)

# DmaBufSourceCache integration test (gtest) — needs a dumb+modeset card; skips
# if none. Not blend2d-gated.
add_executable(test_dumb_buffer_vkms integration/test_dumb_buffer_vkms.cpp)
target_link_libraries(test_dumb_buffer_vkms PRIVATE
  drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
gtest_discover_tests(test_dumb_buffer_vkms)

add_executable(test_dma_buf_source_cache_vkms integration/test_dma_buf_source_cache_vkms.cpp)
target_link_libraries(test_dma_buf_source_cache_vkms PRIVATE
  drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
gtest_discover_tests(test_dma_buf_source_cache_vkms)

add_executable(test_external_dma_buf_ring_vkms integration/test_external_dma_buf_ring_vkms.cpp)
target_link_libraries(test_external_dma_buf_ring_vkms PRIVATE
  drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
gtest_discover_tests(test_external_dma_buf_ring_vkms)

add_executable(test_external_dma_buf_pool_vkms integration/test_external_dma_buf_pool_vkms.cpp)
target_link_libraries(test_external_dma_buf_pool_vkms PRIVATE
  drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
gtest_discover_tests(test_external_dma_buf_pool_vkms)

add_executable(test_external_dma_buf_ring_scene_vkms integration/test_external_dma_buf_ring_scene_vkms.cpp)
target_link_libraries(test_external_dma_buf_ring_scene_vkms PRIVATE
  drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
gtest_discover_tests(test_external_dma_buf_ring_scene_vkms)

# DumbScanoutSink page-flip integration test (gtest) — needs vkms; skips if none.
add_executable(test_dumb_scanout_sink_vkms integration/test_dumb_scanout_sink_vkms.cpp)
target_link_libraries(test_dumb_scanout_sink_vkms PRIVATE
  drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
gtest_discover_tests(test_dumb_scanout_sink_vkms)

# CursorSource integration test — plain CHECK harness, needs a dumb-capable card
# (skips if none) and the cursor feature (CursorSource depends on drm::cursor).
# Seat against a fake libseat defined in the test itself (interposition);
# libseat is linked for its header and types only.
if(DRM_CXX_HAS_LIBSEAT AND DRM_CXX_HAS_INPUT)
  add_executable(test_seat unit/test_seat.cpp)
  target_link_libraries(test_seat PRIVATE drm-cxx::drm-cxx GTest::gtest GTest::gtest_main
                                          PkgConfig::libseat)
  add_test(NAME test_seat COMMAND test_seat)
endif()

if(DRM_CXX_HAS_XCURSOR)
  add_executable(test_cursor_source integration/test_cursor_source.cpp)
  target_link_libraries(test_cursor_source PRIVATE drm-cxx::drm-cxx)
  add_test(NAME test_cursor_source COMMAND test_cursor_source)

  add_executable(test_cursor_renderer_legacy integration/test_cursor_renderer_legacy.cpp)
  target_link_libraries(test_cursor_renderer_legacy PRIVATE drm-cxx::drm-cxx)
  add_test(NAME test_cursor_renderer_legacy COMMAND test_cursor_renderer_legacy)

  add_executable(test_cursor_overlay_clip_vkms integration/test_cursor_overlay_clip_vkms.cpp)
  target_link_libraries(test_cursor_overlay_clip_vkms PRIVATE
    drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
  gtest_discover_tests(test_cursor_overlay_clip_vkms)

  add_executable(test_cursor_legacy_show_vkms integration/test_cursor_legacy_show_vkms.cpp)
  target_link_libraries(test_cursor_legacy_show_vkms PRIVATE
    drm-cxx::drm-cxx GTest::gtest GTest::gtest_main ${CMAKE_DL_LIBS})
  gtest_discover_tests(test_cursor_legacy_show_vkms)

  add_executable(test_layer_scene_commit_hook_vkms integration/test_layer_scene_commit_hook_vkms.cpp)
  target_link_libraries(test_layer_scene_commit_hook_vkms PRIVATE
    drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
  gtest_discover_tests(test_layer_scene_commit_hook_vkms)

  add_executable(test_layer_scene_lost_master_vkms integration/test_layer_scene_lost_master_vkms.cpp)
  target_link_libraries(test_layer_scene_lost_master_vkms PRIVATE
    drm-cxx::drm-cxx GTest::gtest GTest::gtest_main)
  gtest_discover_tests(test_layer_scene_lost_master_vkms)
endif()

# VKMS integration test — self-skips when vkms is absent. Kept out of
# the loop above because its source lives under tests/integration/
# rather than tests/unit/.
if(DRM_CXX_HAS_BLEND2D)
  add_executable(test_capture_vkms integration/test_capture_vkms.cpp)
  target_link_libraries(test_capture_vkms PRIVATE
    drm-cxx::drm-cxx
    GTest::gtest
    GTest::gtest_main)
  gtest_discover_tests(test_capture_vkms)

  # LayerScene composition fallback against VKMS — pulls capture
  # snapshot for pixel readback, so it's gated on Blend2D for the same
  # reason test_capture_vkms is.
  add_executable(test_layer_scene_composition_vkms
    integration/test_layer_scene_composition_vkms.cpp)
  target_link_libraries(test_layer_scene_composition_vkms PRIVATE
    drm-cxx::drm-cxx
    GTest::gtest
    GTest::gtest_main)
  gtest_discover_tests(test_layer_scene_composition_vkms)

  # The composition canvas against a simulated simultaneous-plane limit
  # (interposed drmModeAtomicCommit).
  add_executable(test_layer_scene_plane_limit_vkms
    integration/test_layer_scene_plane_limit_vkms.cpp)
  target_link_libraries(test_layer_scene_plane_limit_vkms PRIVATE
    drm-cxx::drm-cxx
    GTest::gtest
    GTest::gtest_main
    ${CMAKE_DL_LIBS})
  gtest_discover_tests(test_layer_scene_plane_limit_vkms)
endif()

# LayerScene property-minimization tests against VKMS. No
# Blend2D dependency — diagnostics readback is via CommitReport, not
# capture::snapshot — so this stays out of the DRM_CXX_HAS_BLEND2D
# block above.
add_executable(test_layer_scene_minimization_vkms
  integration/test_layer_scene_minimization_vkms.cpp)
target_link_libraries(test_layer_scene_minimization_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_layer_scene_minimization_vkms)

add_executable(test_layer_scene_census_vkms
  integration/test_layer_scene_census_vkms.cpp)
target_link_libraries(test_layer_scene_census_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_layer_scene_census_vkms)

add_executable(test_layer_scene_content_type_vkms
  integration/test_layer_scene_content_type_vkms.cpp)
target_link_libraries(test_layer_scene_content_type_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_layer_scene_content_type_vkms)

add_executable(test_layer_scene_app_priority_vkms
  integration/test_layer_scene_app_priority_vkms.cpp)
target_link_libraries(test_layer_scene_app_priority_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_layer_scene_app_priority_vkms)

add_executable(test_layer_scene_pin_vkms
  integration/test_layer_scene_pin_vkms.cpp)
target_link_libraries(test_layer_scene_pin_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_layer_scene_pin_vkms)

add_executable(test_layer_scene_src_fixed_vkms
  integration/test_layer_scene_src_fixed_vkms.cpp)
target_link_libraries(test_layer_scene_src_fixed_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_layer_scene_src_fixed_vkms)

# Hardware-gated EGL Streams integration. All TESTs self-skip via
# GTEST_SKIP when probe_stream_capability returns Unsupported, so
# CI hosts on Mesa-only stacks see the binary run-and-skip cleanly.
add_executable(test_egl_streams_hw
  integration/test_egl_streams_hw.cpp)
target_link_libraries(test_egl_streams_hw PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_egl_streams_hw)

# LayerScene rebind tests against VKMS. Same rationale as
# the minimization suite — pure scene API, no capture dependency.
add_executable(test_layer_scene_rebind_vkms
  integration/test_layer_scene_rebind_vkms.cpp)
target_link_libraries(test_layer_scene_rebind_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_layer_scene_rebind_vkms)

# LayerScene deferred-release contract tests against VKMS. Pins the
# release timing for LayerBufferSource so the tearing bug fixed by
# the prev/prev_prev acquisition ring doesn't regress.
add_executable(test_layer_scene_release_vkms
  integration/test_layer_scene_release_vkms.cpp)
target_link_libraries(test_layer_scene_release_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_layer_scene_release_vkms)

# SceneSet combined-commit + mirrored-layer integration test against
# a vkms instance with >= 2 connected outputs.
add_executable(test_scene_set_vkms
  integration/test_scene_set_vkms.cpp)
target_link_libraries(test_scene_set_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_scene_set_vkms)

# CRTC color-pipeline integration test against VKMS.
# vkms only exposes GAMMA_LUT (not DEGAMMA / CTM), so the test
# exercises the gamma half + the apply path; full DEGAMMA / CTM
# coverage needs amdgpu / i915 hardware.
add_executable(test_crtc_color_pipeline_vkms
  integration/test_crtc_color_pipeline_vkms.cpp)
target_link_libraries(test_crtc_color_pipeline_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_crtc_color_pipeline_vkms)

# Buffer::create_planar(P010) round-trip against VKMS.
# Same shape as the other vkms tests; verifies multi-plane AddFB2 +
# atomic primary-plane scanout end to end. No capture dependency.
add_executable(test_dumb_buffer_p010_vkms
  integration/test_dumb_buffer_p010_vkms.cpp)
target_link_libraries(test_dumb_buffer_p010_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_dumb_buffer_p010_vkms)

# Buffer-side coverage against the kernel's virtual GEM driver (VGEM).
# Self-skips when vgem isn't loaded, so this stays green on hosts that
# haven't `modprobe vgem`'d. Validates the *buffer* path (dumb::Buffer
# lifecycle, BufferMapping coherence, DMA-BUF prime export / cross-fd
# import) without modesetting in the way — VKMS covers the display path.
add_executable(test_vgem_buffer
  integration/test_vgem_buffer.cpp)
target_link_libraries(test_vgem_buffer PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_vgem_buffer)

# drm::scene unit tests — scene lives in the library now (src/scene/),
# so the test binary just links drm-cxx::drm-cxx like every other unit test.
add_executable(test_scene unit/test_scene.cpp)
target_link_libraries(test_scene PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_scene)

add_executable(test_scene_set unit/test_scene_set.cpp)
target_link_libraries(test_scene_set PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_scene_set)

add_executable(test_stream_capability unit/test_stream_capability.cpp)
target_link_libraries(test_stream_capability PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_stream_capability)

add_executable(test_egl_stream_builder unit/test_egl_stream_builder.cpp)
target_link_libraries(test_egl_stream_builder PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_egl_stream_builder)

add_executable(test_egl_stream_source unit/test_egl_stream_source.cpp)
target_link_libraries(test_egl_stream_source PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_egl_stream_source)

add_executable(test_composite_canvas unit/test_composite_canvas.cpp)
target_link_libraries(test_composite_canvas PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_composite_canvas)

add_executable(test_canvas_format unit/test_canvas_format.cpp)
target_link_libraries(test_canvas_format PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
target_include_directories(test_canvas_format PRIVATE ${CMAKE_SOURCE_DIR}/src)
gtest_discover_tests(test_canvas_format)

add_executable(test_gl_compositor_math unit/test_gl_compositor_math.cpp)
target_link_libraries(test_gl_compositor_math PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_gl_compositor_math)

add_executable(test_gl_compositor_readback integration/test_gl_compositor_readback.cpp)
target_link_libraries(test_gl_compositor_readback PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
target_include_directories(test_gl_compositor_readback PRIVATE ${CMAKE_SOURCE_DIR}/src)
gtest_discover_tests(test_gl_compositor_readback)

add_executable(test_external_dma_buf_source unit/test_external_dma_buf_source.cpp)
target_link_libraries(test_external_dma_buf_source PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_external_dma_buf_source)

add_executable(test_external_dma_buf_pool unit/test_external_dma_buf_pool.cpp)
target_link_libraries(test_external_dma_buf_pool PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_external_dma_buf_pool)

add_executable(test_external_dma_buf_ring unit/test_external_dma_buf_ring.cpp)
target_link_libraries(test_external_dma_buf_ring PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_external_dma_buf_ring)

add_executable(test_commit_report unit/test_commit_report.cpp)
target_link_libraries(test_commit_report PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_commit_report)

# GstAppsinkSource validation test — exercises the same argument
# validation in both build modes. Real build also needs gstreamer +
# gstreamer-app at link time so the fixture can construct an appsink
# element; stub build runs without any GStreamer libs.
add_executable(test_gst_appsink_source unit/test_gst_appsink_source.cpp)
target_link_libraries(test_gst_appsink_source PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
if(DRM_CXX_HAS_GSTREAMER)
  target_link_libraries(test_gst_appsink_source PRIVATE
    PkgConfig::gstreamer
    PkgConfig::gstreamer_app)
  target_compile_definitions(test_gst_appsink_source PRIVATE DRM_CXX_HAS_GSTREAMER=1)
else()
  target_compile_definitions(test_gst_appsink_source PRIVATE DRM_CXX_HAS_GSTREAMER=0)
endif()
gtest_discover_tests(test_gst_appsink_source)

# GstAppsinkSource integration test against vkms — only built when
# the GStreamer gate is on. Self-skips at runtime when vkms isn't
# loaded so this stays green on hosts that haven't `modprobe vkms`'d.
if(DRM_CXX_HAS_GSTREAMER)
  add_executable(test_gst_appsink_source_vkms
    integration/test_gst_appsink_source_vkms.cpp)
  target_link_libraries(test_gst_appsink_source_vkms PRIVATE
    drm-cxx::drm-cxx
    PkgConfig::gstreamer
    PkgConfig::gstreamer_app
    GTest::gtest
    GTest::gtest_main)
  gtest_discover_tests(test_gst_appsink_source_vkms)
endif()

add_executable(test_v4l2_decoder_source unit/test_v4l2_decoder_source.cpp)
target_link_libraries(test_v4l2_decoder_source PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_v4l2_decoder_source)

add_executable(test_v4l2_camera_source unit/test_v4l2_camera_source.cpp)
target_link_libraries(test_v4l2_camera_source PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_v4l2_camera_source)

add_executable(test_gbm_surface_source unit/test_gbm_surface_source.cpp)
target_link_libraries(test_gbm_surface_source PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_gbm_surface_source)

# GbmSurfaceSource integration test against vkms. Self-skips when
# vkms isn't loaded.
add_executable(test_gbm_surface_source_vkms
  integration/test_gbm_surface_source_vkms.cpp)
target_link_libraries(test_gbm_surface_source_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_gbm_surface_source_vkms)

add_executable(test_plane_registry_vkms
  integration/test_plane_registry_vkms.cpp)
target_link_libraries(test_plane_registry_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_plane_registry_vkms)

add_executable(test_scanout_backend_vkms
  integration/test_scanout_backend_vkms.cpp)
target_link_libraries(test_scanout_backend_vkms PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_scanout_backend_vkms)

# Explicit-sync IN_FENCE_FD validation against a real GPU + atomic KMS driver.
# Renders a GL frame whose EGL native fence becomes the plane's IN_FENCE_FD;
# self-skips where there is no GPU EGL / native-fence support (llvmpipe) or no
# KMS card. Gated on egl + glesv2 like the gl_present example (the library never
# links them itself); the source also guards on DRM_CXX_HAS_EGL.
pkg_check_modules(test_fence_egl IMPORTED_TARGET egl)
pkg_check_modules(test_fence_gles IMPORTED_TARGET glesv2)
if(TARGET PkgConfig::test_fence_egl AND TARGET PkgConfig::test_fence_gles)
  add_executable(test_explicit_sync_fence_gl
    integration/test_explicit_sync_fence_gl.cpp)
  target_link_libraries(test_explicit_sync_fence_gl PRIVATE
    drm-cxx::drm-cxx
    PkgConfig::test_fence_egl
    PkgConfig::test_fence_gles
    GTest::gtest
    GTest::gtest_main)
  gtest_discover_tests(test_explicit_sync_fence_gl)
endif()

# V4l2CameraSource integration test. Self-skips when no V4L2 capture
# device or vkms isn't loaded.
add_executable(test_v4l2_camera_source_vivid
  integration/test_v4l2_camera_source_vivid.cpp)
target_link_libraries(test_v4l2_camera_source_vivid PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_v4l2_camera_source_vivid)

# V4l2DecoderSource integration test against vicodec + vkms. Self-skips
# at runtime when either kernel module isn't loaded.
add_executable(test_v4l2_decoder_source_vicodec
  integration/test_v4l2_decoder_source_vicodec.cpp)
target_link_libraries(test_v4l2_decoder_source_vicodec PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_v4l2_decoder_source_vicodec)

add_executable(test_page_flip unit/test_page_flip.cpp)
target_link_libraries(test_page_flip PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
gtest_discover_tests(test_page_flip)

# Connector-rank helper test. The header lives under examples/common,
# so the test target adds examples/ to its include path to resolve
# "common/select_connector.hpp".
add_executable(test_select_connector unit/test_select_connector.cpp)
target_link_libraries(test_select_connector PRIVATE
  drm-cxx::drm-cxx
  GTest::gtest
  GTest::gtest_main)
target_include_directories(test_select_connector PRIVATE
  ${PROJECT_SOURCE_DIR}/examples)
gtest_discover_tests(test_select_connector)

# signage_player playlist parser. signage_playlist still lives under
# examples/, so the playlist test only builds when examples do.
if(DRM_CXX_BUILD_EXAMPLES)
  add_executable(test_playlist unit/test_playlist.cpp)
  target_link_libraries(test_playlist PRIVATE
    signage_playlist
    GTest::gtest
    GTest::gtest_main)
  gtest_discover_tests(test_playlist)

  # test_patterns painters — same arrangement as the playlist test above.
  add_executable(test_test_patterns unit/test_test_patterns.cpp)
  target_link_libraries(test_test_patterns PRIVATE
    test_patterns_painters
    GTest::gtest
    GTest::gtest_main)
  gtest_discover_tests(test_test_patterns)
endif()
