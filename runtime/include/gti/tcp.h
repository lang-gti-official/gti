#pragma once

#include "gti/c_abi.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Private, versioned stream-socket boundary for <std/tcp>. Public GTI programs
// use std::tcp owners and never observe these entries. The runtime owns only
// what differs per host: native address layout, socket constants, errno
// classification, descriptor flags and SIGPIPE suppression. Address parsing,
// formatting, buffering, retry and ownership policy stay in GTI source.
//
// Descriptors are nonnegative int32 values owned by the caller from the moment
// an entry reports one until gti_rt_tcp_close_v1 consumes it. Every entry is
// call-bounded: no buffer, view or address pointer is retained after return.
// Interrupted system calls are retried inside the runtime.

typedef uint32_t gti_tcp_status_v1;
enum {
  GTI_TCP_OK_V1 = 0,
  GTI_TCP_WOULD_BLOCK_V1 = 1,
  GTI_TCP_TIMED_OUT_V1 = 2,
  GTI_TCP_CONNECTION_REFUSED_V1 = 3,
  GTI_TCP_CONNECTION_RESET_V1 = 4,
  GTI_TCP_CONNECTION_ABORTED_V1 = 5,
  GTI_TCP_NOT_CONNECTED_V1 = 6,
  GTI_TCP_BROKEN_PIPE_V1 = 7,
  GTI_TCP_ADDRESS_IN_USE_V1 = 8,
  GTI_TCP_ADDRESS_NOT_AVAILABLE_V1 = 9,
  GTI_TCP_NETWORK_UNREACHABLE_V1 = 10,
  GTI_TCP_HOST_UNREACHABLE_V1 = 11,
  GTI_TCP_PERMISSION_DENIED_V1 = 12,
  GTI_TCP_INVALID_ARGUMENT_V1 = 13,
  GTI_TCP_NAME_NOT_FOUND_V1 = 14,
  GTI_TCP_NAME_RESOLUTION_FAILED_V1 = 15,
  GTI_TCP_RESOURCE_EXHAUSTED_V1 = 16,
  GTI_TCP_UNSUPPORTED_V1 = 17,
  GTI_TCP_FAILED_V1 = 18,
};

// An encoded socket address is exactly GTI_TCP_ADDRESS_SIZE_V1 bytes:
//   [0]      family tag, 4 (IPv4) or 6 (IPv6)
//   [1]      reserved, zero
//   [2..3]   port, big-endian
//   [4..7]   IPv6 scope id, big-endian (zero for IPv4)
//   [8..23]  address bytes in network order; IPv4 uses [8..11], rest zero
// The record is a byte sequence, not a native sockaddr, so GTI source never
// depends on a host's sockaddr layout.
enum { GTI_TCP_ADDRESS_SIZE_V1 = 24 };

typedef uint32_t gti_tcp_option_v1;
enum {
  // value: 0 or 1. Applies to reads, writes and accept on this descriptor.
  GTI_TCP_OPTION_NONBLOCKING_V1 = 0,
  // value: 0 or 1 (TCP_NODELAY).
  GTI_TCP_OPTION_NODELAY_V1 = 1,
  // value: milliseconds; 0 removes the timeout. A blocking read or write
  // that expires reports GTI_TCP_TIMED_OUT_V1.
  GTI_TCP_OPTION_READ_TIMEOUT_MS_V1 = 2,
  GTI_TCP_OPTION_WRITE_TIMEOUT_MS_V1 = 3,
  // value: 0 or 1 (SO_KEEPALIVE).
  GTI_TCP_OPTION_KEEPALIVE_V1 = 4,
};

typedef uint32_t gti_tcp_listen_flags_v1;
enum {
  GTI_TCP_LISTEN_REUSE_ADDRESS_V1 = 1,
  GTI_TCP_LISTEN_IPV6_ONLY_V1 = 2,
};

typedef uint32_t gti_tcp_interest_v1;
enum {
  GTI_TCP_INTEREST_READ_V1 = 1,
  GTI_TCP_INTEREST_WRITE_V1 = 2,
};

// Creates a stream socket and connects it to address. A negative timeout_ms
// waits as long as the host allows; otherwise the connection attempt fails
// with GTI_TCP_TIMED_OUT_V1 after that many milliseconds. On success the
// descriptor is blocking, close-on-exec and never raises SIGPIPE.
gti_tcp_status_v1 gti_rt_tcp_connect_v1(const uint8_t *address,
                                        int64_t timeout_ms,
                                        int32_t *output_descriptor);

