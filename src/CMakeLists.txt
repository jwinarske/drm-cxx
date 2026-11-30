# SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
# SPDX-License-Identifier: MIT

set(DRM_CXX_SOURCES
  core/device.cpp
  core/resources.cpp
  core/property_store.cpp
  core/format.cpp
  modeset/atomic.cpp
  modeset/mode.cpp
  modeset/modeset.cpp
  modeset/page_flip.cpp
  planes/plane_registry.cpp
  planes/layer.cpp
  planes/output.cpp
  planes/allocator.cpp
  planes/matching.cpp
  display/color_pipeline_curves.cpp
  display/connector_capabilities.cpp
  display/crtc_capabilities.cpp
  display/crtc_color_pipeline.cpp
  display/edid.cpp
  display/hdr_metadata.cpp
  display/tone_mapper.cpp
  display/hdr_metadata_cache.cpp
  display/scanout_target.cpp
  display/driver_profile.cpp
  display/mode_list.cpp
  time/clock.cpp
  gbm/device.cpp
  gbm/surface.cpp
  gbm/buffer.cpp
  dumb/buffer.cpp
  scene/composite_canvas.cpp
  scene/dumb_buffer_source.cpp
  core/egl_loader.cpp
  core/gles_loader.cpp
  scene/gl_compositor.cpp
  scene/egl_stream_builder.cpp
  scene/egl_stream_source.cpp
  scene/detail/dmabuf_slot.cpp
  scene/detail/external_ring_core.cpp
  scene/detail/source_mirror.cpp
  scene/external_dma_buf_source.cpp
  scene/external_dma_buf_ring.cpp
  scene/external_dma_buf_pool.cpp
  scene/dma_buf_source_cache.cpp
  scene/gbm_buffer_source.cpp
  scene/gbm_surface_source.cpp
  scene/gst_appsink_source.cpp
  scene/layer_scene.cpp
  scene/output_signaling.cpp
  scene/scene_set.cpp
  scene/stream_capability.cpp
  scene/v4l2_camera_source.cpp
  scene/v4l2_decoder_source.cpp
  scene/v4l2_plane_layout.cpp
  sync/fence.cpp
  fmt/format_mod.cpp
  present/negotiate.cpp
  present/buffer_ring.cpp
  present/dumb_ring_source.cpp
  present/dumb_scanout_sink.cpp
  present/scanout_format.cpp
  present/gbm_producer.cpp
  present/scanout_backend.cpp
  present/gl_blit.cpp
  present/gl_scanout_producer.cpp
  present/vk_scanout_producer.cpp)

# drm::input, HotplugMonitor and drm::session (whose public header takes an
# input::InputDeviceOpener). Absent where DRM_CXX_INPUT is off (Android).
if(DRM_CXX_HAS_INPUT)
  list(APPEND DRM_CXX_SOURCES
    input/seat.cpp
    input/keyboard.cpp
    input/key_repeater.cpp
    input/pointer.cpp
    input/event_dispatcher.cpp
    display/hotplug_monitor.cpp
    session/seat.cpp)
endif()

if(DRM_CXX_VULKAN)
  list(APPEND DRM_CXX_SOURCES
    vulkan/display.cpp
    vulkan/drm_surface.cpp)
endif()

if(DRM_CXX_HAS_XCURSOR)
  list(APPEND DRM_CXX_SOURCES
    cursor/theme.cpp
    cursor/cursor.cpp
    cursor/renderer.cpp
    # Scene source presenting a cursor as an ordinary layer; depends on
    # drm::cursor, so gated with it.
    scene/cursor_source.cpp
    # Vendored X11-free .xcursor loader (replaces system libxcursor).
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/xcursor-mini/xcursor_file.c)
endif()

if(DRM_CXX_HAS_BLEND2D)
  list(APPEND DRM_CXX_SOURCES
    capture/snapshot.cpp
    capture/png.cpp
    csd/theme.cpp
    csd/surface.cpp
    csd/shadow_cache.cpp
    csd/renderer.cpp
    csd/animator.cpp
    csd/overlay_reservation.cpp
    csd/damage.cpp
    csd/presenter_plane.cpp
    csd/presenter_composite.cpp
    csd/presenter_fb.cpp
    csd/probe_presenter.cpp)
  if(DRM_CXX_HAS_LIBJPEG)
    list(APPEND DRM_CXX_SOURCES capture/jpg.cpp)
  endif()
