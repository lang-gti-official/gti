// The std.async reactor at the runtime boundary: what a GTI program cannot
// arrange, such as a descriptor closed or reused while it is watched.

#if !defined(_WIN32)

#include "unit_test.h"

#include "gti/tcp.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

void check(bool condition, const char *expression, int line) {
  if (!condition) {
    std::fprintf(stderr, "line %d: %s\n", line, expression);
    std::exit(1);
  }
}
#define CHECK(condition) check((condition), #condition, __LINE__)

struct Pair {
  int32_t near = -1;
  int32_t far = -1;
  Pair() { CHECK(gti_rt_tcp_job_pair_v1(&near, &far) == GTI_TCP_OK_V1); }
  Pair(const Pair &) = delete;
  Pair &operator=(const Pair &) = delete;
  ~Pair() {
    closeNear();
    if (far >= 0) {
      gti_rt_tcp_close_v1(far);
    }
  }
  void closeNear() {
    if (near >= 0) {
      gti_rt_tcp_close_v1(near);
      near = -1;
    }
  }
  void send() { CHECK(gti_rt_tcp_job_signal_v1(far) == GTI_TCP_OK_V1); }
  void receive() {
    char byte = 0;
    CHECK(read(near, &byte, 1) == 1);
  }
};

uint64_t identity(int32_t descriptor) {
  uint64_t value = 0;
  CHECK(gti_rt_tcp_identity_v1(descriptor, &value) == GTI_TCP_OK_V1);
  return value;
}

void watch(int32_t descriptor, uint32_t interest, uint64_t token) {
  CHECK(gti_rt_tcp_reactor_watch_v1(descriptor, identity(descriptor), interest,
                                    token) == GTI_TCP_OK_V1);
}

bool finished(std::initializer_list<uint64_t> expected, uint64_t capacity = 8) {
  std::vector<uint64_t> tokens(capacity);
  uint64_t count = 0;
  // A bounded wait, so that a missing report fails instead of hanging. The
  // host may wake for a socket nothing watches, so an empty report retries.
  for (int attempt = 0; attempt < 8 && count == 0; ++attempt) {
    CHECK(gti_rt_tcp_reactor_wait_v1(expected.size() == 0 ? 0 : 5000000000,
                                     tokens.data(), capacity,
                                     &count) == GTI_TCP_OK_V1);
  }
  tokens.resize(count);
  return tokens == std::vector<uint64_t>(expected);
}

constexpr uint32_t reading = GTI_TCP_INTEREST_READ_V1;
constexpr uint32_t writing = GTI_TCP_INTEREST_WRITE_V1;

void arguments() {
  Pair pair;
  uint64_t token = 0;
  uint64_t count = 0;
  const uint64_t near = identity(pair.near);
  CHECK(gti_rt_tcp_reactor_watch_v1(pair.near, near, 0, 0) != GTI_TCP_OK_V1);
  CHECK(gti_rt_tcp_reactor_watch_v1(pair.near, near, 4, 0) != GTI_TCP_OK_V1);
  CHECK(gti_rt_tcp_reactor_watch_v1(pair.near, near, reading, ~uint64_t(0)) !=
        GTI_TCP_OK_V1);
  CHECK(gti_rt_tcp_reactor_wait_v1(0, &token, 0, &count) != GTI_TCP_OK_V1);
  CHECK(gti_rt_tcp_reactor_wait_v1(0, nullptr, 1, &count) != GTI_TCP_OK_V1);
  gti_rt_tcp_reactor_cancel_v1(1000);
  // A token names one unfinished watch at a time.
  watch(pair.near, reading, 0);
  CHECK(gti_rt_tcp_reactor_watch_v1(pair.near, near, reading, 0) !=
        GTI_TCP_OK_V1);
  CHECK(finished({}));
  // A wait that nothing ends stops at its timeout.
  CHECK(gti_rt_tcp_reactor_wait_v1(1500000, &token, 1, &count) ==
            GTI_TCP_OK_V1 &&
        count == 0);
  gti_rt_tcp_reactor_cancel_v1(0);
}