// Starts a connection without waiting: creates a nonblocking stream socket
// and begins connecting it to address. *output_pending is 1 when the attempt
// is still in progress; wait for the descriptor to become writable, then call
// gti_rt_tcp_connect_finish_v1. The descriptor stays nonblocking,
// close-on-exec, never raises SIGPIPE and already has its identity.
gti_tcp_status_v1 gti_rt_tcp_connect_start_v1(const uint8_t *address,
                                              int32_t *output_descriptor,
                                              uint32_t *output_pending);

// Reports how a connection started by gti_rt_tcp_connect_start_v1 ended,
// once its descriptor is writable: GTI_TCP_OK_V1 when connected, or the
// pending error. Closes nothing.
gti_tcp_status_v1 gti_rt_tcp_connect_finish_v1(int32_t descriptor);

// Blocking-job channel for std::async::blocking. Creates a connected pair of
// nonblocking, close-on-exec descriptors that never raise SIGPIPE, both with
// identities: the scheduler keeps *output_scheduler and polls it for the
// worker's completion; the worker keeps *output_worker and polls it for a
// stop request. Each end is closed with gti_rt_tcp_close_v1.
gti_tcp_status_v1 gti_rt_tcp_job_pair_v1(int32_t *output_scheduler,
                                         int32_t *output_worker);

// Sends one signal byte from either end of a job pair. A full buffer or a
// peer that already closed counts as delivered.
gti_tcp_status_v1 gti_rt_tcp_job_signal_v1(int32_t descriptor);

// Makes descriptor the calling thread's stop descriptor (negative clears it).
// Runtime operations that wait inside the thread, such as an HTTP transfer or
// a captured child process, end early with their cancelled outcome once the
// stop descriptor is readable or hung up.
void gti_rt_tcp_job_stop_install_v1(int32_t descriptor);

// 1 when the calling thread has a stop descriptor that is readable or hung
// up, otherwise 0.
uint32_t gti_rt_tcp_job_stop_requested_v1(void);

// The calling thread's stop descriptor, or -1. For other runtime units that
// add it to their own host waits.
int32_t gti_rt_tcp_job_stop_descriptor_v1(void);

// Creates, binds and listens on address. backlog <= 0 selects the host
// default.
gti_tcp_status_v1 gti_rt_tcp_listen_v1(const uint8_t *address, int32_t backlog,
                                       gti_tcp_listen_flags_v1 flags,
                                       int32_t *output_descriptor);

// Accepts one pending connection. output_peer receives an encoded address.
gti_tcp_status_v1 gti_rt_tcp_accept_v1(int32_t listener, uint8_t *output_peer,
                                       int32_t *output_descriptor);

// Receives at most capacity bytes. A zero count with GTI_TCP_OK_V1 is the
// peer's orderly end of stream (or an empty request).
gti_tcp_status_v1 gti_rt_tcp_read_v1(int32_t descriptor, uint8_t *output,
                                     uint64_t capacity, uint64_t *output_count);

// Sends at most length bytes and reports the committed prefix.
gti_tcp_status_v1 gti_rt_tcp_write_v1(int32_t descriptor, const uint8_t *input,
                                      uint64_t length, uint64_t *output_count);

// how: 0 read side, 1 write side, 2 both.
gti_tcp_status_v1 gti_rt_tcp_shutdown_v1(int32_t descriptor, uint32_t how);

// Consumes descriptor whatever the status: a failed close is not retryable.
gti_tcp_status_v1 gti_rt_tcp_close_v1(int32_t descriptor);

gti_tcp_status_v1 gti_rt_tcp_local_address_v1(int32_t descriptor,
                                              uint8_t *output);
gti_tcp_status_v1 gti_rt_tcp_peer_address_v1(int32_t descriptor,
                                             uint8_t *output);

gti_tcp_status_v1 gti_rt_tcp_set_option_v1(int32_t descriptor,
                                           gti_tcp_option_v1 option,
                                           int64_t value);

// Waits until the descriptor is ready for one of the interest bits. A negative
// timeout waits indefinitely; expiry reports GTI_TCP_TIMED_OUT_V1. On success
// output_ready holds the ready interest bits; hang-up and error conditions
// report every requested bit so the next operation observes them.
gti_tcp_status_v1 gti_rt_tcp_wait_v1(int32_t descriptor,
                                     gti_tcp_interest_v1 interest,
                                     int64_t timeout_ms,
                                     uint32_t *output_ready);

// Readiness of one poll entry. The read and write bits use the interest
// values; hang-up and error are reported whatever the interest, and a stale
// entry (its descriptor was closed, or closed and reused, since the caller
// recorded its identity) reports only GTI_TCP_READY_STALE_V1.
enum {
  GTI_TCP_READY_HANGUP_V1 = 4,
  GTI_TCP_READY_ERROR_V1 = 8,
  GTI_TCP_READY_STALE_V1 = 16,
};