endif()

include(GNUInstallDirs)

add_library(drm-cxx ${DRM_CXX_SOURCES})
add_library(drm-cxx::drm-cxx ALIAS drm-cxx)

set_target_properties(drm-cxx PROPERTIES
  VERSION     ${PROJECT_VERSION}
  SOVERSION   ${PROJECT_VERSION_MAJOR}
  EXPORT_NAME drm-cxx)

# Two public include roots:
#   - src/ so internal cross-subdir includes like "core/foo.hpp" resolve
#     (matches meson's include_directories('.') on the source subdir).
#   - ${binary}/include so public headers use <drm-cxx/...>, served by a
#     build-tree symlink drm-cxx -> src that the root CMakeLists creates.
#     The installed layout still uses the real ${includedir}/drm-cxx dir.
target_include_directories(drm-cxx
  PUBLIC
    $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/vendor>
  PRIVATE
    $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)

target_compile_features(drm-cxx PUBLIC cxx_std_17)

target_compile_options(drm-cxx PRIVATE
  -Wall -Wextra -Wpedantic
  -Wno-unused-parameter
  -Wno-missing-field-initializers)

target_link_libraries(drm-cxx
  PUBLIC
    PkgConfig::drm
    PkgConfig::gbm
    PkgConfig::libdisplayinfo
  PRIVATE
    ${DL_LIBRARY})
if(RT_LIBRARY)
  target_link_libraries(drm-cxx PRIVATE ${RT_LIBRARY})
endif()
if(DRM_CXX_HAS_INPUT)
  target_link_libraries(drm-cxx PUBLIC PkgConfig::libinput PkgConfig::libudev PkgConfig::xkbcommon)
endif()

if(HAVE_GBM_BO_CREATE_WITH_MODIFIERS2)
  target_compile_definitions(drm-cxx PRIVATE HAVE_GBM_BO_CREATE_WITH_MODIFIERS2=1)
endif()

# libseat is PRIVATE — consumers of drm-cxx don't need to link against
# it themselves. The gate define is PRIVATE too so the session/seat.cpp
# TU picks the real vs. stub branch; the public header compiles
# identically either way.
if(DRM_CXX_HAS_LIBSEAT)
  get_target_property(_libseat_incs PkgConfig::libseat INTERFACE_INCLUDE_DIRECTORIES)
  if(_libseat_incs)
    set_property(TARGET PkgConfig::libseat
                 APPEND PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES ${_libseat_incs})
  endif()
  target_link_libraries(drm-cxx PRIVATE PkgConfig::libseat)
  target_compile_definitions(drm-cxx PRIVATE DRM_CXX_HAS_LIBSEAT=1)
else()
  target_compile_definitions(drm-cxx PRIVATE DRM_CXX_HAS_LIBSEAT=0)
  message(STATUS
    "drm-cxx: libseat not found — drm::session::Seat::open() will return nullopt "
    "at runtime (set DRM_CXX_SESSION=ON to hard-fail)")
endif()

# GStreamer: same dual-branch pattern as libseat. Headers promoted to
# -isystem so glib-2.0 / gstreamer warnings stay out of -Werror.
if(DRM_CXX_HAS_GSTREAMER)
  foreach(_gst_tgt PkgConfig::gstreamer PkgConfig::gstreamer_app
                   PkgConfig::gstreamer_alloc PkgConfig::gstreamer_video)
    get_target_property(_gst_incs ${_gst_tgt} INTERFACE_INCLUDE_DIRECTORIES)
    if(_gst_incs)
      set_property(TARGET ${_gst_tgt}
                   APPEND PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES ${_gst_incs})
    endif()
  endforeach()
  target_link_libraries(drm-cxx PRIVATE
    PkgConfig::gstreamer
    PkgConfig::gstreamer_app
    PkgConfig::gstreamer_alloc
    PkgConfig::gstreamer_video)
  target_compile_definitions(drm-cxx PRIVATE DRM_CXX_HAS_GSTREAMER=1)