void sharedSocket() {
  Pair pair;
  watch(pair.near, reading, 0);
  watch(pair.near, reading, 1);
  watch(pair.near, reading, 2);
  gti_rt_tcp_reactor_cancel_v1(1);
  pair.send();
  // Both report in order, one per call when only one fits.
  CHECK(finished({0}, 1));
  CHECK(finished({2}, 1));
  CHECK(finished({}));
}

void cancelledReport() {
  Pair pair;
  watch(pair.near, reading, 0);
  watch(pair.near, reading, 1);
  pair.send();
  CHECK(finished({0}, 1));
  // Token 1 has finished but is unreported: cancelling takes it back, and its
  // next watch reports once.
  gti_rt_tcp_reactor_cancel_v1(1);
  pair.receive();
  watch(pair.near, reading, 1);
  CHECK(finished({}));
  pair.send();
  CHECK(finished({1}));
  CHECK(finished({}));
}

void directions() {
  Pair pair;
  watch(pair.near, reading, 0);
  watch(pair.near, writing, 1);
  CHECK(finished({1}));
  pair.send();
  CHECK(finished({0}));
}

void unclaimedReadiness() {
  Pair pair;
  watch(pair.near, reading, 0);
  gti_rt_tcp_reactor_cancel_v1(0);
  pair.send();
  CHECK(finished({}));
  watch(pair.near, reading, 0);
  CHECK(finished({0}));
}

void hangUp() {
  Pair pair;
  watch(pair.near, reading, 0);
  gti_rt_tcp_close_v1(pair.far);
  pair.far = -1;
  CHECK(finished({0}));
}

void closedAndReused() {
  Pair pair;
  const int32_t descriptor = pair.near;
  const uint64_t old = identity(descriptor);
  watch(descriptor, reading, 0);
  pair.closeNear();
  CHECK(finished({0}));
  // Unknown to the runtime, so closed.
  CHECK(gti_rt_tcp_reactor_watch_v1(descriptor, old, reading, 0) ==
        GTI_TCP_OK_V1);
  CHECK(finished({0}));
  Pair other;
  CHECK(other.near == descriptor);
  watch(other.near, reading, 0);
  CHECK(finished({}));
  // The old identity is stale and leaves the new owner's watch alone.
  CHECK(gti_rt_tcp_reactor_watch_v1(descriptor, old, reading, 1) ==
        GTI_TCP_OK_V1);
  CHECK(finished({1}));
  other.send();
  CHECK(finished({0}));
}

void otherThread() {
  Pair pair;
  std::thread([&pair] {
    watch(pair.near, reading, 0);
    CHECK(finished({}));
  }).join();
  // The descriptor outlived the reactor that watched it.
  watch(pair.near, reading, 0);
  pair.send();
  CHECK(finished({0}));
  // Closed elsewhere: the next wait reports it.
  pair.receive();
  watch(pair.near, reading, 0);
  std::thread([&pair] { pair.closeNear(); }).join();
  CHECK(finished({0}));
}

void watchSignal(uint64_t signal, uint64_t token) {
  CHECK(gti_rt_tcp_reactor_signal_watch_v1(signal, token) == GTI_TCP_OK_V1);
}