// The identity the runtime assigned to an open descriptor. Every descriptor
// an entry above creates receives a fresh nonzero identity before it is
// reported, and gti_rt_tcp_close_v1 forgets it before closing, so a reused
// descriptor number never carries an earlier socket's identity. An unknown
// descriptor reports GTI_TCP_INVALID_ARGUMENT_V1.
gti_tcp_status_v1 gti_rt_tcp_identity_v1(int32_t descriptor,
                                         uint64_t *output_identity);

// Waits until one of count entries is ready or timeout_ms elapses (negative:
// indefinitely). Entry i is descriptors[i] with interests[i] (read/write
// bits) and the identity identities[i]; ready[i] receives its readiness. An
// entry whose identity does not match both before and after the host wait is
// stale: it is not waited on and reports only GTI_TCP_READY_STALE_V1.
// output_ready_count receives the number of live entries with readiness;
// expiry reports GTI_TCP_OK_V1 with zero. Interrupted waits resume with the
// remaining time. No pointer is retained after return.
gti_tcp_status_v1
gti_rt_tcp_poll_v1(const int32_t *descriptors, const uint32_t *interests,
                   const uint64_t *identities, uint32_t *ready, uint64_t count,
                   int64_t timeout_ms, uint64_t *output_ready_count);

// The calling thread's reactor: the std.async scheduler's readiness wait,
// kqueue on macOS and epoll on Linux. The reactor registers a descriptor with
// the host the first time it is watched in a direction and keeps it there
// until it closes, so a wait costs time in the sockets that became ready, not
// in every one being watched. The registration is edge triggered: a caller
// watches only after a nonblocking operation reported
// GTI_TCP_WOULD_BLOCK_V1, or after creating the descriptor, and treats
// readiness as a hint.
//
// gti_rt_tcp_reactor_watch_v1 starts one watch of descriptor, which carries
// identity, for the interest bits (at least one). token names the watch: a
// small number the caller picks that names no other unfinished watch on this
// thread. Several watches may share a descriptor. The watch finishes when
// gti_rt_tcp_reactor_wait_v1 reports its token or
// gti_rt_tcp_reactor_cancel_v1 ends it. A descriptor that is closed, or was
// closed and reused, finishes its watches.
gti_tcp_status_v1 gti_rt_tcp_reactor_watch_v1(int32_t descriptor,
                                              uint64_t identity,
                                              uint32_t interest,
                                              uint64_t token);

// Ends the watch token without reporting it; an unknown token is ignored.
void gti_rt_tcp_reactor_cancel_v1(uint64_t token);

// Waits until a watch of the calling thread finishes or timeout_ns
// nanoseconds elapse (negative: indefinitely), then writes up to capacity
// finished tokens, in the order they finished, and their count. It may also
// return none early. Finished tokens that do not fit are reported by the next
// call, which then does not block. No pointer is retained after return.
gti_tcp_status_v1 gti_rt_tcp_reactor_wait_v1(int64_t timeout_ns,
                                             uint64_t *tokens,
                                             uint64_t capacity,
                                             uint64_t *output_count);

// Signals: how one thread finishes a watch on another's reactor. Each is used
// once. gti_rt_tcp_reactor_signal_create_v1 returns a fresh nonzero signal;
// any thread may post it, before or after it is watched; the watch token then
// finishes as a descriptor's does. A signal ends when its watch finishes or
// is cancelled, or when it is dropped unwatched; posting, watching or
// dropping one that has ended is harmless, and such a watch finishes at once.
// Evaluations before a post happen before the wait that reports its token.
uint64_t gti_rt_tcp_reactor_signal_create_v1(void);
void gti_rt_tcp_reactor_signal_post_v1(uint64_t signal);
void gti_rt_tcp_reactor_signal_drop_v1(uint64_t signal);
gti_tcp_status_v1 gti_rt_tcp_reactor_signal_watch_v1(uint64_t signal,
                                                     uint64_t token);

// Resolves host for stream sockets. family is 0 (any), 4 or 6. Up to
// capacity encoded addresses, each carrying port, are written to output in
// resolver order; output_count receives how many were written.
gti_tcp_status_v1 gti_rt_tcp_resolve_v1(gti_c_string_view host, uint32_t port,
                                        uint32_t family, uint8_t *output,
                                        uint64_t capacity,
                                        uint64_t *output_count);

#ifdef __cplusplus
}
#endif