else()
  target_compile_definitions(drm-cxx PRIVATE DRM_CXX_HAS_GSTREAMER=0)
endif()

# EGL Streams — headers-only. libEGL must NOT be linked: the .cpp
# dlopen's "libEGL.so.1" at runtime so drm-cxx stays loadable on Mesa
# systems that have egl.h installed but no libEGL.so.1 (or no NVIDIA
# stack at all). PkgConfig::egl carries -lEGL on most distros, so we
# only adopt its include dirs rather than linking it.
# DRM_CXX_HAS_EGL (render-offload + GPU composition) and DRM_CXX_HAS_EGL_STREAMS
# are computed independently in the root CMakeLists (streams implies egl). Adopt
# EGL include dirs when either is on; libEGL/libGLESv2 stay dlopen-only.
if(DRM_CXX_HAS_EGL)
  if(TARGET PkgConfig::egl)
    get_target_property(_egl_incs PkgConfig::egl INTERFACE_INCLUDE_DIRECTORIES)
    if(_egl_incs)
      target_include_directories(drm-cxx SYSTEM PRIVATE ${_egl_incs})
    endif()
  endif()
endif()
target_compile_definitions(drm-cxx PUBLIC
  DRM_CXX_HAS_EGL_STREAMS=${DRM_CXX_HAS_EGL_STREAMS}
  DRM_CXX_HAS_EGL=${DRM_CXX_HAS_EGL})

# Vulkan headers for VkScanoutProducer. vulkan.hpp's dynamic dispatcher dlopen's
# libvulkan at runtime, so we adopt its include dirs only and never add it to
# drm-cxx's link line (mirrors EGL). Probed independently of DRM_CXX_VULKAN.
# Vulkan headers from the vendored submodule (third_party/Vulkan-Headers) so
# vulkan.hpp is identical everywhere; libvulkan is dlopen'd at runtime, so
# DRM_CXX_HAS_VULKAN is always on. BEFORE so the vendored vulkan.hpp wins over
# any system copy the linked PkgConfig::vulkan (display path) would add.
target_include_directories(drm-cxx SYSTEM BEFORE PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/Vulkan-Headers/include)
target_compile_definitions(drm-cxx PUBLIC DRM_CXX_HAS_VULKAN=1)

# Vendored X11-free .xcursor loader (third_party/xcursor-mini): its
# xcursor_file.c is compiled straight into drm-cxx, so there is no library
# to link — just put its header on the private include path. -isystem keeps
# any warnings out of our -Werror build, matching the old libxcursor pattern.
if(DRM_CXX_HAS_XCURSOR)
  target_include_directories(drm-cxx SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/xcursor-mini)
  if(DRM_CXX_HAS_XCURSOR_DELAY)
    target_compile_definitions(drm-cxx PRIVATE HAS_XCURSOR_DELAY)
  endif()
endif()

# Blend2D: PRIVATE link + -isystem so its public headers (blend2d.h,
# blend2d/*.h) don't trip clang-tidy or -Werror. Matches libseat /
# libxcursor / fmt treatment.
if(DRM_CXX_HAS_BLEND2D)
  get_target_property(_blend2d_incs blend2d::blend2d INTERFACE_INCLUDE_DIRECTORIES)
  if(_blend2d_incs)
    set_property(TARGET blend2d::blend2d
                 APPEND PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES ${_blend2d_incs})
  endif()
  target_link_libraries(drm-cxx PRIVATE blend2d::blend2d)
  target_compile_definitions(drm-cxx PRIVATE DRM_CXX_HAS_BLEND2D=1)
  # toml++ is header-only, PRIVATE link, included as -isystem so its
  # generated diagnostics never reach our -Werror build.
  target_link_libraries(drm-cxx PRIVATE tomlplusplus::tomlplusplus)
else()
  target_compile_definitions(drm-cxx PRIVATE DRM_CXX_HAS_BLEND2D=0)
