// SPDX-FileCopyrightText: (c) 2025 The drm-cxx Contributors
// SPDX-License-Identifier: MIT

#include "sync/fence.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX sigaction lives here, not <csignal>
#include <sys/eventfd.h>
#include <sys/time.h>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <utility>

TEST(SyncFenceTest, ImportInvalidFdReturnsError) {
  auto result = drm::sync::SyncFence::import_fd(-1);
  ASSERT_FALSE(result.has_value());
}

TEST(SyncFenceTest, ImportValidFdSucceeds) {
  // Use an eventfd as a stand-in for a real sync fence fd
  int const efd = eventfd(0, EFD_CLOEXEC);
  ASSERT_GE(efd, 0);

  auto result = drm::sync::SyncFence::import_fd(efd);
  ASSERT_TRUE(result.has_value());

  // The import should have dup'd the fd, so we can close the original
  ::close(efd);
  // The SyncFence destructor will close the duped fd
}

TEST(SyncFenceTest, MoveConstructor) {
  int const efd = eventfd(0, EFD_CLOEXEC);
  ASSERT_GE(efd, 0);

  auto result = drm::sync::SyncFence::import_fd(efd);
  ASSERT_TRUE(result.has_value());
  ::close(efd);

  drm::sync::SyncFence const fence2(std::move(*result));
  // fence2 should hold the fd now; original is moved-from
}

TEST(SyncFenceTest, MoveAssignment) {
  int const efd1 = eventfd(0, EFD_CLOEXEC);
  int const efd2 = eventfd(0, EFD_CLOEXEC);
  ASSERT_GE(efd1, 0);
  ASSERT_GE(efd2, 0);

  auto r1 = drm::sync::SyncFence::import_fd(efd1);
  auto r2 = drm::sync::SyncFence::import_fd(efd2);
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  ::close(efd1);
  ::close(efd2);

  *r1 = std::move(*r2);
  // r1 now holds efd2's duped fd; efd1's duped fd was closed
}

TEST(SyncFenceTest, WaitOnSignaledEventFdSucceeds) {
  int const efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  ASSERT_GE(efd, 0);

  // Signal the eventfd so poll returns immediately
  uint64_t val = 1;
  ASSERT_EQ(::write(efd, &val, sizeof(val)), static_cast<ssize_t>(sizeof(val)));

  auto result = drm::sync::SyncFence::import_fd(efd);
  ASSERT_TRUE(result.has_value());
  ::close(efd);

  auto wait_result = result->wait(std::chrono::milliseconds(100));
  EXPECT_TRUE(wait_result.has_value());
}

TEST(SyncFenceTest, WaitTimesOut) {
  int const efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  ASSERT_GE(efd, 0);

  // Don't signal — should time out
  auto result = drm::sync::SyncFence::import_fd(efd);
  ASSERT_TRUE(result.has_value());
  ::close(efd);

  auto wait_result = result->wait(std::chrono::milliseconds(1));
  EXPECT_FALSE(wait_result.has_value());
}

TEST(SyncFenceTest, WaitOnEmptyFenceIsBadDescriptor) {
  drm::sync::SyncFence const fence;
  auto const r = fence.wait(std::chrono::milliseconds(0));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), std::errc::bad_file_descriptor);
}

TEST(SyncFenceTest, WaitOnClosedFdIsBadDescriptor) {
  int const efd = eventfd(0, EFD_CLOEXEC);
  ASSERT_GE(efd, 0);
  auto fence = drm::sync::SyncFence::import_fd(efd);
  ::close(efd);
  ASSERT_TRUE(fence.has_value());

  ::close(fence->fd());
  auto const r = fence->wait(std::chrono::milliseconds(100));
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), std::errc::bad_file_descriptor);
}

// The read end of a pipe whose writer is gone polls as POLLHUP, the write end of
// one whose reader is gone as POLLERR; neither has POLLIN.
TEST(SyncFenceTest, WaitOnHangupOrErrorIsNotSuccess) {
  for (std::size_t const kept : {0U, 1U}) {
    std::array<int, 2> ends{-1, -1};
    ASSERT_EQ(::pipe(ends.data()), 0);
    ::close(ends.at(1 - kept));
    auto const fence = drm::sync::SyncFence::import_fd(ends.at(kept));
    ::close(ends.at(kept));
    ASSERT_TRUE(fence.has_value());

    auto const r = fence->wait(std::chrono::milliseconds(100));
    ASSERT_FALSE(r.has_value()) << "end " << kept;
    EXPECT_EQ(r.error(), std::errc::io_error) << "end " << kept;
  }
}

// Data that arrived before the hangup still counts as signaled.
TEST(SyncFenceTest, WaitSucceedsWhenSignaledBeforeHangup) {
  std::array<int, 2> ends{-1, -1};
  ASSERT_EQ(::pipe(ends.data()), 0);
  ASSERT_EQ(::write(ends[1], "x", 1), 1);
  ::close(ends[1]);
  auto const fence = drm::sync::SyncFence::import_fd(ends[0]);
  ::close(ends[0]);
  ASSERT_TRUE(fence.has_value());
  EXPECT_TRUE(fence->wait(std::chrono::milliseconds(100)).has_value());
}

// A signal every 5 ms must neither end the wait early nor start its time again.
TEST(SyncFenceTest, SignalsNeitherEndNorExtendTheWait) {
  int const efd = eventfd(0, EFD_CLOEXEC);
  ASSERT_GE(efd, 0);
  auto const fence = drm::sync::SyncFence::import_fd(efd);
  ::close(efd);
  ASSERT_TRUE(fence.has_value());

  struct sigaction action{};
  struct sigaction old_action{};
  action.sa_handler = [](int) {};
  ASSERT_EQ(::sigaction(SIGALRM, &action, &old_action), 0);
  itimerval const every_5_ms{{0, 5000}, {0, 5000}};
  itimerval const off{};
  ASSERT_EQ(::setitimer(ITIMER_REAL, &every_5_ms, nullptr), 0);

  auto const start = std::chrono::steady_clock::now();
  auto const r = fence->wait(std::chrono::milliseconds(60));
  auto const took = std::chrono::steady_clock::now() - start;

  ::setitimer(ITIMER_REAL, &off, nullptr);
  ::sigaction(SIGALRM, &old_action, nullptr);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error(), std::errc::timed_out);
  EXPECT_GE(took, std::chrono::milliseconds(60));
  EXPECT_LT(took, std::chrono::seconds(2));
}

TEST(SyncFenceTest, ExtremeTimeoutsDoNotOverflow) {
  int const efd = eventfd(1, EFD_CLOEXEC);
  ASSERT_GE(efd, 0);
  auto const fence = drm::sync::SyncFence::import_fd(efd);
  ::close(efd);
  ASSERT_TRUE(fence.has_value());
  EXPECT_TRUE(fence->wait(std::chrono::milliseconds::min()).has_value());
  EXPECT_TRUE(fence->wait(std::chrono::milliseconds::max()).has_value());
}
