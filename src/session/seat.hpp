// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT
//
// session/seat.hpp — thin C++ wrapper around libseat, muxing logind,
// seatd, and the builtin/noop backend behind a single interface.
//
// What the seat session buys you:
//   - Seat-level activation signaling (enable_seat / disable_seat) so
//     VT switches stop leaving the TTY on a stale framebuffer.
//   - Revocable device fds (via libseat_open_device) so the kernel can
//     yank access cleanly on session switch-out.
//   - SIGKILL recovery — the seat provider (logind, seatd) sees our
//     socket/DBus connection drop and releases the seat itself.
//
// libseat auto-selects the available backend. On systems without
// systemd (Alpine, void, embedded automotive), seatd or the builtin
// backend can drive the same API. When drm-cxx was built without
// libseat, Seat::open() returns nullopt and consumers fall back to
// opening devices directly via drm::Device::open.

#pragma once

#include "input/seat.hpp"

#include <drm-cxx/detail/expected.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>

// Forward declaration at global scope so the trampoline declarations
// below don't pull libseat's header into every TU that includes this.
struct libseat;

namespace drm::session {

/// Options for `Seat::take_device`. At namespace scope rather than nested
/// inside `Seat` so its default member initializers are visible when
/// used as a default argument (= {}) on the `take_device` declaration —
/// C++ doesn't yet see nested-class in-class initializers at the point
/// of an enclosing member's default arg.
struct TakeDeviceOpts {
  /// If true, the device's fd is NOT closed and re-opened on the next
  /// `enable_seat` — the same fd integer is preserved across the
  /// pause/resume cycle. Correct for the capability-revoke backends
  /// (logind, seatd, builtin/noop) where the kernel revokes the
  /// master capability without invalidating the fd itself. The resume
  /// callback still fires with that fd so the consumer can
  /// re-modeset / re-arm any pipe state that the kernel reset on
  /// session inactive.
  ///
  /// Default false (close + re-open) preserves the original
  /// pessimistic contract: every per-fd kernel object is assumed
  /// dead, the consumer rebuilds from scratch on the new fd.
  bool preserve_fd_across_resume = false;
};

/// RAII wrapper around a libseat connection. Call `open()` once at
/// startup and hold for the process lifetime. The destructor closes
/// every tracked device and the seat itself.
class Seat {
 public:
  /// Fd + libseat device id returned by `take_device`. The fd is
  /// revocable; on resume it's replaced with a fresh fd and the
  /// resume callback fires. `device_id` is libseat's handle for the
  /// device — needed only if you want to release early via
  /// `release_device`.
  struct DeviceHandle {
    int fd;
    int device_id;
  };

  /// Fires when the seat has been disabled (e.g. user VT-switched
  /// away). The caller must stop using every device fd immediately —
  /// subsequent ioctls will fail. Seat acknowledges the pause to
  /// libseat automatically after the callback returns.
  using PauseCallback = std::function<void()>;

  /// Fires after the seat has become active again, once for every
  /// device the caller had taken (not for input_opener()'s: libinput
  /// reopens those when it is resumed). Seat has already reopened the
  /// device and holds a fresh fd; the argument is that new fd (the
  /// old one is dead; closing it is the caller's). Every piece of
  /// per-fd kernel state (framebuffers, property blobs, client caps,
  /// GEM handles) is dead and must be rebuilt on the new fd.
  using ResumeCallback = std::function<void(std::string_view path, int new_fd)>;

  /// Fires on resume for a device Seat could not reopen, instead of the
  /// resume callback. The old fd is dead, and the caller's to close; the device is gone for
  /// this session (take_device can try again later). Unset, the failure is
  /// only logged.
  using ResumeFailedCallback = std::function<void(std::string_view path, std::error_code ec)>;

  /// Returns nullopt if no seat backend is available (no logind, no
  /// seatd, no permissions for builtin) or if drm-cxx was built
  /// without libseat support. Callers fall back to opening devices
  /// directly.
  ///
  /// Also nullopt when the backend connects but never enables the seat
  /// within `k_default_enable_timeout` (e.g. seatd over SSH, with no VT to
  /// take): without a bound that wait never returned.
  [[nodiscard]] static std::optional<Seat> open();

  /// As open(), waiting up to `enable_timeout` for the seat to be enabled;
  /// a negative timeout waits indefinitely.
  [[nodiscard]] static std::optional<Seat> open(std::chrono::milliseconds enable_timeout);

  static constexpr std::chrono::milliseconds k_default_enable_timeout{3000};

  Seat(Seat&&) noexcept;
  Seat& operator=(Seat&&) noexcept;
  Seat(const Seat&) = delete;
  Seat& operator=(const Seat&) = delete;
  ~Seat();

  /// Open a device by path. Only succeeds when the seat is currently
  /// active. Stores the (path, fd, device_id) so resume can reopen
  /// transparently (or preserve, per `opts.preserve_fd_across_resume`).
  /// A path already held returns the existing handle (and keeps its opts):
  /// one path, one fd, one resume.
  /// See `TakeDeviceOpts` (namespace scope) for the resume-handling knob.
  [[nodiscard]] std::optional<DeviceHandle> take_device(std::string_view path,
                                                        TakeDeviceOpts opts = {});

  /// Give a device back to the seat explicitly. Normally unnecessary — the
  /// destructor gives back everything. The fd stays open: closing it is the
  /// caller's.
  void release_device(std::string_view path);

  void set_pause_callback(PauseCallback fn);
  void set_resume_callback(ResumeCallback fn);
  void set_resume_failed_callback(ResumeFailedCallback fn);

  /// Pollable fd for the libseat connection. Becomes readable when
  /// there's a pending seat event to dispatch. Returns -1 if the
  /// session isn't backed by a real seat.
  [[nodiscard]] int poll_fd() const;

  /// Drain pending libseat events. Callbacks fire synchronously from
  /// inside this call.
  void dispatch();

  /// Request a session switch (for VT-bound seats this is the VT
  /// number; F1=1, F2=2, etc.). The transition is asynchronous: the
  /// backend will fire the pause callback once the request is honored,
  /// then the resume callback when the seat comes back. Useful for
  /// re-implementing Ctrl+Alt+F<n> in apps that own the TTY in
  /// KD_GRAPHICS mode, where the kernel no longer drives VT switching
  /// itself. Returns std::errc::not_supported on a build without
  /// libseat, or std::errc::bad_file_descriptor if the seat is closed.
  [[nodiscard]] drm::expected<void, std::error_code> switch_session(int session);

  /// Returns a `drm::input::InputDeviceOpener` whose open/close
  /// callbacks route through this Seat. Pass it to
  /// `drm::input::Seat::open(opts, opener)` so libinput's privileged
  /// device opens (and matching closes) go through libseat too —
  /// giving input fds the same revocable / resume-aware lifetime as
  /// the DRM fd. The returned opener keeps a pointer to this Seat's
  /// internal state (heap-stable across moves); it remains valid
  /// until this Seat is destroyed.
  [[nodiscard]] drm::input::InputDeviceOpener input_opener();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  explicit Seat(std::unique_ptr<Impl> impl);

  // libseat listener trampolines. Must be static with C linkage-safe
  // signatures, so they can be stored in a `struct libseat_seat_listener`;
  // declared here so they can reach the private `Impl` type.
  static void on_enable_trampoline(::libseat* seat, void* userdata);
  static void on_disable_trampoline(::libseat* seat, void* userdata);
};

}  // namespace drm::session