endif()

# libjpeg (libjpeg-turbo) — PRIVATE link for the capture JPEG encoder. Its
# headers live in a system include dir, so no -isystem promotion is needed.
if(DRM_CXX_HAS_LIBJPEG)
  target_link_libraries(drm-cxx PRIVATE PkgConfig::libjpeg)
  target_compile_definitions(drm-cxx PRIVATE DRM_CXX_HAS_LIBJPEG=1)
else()
  target_compile_definitions(drm-cxx PRIVATE DRM_CXX_HAS_LIBJPEG=0)
endif()

if(DRM_CXX_VULKAN)
  target_link_libraries(drm-cxx PUBLIC PkgConfig::vulkan)
endif()

if(NOT DRM_CXX_HAS_STD_PRINT)
  if(DRM_CXX_FMT_VENDORED)
    # Header-only vendored fmt: link the INTERFACE target build-interface only
    # (it isn't part of the export set), and export FMT_HEADER_ONLY plus the
    # vendored fmt headers (installed under drm-cxx/vendor below) so installed
    # C++17 consumers that include <drm-cxx/log.hpp> still compile.
    target_link_libraries(drm-cxx PUBLIC $<BUILD_INTERFACE:fmt::fmt>)
    target_compile_definitions(drm-cxx PUBLIC FMT_HEADER_ONLY)
  else()
    # A parent-provided fmt::fmt target.
    target_link_libraries(drm-cxx PUBLIC fmt::fmt)
  endif()
endif()

# C++17 polyfills — linked PUBLIC so the tl/tcb include paths propagate
# into this target's build-tree usage requirements through the detail/
# adapter headers. Install-interface fallout is handled below by vendoring
# the headers under ${includedir}/drm-cxx/vendor so downstream consumers
# of the installed package don't need the polyfill targets.
if(NOT DRM_CXX_HAS_STD_EXPECTED)
  target_link_libraries(drm-cxx PUBLIC $<BUILD_INTERFACE:tl::expected>)
endif()
if(NOT DRM_CXX_HAS_STD_SPAN)
  target_link_libraries(drm-cxx PUBLIC $<BUILD_INTERFACE:tcb::span>)
endif()

if(NOT DRM_CXX_INSTALL)
  return()
endif()

include(CMakePackageConfigHelpers)

install(FILES
    buffer_mapping.hpp
    drm-cxx.hpp
    log.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx)

install(FILES
    detail/expected.hpp
    detail/format.hpp
    detail/span.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/detail)

install(FILES
    core/device.hpp
    core/resources.hpp
    core/property_store.hpp
    core/format.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/core)

install(FILES
    modeset/atomic.hpp
    modeset/mode.hpp
    modeset/modeset.hpp
    modeset/page_flip.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/modeset)

install(FILES
    planes/plane_registry.hpp
    planes/layer.hpp
    planes/output.hpp
    planes/allocator.hpp
    planes/matching.hpp
    planes/composition_layer.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/planes)

if(DRM_CXX_HAS_INPUT)
  install(FILES
      input/seat.hpp
      input/keyboard.hpp
      input/key_repeater.hpp
      input/pointer.hpp
      input/event_dispatcher.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/input)
  install(FILES
      display/hotplug_monitor.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/display)
  install(FILES
      session/seat.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/session)
endif()

install(FILES
    display/color_pipeline_curves.hpp
    display/connector_capabilities.hpp
    display/connector_info.hpp
    display/crtc_capabilities.hpp
    display/crtc_color_pipeline.hpp
    display/edid.hpp
    display/hdr_metadata.hpp
    display/hdr_metadata_cache.hpp
    display/scanout_target.hpp
    display/driver_profile.hpp
    display/mode_list.hpp
    display/tone_mapper.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/display)


install(FILES
    time/clock.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/time)

if(DRM_CXX_HAS_XCURSOR)
  install(FILES
      cursor/theme.hpp
      cursor/cursor.hpp
      cursor/renderer.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/cursor)
endif()

