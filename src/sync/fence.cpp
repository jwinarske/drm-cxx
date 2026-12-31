// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT

#include "fence.hpp"

#include <drm-cxx/detail/expected.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <limits>
#include <linux/sync_file.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/poll.h>
#include <system_error>
#include <unistd.h>

namespace drm::sync {

SyncFence::SyncFence(int fd) noexcept : fd_(fd) {}

SyncFence::~SyncFence() {
  if (fd_ >= 0) {
    ::close(fd_);
  }
}

SyncFence::SyncFence(SyncFence&& other) noexcept : fd_(other.fd_) {
  other.fd_ = -1;
}

SyncFence& SyncFence::operator=(SyncFence&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = other.fd_;
    other.fd_ = -1;
  }
  return *this;
}

drm::expected<SyncFence, std::error_code> SyncFence::import_fd(int fence_fd) {
  if (fence_fd < 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::bad_file_descriptor));
  }
  int const duped = ::dup(fence_fd);
  if (duped < 0) {
    return drm::unexpected<std::error_code>(std::error_code(errno, std::system_category()));
  }
  return SyncFence(duped);
}

drm::expected<void, std::error_code> SyncFence::wait(std::chrono::milliseconds timeout) const {
  if (fd_ < 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::bad_file_descriptor));
  }

  using Clock = std::chrono::steady_clock;
  constexpr std::chrono::milliseconds k_max_wait{std::numeric_limits<int>::max()};
  // A negative timeout waits without a limit, as poll() has it.
  bool const forever = timeout.count() < 0;
  auto remaining = std::clamp(timeout, std::chrono::milliseconds(0), k_max_wait);
  auto const deadline = Clock::now() + remaining;

  struct pollfd pfd{};
  pfd.fd = fd_;
  pfd.events = POLLIN;

  int ret = 0;
  while ((ret = ::poll(&pfd, 1, forever ? -1 : static_cast<int>(remaining.count()))) < 0) {
    if (errno != EINTR) {
      return drm::unexpected<std::error_code>(std::error_code(errno, std::system_category()));
    }
    // A signal handler ran. Go on for what is left of the time, and look at the
    // fence once more when nothing is.
    if (!forever) {
      // Rounded up, so that the wait does not end early.
      auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - Clock::now() + std::chrono::microseconds(999));
      remaining = std::max(std::chrono::milliseconds(0), left);
    }
  }
  if (ret == 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::timed_out));
  }
  if ((pfd.revents & POLLNVAL) != 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::bad_file_descriptor));
  }
  // A sync_file reports a signaled fence as POLLIN and nothing else. POLLERR or
  // POLLHUP alone comes from an fd that is not one, and says nothing about the
  // work being done.
  if ((pfd.revents & POLLIN) == 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::io_error));
  }
  return {};
}

drm::expected<void, std::error_code> SyncFence::merge(SyncFence other) {
  if (fd_ < 0 || other.fd_ < 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::bad_file_descriptor));
  }

  struct sync_merge_data data{};
  data.fd2 = other.fd_;

  if (::ioctl(fd_, SYNC_IOC_MERGE, &data) < 0) {
    return drm::unexpected<std::error_code>(std::error_code(errno, std::system_category()));
  }

  if (data.fence < 0) {
    return drm::unexpected<std::error_code>(std::make_error_code(std::errc::bad_file_descriptor));
  }

  // Replace our fd with the merged one
  ::close(fd_);
  fd_ = data.fence;

  // other's destructor will close its fd
  return {};
}

}  // namespace drm::sync