void signalOnce() {
  // Posted before the watch, after it, and by another thread while the
  // reactor waits.
  uint64_t signal = gti_rt_tcp_reactor_signal_create_v1();
  CHECK(signal != 0);
  gti_rt_tcp_reactor_signal_post_v1(signal);
  watchSignal(signal, 0);
  CHECK(finished({0}));
  CHECK(finished({}));
  signal = gti_rt_tcp_reactor_signal_create_v1();
  watchSignal(signal, 0);
  CHECK(gti_rt_tcp_reactor_signal_watch_v1(signal, 0) != GTI_TCP_OK_V1);
  CHECK(finished({}));
  gti_rt_tcp_reactor_signal_post_v1(signal);
  gti_rt_tcp_reactor_signal_post_v1(signal);
  CHECK(finished({0}));
  CHECK(finished({}));
  signal = gti_rt_tcp_reactor_signal_create_v1();
  watchSignal(signal, 0);
  int value = 0;
  std::thread poster([signal, &value] {
    usleep(20000);
    value = 1;
    gti_rt_tcp_reactor_signal_post_v1(signal);
  });
  CHECK(finished({0}));
  CHECK(value == 1);
  poster.join();
}

void signalEnded() {
  // Ended signals: posting is harmless and a watch finishes at once.
  uint64_t signal = gti_rt_tcp_reactor_signal_create_v1();
  gti_rt_tcp_reactor_signal_drop_v1(signal);
  gti_rt_tcp_reactor_signal_drop_v1(signal);
  gti_rt_tcp_reactor_signal_post_v1(signal);
  watchSignal(signal, 0);
  CHECK(finished({0}));
  signal = gti_rt_tcp_reactor_signal_create_v1();
  watchSignal(signal, 0);
  gti_rt_tcp_reactor_cancel_v1(0);
  gti_rt_tcp_reactor_signal_post_v1(signal);
  CHECK(finished({}));
  // A post that its watch was cancelled after does not finish the token's
  // next watch.
  signal = gti_rt_tcp_reactor_signal_create_v1();
  watchSignal(signal, 0);
  gti_rt_tcp_reactor_signal_post_v1(signal);
  gti_rt_tcp_reactor_cancel_v1(0);
  Pair pair;
  watch(pair.near, reading, 0);
  CHECK(finished({}));
  pair.send();
  CHECK(finished({0}));
  // A reactor that is gone.
  signal = gti_rt_tcp_reactor_signal_create_v1();
  std::thread([signal] { watchSignal(signal, 0); }).join();
  gti_rt_tcp_reactor_signal_post_v1(signal);
}

void signalBesideSocket() {
  Pair pair;
  const uint64_t signal = gti_rt_tcp_reactor_signal_create_v1();
  watch(pair.near, reading, 0);
  watchSignal(signal, 1);
  gti_rt_tcp_reactor_signal_post_v1(signal);
  CHECK(finished({1}));
  pair.send();
  CHECK(finished({0}));
}

// Two threads' reactors wake each other in turn: no post is ever missed.
void signalPingPong() {
  constexpr int rounds = 20000;
  std::vector<uint64_t> there(rounds), back(rounds);
  for (int round = 0; round < rounds; ++round) {
    there[round] = gti_rt_tcp_reactor_signal_create_v1();
    back[round] = gti_rt_tcp_reactor_signal_create_v1();
  }
  std::thread other([&] {
    for (int round = 0; round < rounds; ++round) {
      watchSignal(there[round], 0);
      CHECK(finished({0}));
      gti_rt_tcp_reactor_signal_post_v1(back[round]);
    }
  });
  for (int round = 0; round < rounds; ++round) {
    gti_rt_tcp_reactor_signal_post_v1(there[round]);
    watchSignal(back[round], 0);
    CHECK(finished({0}));
  }
  other.join();
}

} // namespace

GTI_UNIT_TEST(tcp_reactor_arguments) {
  arguments();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_shared_socket) {
  sharedSocket();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_cancelled_report) {
  cancelledReport();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_directions) {
  directions();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_unclaimed_readiness) {
  unclaimedReadiness();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_hang_up) {
  hangUp();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_closed_and_reused) {
  closedAndReused();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_other_thread) {
  otherThread();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_signal_once) {
  signalOnce();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_signal_ended) {
  signalEnded();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_signal_beside_socket) {
  signalBesideSocket();
  return 0;
}

GTI_UNIT_TEST(tcp_reactor_signal_ping_pong) {
  signalPingPong();
  return 0;
}

#endif