if(DRM_CXX_HAS_BLEND2D)
  install(FILES
      capture/snapshot.hpp
      capture/png.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/capture)
  if(DRM_CXX_HAS_LIBJPEG)
    install(FILES
        capture/jpg.hpp
      DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/capture)
  endif()
  install(FILES
      csd/theme.hpp
      csd/surface.hpp
      csd/window_state.hpp
      csd/shadow_cache.hpp
      csd/renderer.hpp
      csd/animator.hpp
      csd/overlay_reservation.hpp
      csd/damage.hpp
      csd/presenter.hpp
      csd/presenter_plane.hpp
      csd/presenter_composite.hpp
      csd/presenter_fb.hpp
      csd/probe_presenter.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/csd)
endif()

install(FILES
    gbm/device.hpp
    gbm/surface.hpp
    gbm/buffer.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/gbm)

install(FILES sync/fence.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/sync)

install(FILES dumb/buffer.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/dumb)

install(FILES fmt/format_mod.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/fmt)

install(FILES present/negotiate.hpp present/scanout_producer.hpp present/buffer_ring.hpp
        present/dumb_ring_source.hpp present/dumb_scanout_sink.hpp present/scanout_format.hpp present/frame_economy.hpp
        present/gbm_producer.hpp present/scanout_backend.hpp present/gl_scanout_producer.hpp
        present/vk_scanout_producer.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/present)

install(FILES
    scene/buffer_source.hpp
    scene/commit_report.hpp
    scene/compatibility_report.hpp
    scene/composite_canvas.hpp
    scene/composition_target.hpp
    scene/display_params.hpp
    scene/dumb_buffer_source.hpp
    scene/external_dma_buf_source.hpp
    scene/external_dma_buf_ring.hpp
    scene/external_dma_buf_pool.hpp
    scene/dma_buf_source_cache.hpp
    scene/gbm_buffer_source.hpp
    scene/gbm_surface_source.hpp
    scene/layer.hpp
    scene/layer_desc.hpp
    scene/layer_handle.hpp
    scene/layer_scene.hpp
    scene/output_signaling.hpp
    scene/scene_set.hpp
    scene/stream_capability.hpp
    scene/v4l2_camera_source.hpp
    scene/v4l2_decoder_source.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/scene)

# Internal detail headers, but transitively public: the installed
# external_dma_buf_ring.hpp / external_dma_buf_pool.hpp include them.
install(FILES
    scene/detail/dmabuf_slot.hpp
    scene/detail/external_ring_core.hpp
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/scene/detail)

# GstAppsinkSource header only installs when the gate is on — matches
# the capture / csd pattern.
if(DRM_CXX_HAS_GSTREAMER)
  install(FILES scene/gst_appsink_source.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/scene)
endif()

# EglStreamBuilder + EglStreamSource headers only install when the
# streams gate is on — both pull in EGL/egl.h and would fail to
# compile on hosts without EGL development headers. The source
# header is part of the public surface so callers can query
# `producer_surface()` after the scene's first commit triggers the
# deferred producer-side attachment.
if(DRM_CXX_HAS_EGL_STREAMS)
  install(FILES
      scene/egl_stream_builder.hpp
      scene/egl_stream_source.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/scene)
endif()

if(DRM_CXX_VULKAN)
  install(FILES
      vulkan/display.hpp
      vulkan/drm_surface.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/vulkan)
endif()

# Vendor polyfill headers into the install tree so downstream consumers
# don't need tl-expected / tcb-span installed separately. The detail/
# adapter's `#include <tl/expected.hpp>` / `#include <tcb/span.hpp>`
# resolves through the ${includedir}/drm-cxx/vendor install-interface
# include dir.
if(NOT DRM_CXX_HAS_STD_EXPECTED)
  install(FILES "${PROJECT_SOURCE_DIR}/third_party/tl-expected/include/tl/expected.hpp"
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/vendor/tl)
endif()
if(NOT DRM_CXX_HAS_STD_SPAN)
  install(FILES "${PROJECT_SOURCE_DIR}/third_party/tcb-span/include/tcb/span.hpp"
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/vendor/tcb)
endif()
# When fmt came from the vendored submodule (header-only), ship its headers
# under drm-cxx/vendor too, so installed consumers that pull in <drm-cxx/log.hpp>
# under C++17 resolve <fmt/...> through the same vendor include root.
if(DRM_CXX_FMT_VENDORED)
  install(DIRECTORY "${PROJECT_SOURCE_DIR}/third_party/fmt/include/fmt"
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/drm-cxx/vendor)
endif()

install(TARGETS drm-cxx
  EXPORT  drm-cxx-targets
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

install(EXPORT drm-cxx-targets
  FILE        drm-cxx-targets.cmake
  NAMESPACE   drm-cxx::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/drm-cxx)

configure_package_config_file(
  "${PROJECT_SOURCE_DIR}/cmake/drm-cxx-config.cmake.in"
  "${PROJECT_BINARY_DIR}/drm-cxx-config.cmake"
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/drm-cxx)

write_basic_package_version_file(
  "${PROJECT_BINARY_DIR}/drm-cxx-config-version.cmake"
  VERSION       ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion)

install(FILES
    "${PROJECT_BINARY_DIR}/drm-cxx-config.cmake"
    "${PROJECT_BINARY_DIR}/drm-cxx-config-version.cmake"
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/drm-cxx)

if(DRM_CXX_HAS_INPUT)
  set(PC_INPUT_REQUIRES " libinput libudev xkbcommon")
else()
  set(PC_INPUT_REQUIRES "")
endif()
if(DRM_CXX_VULKAN)
  set(PC_VULKAN_REQUIRES " vulkan")
else()
  set(PC_VULKAN_REQUIRES "")
endif()

if(DRM_CXX_HAS_STD_PRINT)
  set(PC_FMT_REQUIRES "")
elseif(DRM_CXX_FMT_VENDORED)
  # Header-only fmt vendored under drm-cxx/vendor: no external package and no
  # library to link. Consumers need the vendor include root + FMT_HEADER_ONLY
  # so <fmt/...> (pulled in by <drm-cxx/log.hpp>) resolves and compiles.
  set(PC_FMT_REQUIRES "")
  set(PC_FMT_CFLAGS " -I\${includedir}/drm-cxx/vendor -DFMT_HEADER_ONLY")
else()
  # A parent-provided fmt::fmt (non-vendored, non-std::print build). Best-effort
  # Requires so a raw `pkg-config drm-cxx` resolves fmt if it ships a .pc.
  set(PC_FMT_REQUIRES " fmt")
endif()
if(NOT DEFINED PC_FMT_LIBS_PRIVATE)
  set(PC_FMT_LIBS_PRIVATE "")
endif()
if(NOT DEFINED PC_FMT_CFLAGS)
  set(PC_FMT_CFLAGS "")
endif()

configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/drm-cxx.pc.in"
  "${PROJECT_BINARY_DIR}/drm-cxx.pc"
  @ONLY)

install(FILES "${PROJECT_BINARY_DIR}/drm-cxx.pc"
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

# License texts. MIT needs its notice to travel with the binary, and so do the
# licenses of the vendored code that can be compiled into it or installed with
# its headers: fmt, the tl-expected and tcb-span polyfills, toml++,
# Vulkan-Headers and xcursor-mini. All six are listed whether or not this
# configuration uses them, so the set cannot drift from the build options.
install(FILES "${PROJECT_SOURCE_DIR}/LICENSE"
  DESTINATION ${CMAKE_INSTALL_DOCDIR})
foreach(_lic
    "fmt|fmt/LICENSE"
    "tl-expected|tl-expected/COPYING"
    "tcb-span|tcb-span/LICENSE_1_0.txt"
    "tomlplusplus|tomlplusplus/LICENSE"
    "Vulkan-Headers|Vulkan-Headers/LICENSE.md"
    "xcursor-mini|xcursor-mini/LICENSE")
  string(REPLACE "|" ";" _lic "${_lic}")
  list(GET _lic 0 _name)
  list(GET _lic 1 _file)
  install(FILES "${PROJECT_SOURCE_DIR}/third_party/${_file}"
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/third_party
    RENAME "${_name}.txt")
endforeach()
