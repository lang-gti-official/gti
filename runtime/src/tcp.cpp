#include "gti/tcp.h"
#include "process_lifetime.h"

#include <cstring>
#include <string>

#if defined(_WIN32)

// std.tcp rejects Windows targets at import; these entries keep the runtime
// archive linkable there until a reviewed Winsock adapter exists.
extern "C" {
gti_tcp_status_v1 gti_rt_tcp_connect_v1(const uint8_t *, int64_t, int32_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_connect_start_v1(const uint8_t *, int32_t *,
                                              uint32_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_connect_finish_v1(int32_t) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_job_pair_v1(int32_t *, int32_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_job_signal_v1(int32_t) {
  return GTI_TCP_UNSUPPORTED_V1;
}
void gti_rt_tcp_job_stop_install_v1(int32_t) {}
uint32_t gti_rt_tcp_job_stop_requested_v1(void) { return 0; }
int32_t gti_rt_tcp_job_stop_descriptor_v1(void) { return -1; }
gti_tcp_status_v1 gti_rt_tcp_listen_v1(const uint8_t *, int32_t,
                                       gti_tcp_listen_flags_v1, int32_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_accept_v1(int32_t, uint8_t *, int32_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_read_v1(int32_t, uint8_t *, uint64_t, uint64_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_write_v1(int32_t, const uint8_t *, uint64_t,
                                      uint64_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_shutdown_v1(int32_t, uint32_t) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_close_v1(int32_t) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_local_address_v1(int32_t, uint8_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_peer_address_v1(int32_t, uint8_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_set_option_v1(int32_t, gti_tcp_option_v1,
                                           int64_t) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_wait_v1(int32_t, gti_tcp_interest_v1, int64_t,
                                     uint32_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_resolve_v1(gti_c_string_view, uint32_t, uint32_t,
                                        uint8_t *, uint64_t, uint64_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_identity_v1(int32_t, uint64_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_poll_v1(const int32_t *, const uint32_t *,
                                     const uint64_t *, uint32_t *, uint64_t,
                                     int64_t, uint64_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
gti_tcp_status_v1 gti_rt_tcp_reactor_watch_v1(int32_t, uint64_t, uint32_t,
                                              uint64_t) {
  return GTI_TCP_UNSUPPORTED_V1;
}
void gti_rt_tcp_reactor_cancel_v1(uint64_t) {}
gti_tcp_status_v1 gti_rt_tcp_reactor_wait_v1(int64_t, uint64_t *, uint64_t,
                                             uint64_t *) {
  return GTI_TCP_UNSUPPORTED_V1;
}
uint64_t gti_rt_tcp_reactor_signal_create_v1(void) { return 0; }
void gti_rt_tcp_reactor_signal_post_v1(uint64_t) {}
void gti_rt_tcp_reactor_signal_drop_v1(uint64_t) {}
gti_tcp_status_v1 gti_rt_tcp_reactor_signal_watch_v1(uint64_t, uint64_t) {
  return GTI_TCP_UNSUPPORTED_V1;
}
}

#else

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#else
#include <sys/event.h>
#endif

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// Identities of the descriptors this runtime created. Readiness pollers
// compare them so that a closed descriptor, or a number reused by another
// socket, never reports readiness for an earlier registration.
gti::runtime::detail::ProcessLifetime<std::mutex> identityMutexStorage;
std::mutex &identityMutex = identityMutexStorage.value;

// Descriptors a reactor registered that have closed since it last looked.
// identityMutex guards entries; any lets the reactor skip the lock.
struct ClosedDescriptors {
  std::atomic<bool> any{false};
  std::vector<std::pair<int32_t, uint64_t>> entries;
};

struct DescriptorRecord {
  uint64_t identity = 0;
  // The reactors to tell when the descriptor closes: the host drops a closed
  // descriptor's registration without reporting it.
  std::vector<std::shared_ptr<ClosedDescriptors>> watchers;
};

std::unordered_map<int32_t, DescriptorRecord> &identities() {
  static auto *table = new std::unordered_map<int32_t, DescriptorRecord>();
  return *table;
}
uint64_t nextIdentity = 1;

// Caller holds identityMutex.
void tellWatchers(int32_t descriptor, const DescriptorRecord &record) {
  for (const auto &watcher : record.watchers) {
    watcher->entries.emplace_back(descriptor, record.identity);
    watcher->any.store(true, std::memory_order_release);
  }
}

void recordIdentity(int32_t descriptor) {
  const std::lock_guard<std::mutex> guard(identityMutex);
  DescriptorRecord &record = identities()[descriptor];
  tellWatchers(descriptor, record);
  record = DescriptorRecord{nextIdentity++, {}};
}

void forgetIdentity(int32_t descriptor) {
  const std::lock_guard<std::mutex> guard(identityMutex);
  const auto found = identities().find(descriptor);
  if (found != identities().end()) {
    tellWatchers(descriptor, found->second);
    identities().erase(found);
  }
}

// Whether descriptor still carries identity. Caller holds identityMutex.
bool currentIdentity(int32_t descriptor, uint64_t identity) {
  const auto found = identities().find(descriptor);
  return found != identities().end() && found->second.identity == identity;
}

gti_tcp_status_v1 classify(int error) {
  switch (error) {
  case 0:
    return GTI_TCP_OK_V1;
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
  case EWOULDBLOCK:
#endif
  case EAGAIN:
  case EINPROGRESS:
  case EALREADY:
    return GTI_TCP_WOULD_BLOCK_V1;
  case ETIMEDOUT:
    return GTI_TCP_TIMED_OUT_V1;
  case ECONNREFUSED:
    return GTI_TCP_CONNECTION_REFUSED_V1;
  case ECONNRESET:
    return GTI_TCP_CONNECTION_RESET_V1;
  case ECONNABORTED:
    return GTI_TCP_CONNECTION_ABORTED_V1;
  case ENOTCONN:
    return GTI_TCP_NOT_CONNECTED_V1;
  case EPIPE:
    return GTI_TCP_BROKEN_PIPE_V1;
  case EADDRINUSE:
    return GTI_TCP_ADDRESS_IN_USE_V1;
  case EADDRNOTAVAIL:
    return GTI_TCP_ADDRESS_NOT_AVAILABLE_V1;
  case ENETUNREACH:
  case ENETDOWN:
    return GTI_TCP_NETWORK_UNREACHABLE_V1;
  case EHOSTUNREACH:
#ifdef EHOSTDOWN
  case EHOSTDOWN:
#endif
    return GTI_TCP_HOST_UNREACHABLE_V1;
  case EACCES:
  case EPERM:
    return GTI_TCP_PERMISSION_DENIED_V1;
  case EINVAL:
  case EBADF:
  case ENOTSOCK:
  case EAFNOSUPPORT:
  case EDESTADDRREQ:
  case EISCONN:
    return GTI_TCP_INVALID_ARGUMENT_V1;
  case EMFILE:
  case ENFILE:
  case ENOBUFS:
  case ENOMEM:
    return GTI_TCP_RESOURCE_EXHAUSTED_V1;
  case EOPNOTSUPP:
  case EPROTONOSUPPORT:
    return GTI_TCP_UNSUPPORTED_V1;
  default:
    return GTI_TCP_FAILED_V1;
  }
}

uint32_t readBig32(const uint8_t *bytes) {
  return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) |
         (uint32_t(bytes[2]) << 8) | uint32_t(bytes[3]);
}

void writeBig32(uint8_t *bytes, uint32_t value) {
  bytes[0] = uint8_t(value >> 24);
  bytes[1] = uint8_t(value >> 16);
  bytes[2] = uint8_t(value >> 8);
  bytes[3] = uint8_t(value);
}

// Decodes an encoded record into native storage, rejecting malformed tags.
bool decodeAddress(const uint8_t *encoded, sockaddr_storage &storage,
                   socklen_t &length) {
  if (encoded == nullptr || encoded[1] != 0) {
    return false;
  }
  std::memset(&storage, 0, sizeof(storage));
  const uint16_t port = uint16_t((uint16_t(encoded[2]) << 8) | encoded[3]);
  if (encoded[0] == 4) {
    auto *address = reinterpret_cast<sockaddr_in *>(&storage);
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    address->sin_len = sizeof(sockaddr_in);
#endif
    address->sin_family = AF_INET;
    address->sin_port = htons(port);
    std::memcpy(&address->sin_addr, encoded + 8, 4);
    length = sizeof(sockaddr_in);
    return true;
  }
  if (encoded[0] == 6) {
    auto *address = reinterpret_cast<sockaddr_in6 *>(&storage);
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    address->sin6_len = sizeof(sockaddr_in6);
#endif
    address->sin6_family = AF_INET6;
    address->sin6_port = htons(port);
    address->sin6_scope_id = readBig32(encoded + 4);
    std::memcpy(&address->sin6_addr, encoded + 8, 16);
    length = sizeof(sockaddr_in6);
    return true;
  }
  return false;
}

bool encodeAddress(const sockaddr *native, uint8_t *encoded) {
  std::memset(encoded, 0, GTI_TCP_ADDRESS_SIZE_V1);
  if (native->sa_family == AF_INET) {
    const auto *address = reinterpret_cast<const sockaddr_in *>(native);
    const uint16_t port = ntohs(address->sin_port);
    encoded[0] = 4;
    encoded[2] = uint8_t(port >> 8);
    encoded[3] = uint8_t(port);
    std::memcpy(encoded + 8, &address->sin_addr, 4);
    return true;
  }
  if (native->sa_family == AF_INET6) {
    const auto *address = reinterpret_cast<const sockaddr_in6 *>(native);
    const uint16_t port = ntohs(address->sin6_port);
    encoded[0] = 6;
    encoded[2] = uint8_t(port >> 8);
    encoded[3] = uint8_t(port);
    writeBig32(encoded + 4, address->sin6_scope_id);
    std::memcpy(encoded + 8, &address->sin6_addr, 16);
    return true;
  }
  return false;
}

// Applies close-on-exec and SIGPIPE suppression to a new descriptor.
bool prepareDescriptor(int descriptor) {
  const int flags = fcntl(descriptor, F_GETFD);
  if (flags < 0 || fcntl(descriptor, F_SETFD, flags | FD_CLOEXEC) != 0) {
    return false;
  }
#ifdef SO_NOSIGPIPE
  int enabled = 1;
  if (setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &enabled,
                 sizeof(enabled)) != 0) {
    return false;
  }
#endif
  return true;
}

bool setNonblocking(int descriptor, bool enabled) {
  const int flags = fcntl(descriptor, F_GETFL);
  if (flags < 0) {
    return false;
  }
  const int updated = enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  return updated == flags || fcntl(descriptor, F_SETFL, updated) == 0;
}

bool isNonblocking(int descriptor) {
  const int flags = fcntl(descriptor, F_GETFL);
  return flags >= 0 && (flags & O_NONBLOCK) != 0;
}

// A blocking descriptor reports EAGAIN only when SO_RCVTIMEO/SO_SNDTIMEO
// expired; report that as a timeout rather than a nonblocking condition.
gti_tcp_status_v1 classifyTransfer(int descriptor, int error) {
  gti_tcp_status_v1 status = classify(error);
  if (status == GTI_TCP_WOULD_BLOCK_V1 && !isNonblocking(descriptor)) {
    return GTI_TCP_TIMED_OUT_V1;
  }
  return status;
}

int openStreamSocket(int family) { return socket(family, SOCK_STREAM, 0); }

void closeQuietly(int descriptor) {
  const int saved = errno;
  close(descriptor);
  errno = saved;
}

// Waits for one poll event, retrying interrupted waits against the original
// deadline. Returns 1 when ready, 0 on timeout and -1 with errno on failure.
int pollOnce(int descriptor, short events, int64_t timeout_ms, short &revents) {
  timeval start{};
  gettimeofday(&start, nullptr);
  for (;;) {
    int wait = -1;
    if (timeout_ms >= 0) {
      timeval now{};
      gettimeofday(&now, nullptr);
      const int64_t elapsed =
          (int64_t(now.tv_sec) - int64_t(start.tv_sec)) * 1000 +
          (int64_t(now.tv_usec) - int64_t(start.tv_usec)) / 1000;
      const int64_t remaining = timeout_ms - elapsed;
      wait = remaining <= 0
                 ? 0
                 : (remaining > 0x7fffffff ? 0x7fffffff : int(remaining));
    }
    pollfd entry{};
    entry.fd = descriptor;
    entry.events = events;
    const int result = poll(&entry, 1, wait);
    if (result < 0 && errno == EINTR) {
      continue;
    }
    revents = entry.revents;
    return result;
  }
}

} // namespace

extern "C" {

gti_tcp_status_v1 gti_rt_tcp_connect_v1(const uint8_t *address,
                                        int64_t timeout_ms,
                                        int32_t *output_descriptor) {
  sockaddr_storage storage{};
  socklen_t length = 0;
  if (output_descriptor == nullptr ||
      !decodeAddress(address, storage, length)) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_descriptor = -1;
  const int descriptor = openStreamSocket(storage.ss_family);
  if (descriptor < 0) {
    return classify(errno);
  }
  if (!prepareDescriptor(descriptor) || !setNonblocking(descriptor, true)) {
    const int error = errno;
    closeQuietly(descriptor);
    return classify(error);
  }
  int result =
      connect(descriptor, reinterpret_cast<sockaddr *>(&storage), length);
  if (result != 0 && errno != EINPROGRESS && errno != EINTR) {
    const int error = errno;
    closeQuietly(descriptor);
    return classify(error);
  }
  if (result != 0) {
    short revents = 0;
    const int ready = pollOnce(descriptor, POLLOUT, timeout_ms, revents);
    if (ready <= 0) {
      const int error = ready == 0 ? ETIMEDOUT : errno;
      closeQuietly(descriptor);
      return classify(error);
    }
    int pending = 0;
    socklen_t pendingLength = sizeof(pending);
    if (getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &pending,
                   &pendingLength) != 0) {
      pending = errno;
    }
    if (pending != 0) {
      closeQuietly(descriptor);
      return classify(pending);
    }
  }
  if (!setNonblocking(descriptor, false)) {
    const int error = errno;
    closeQuietly(descriptor);
    return classify(error);
  }
  recordIdentity(descriptor);
  *output_descriptor = descriptor;
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_connect_start_v1(const uint8_t *address,
                                              int32_t *output_descriptor,
                                              uint32_t *output_pending) {
  sockaddr_storage storage{};
  socklen_t length = 0;
  if (output_descriptor == nullptr || output_pending == nullptr ||
      !decodeAddress(address, storage, length)) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_descriptor = -1;
  *output_pending = 0;
  const int descriptor = openStreamSocket(storage.ss_family);
  if (descriptor < 0) {
    return classify(errno);
  }
  if (!prepareDescriptor(descriptor) || !setNonblocking(descriptor, true)) {
    const int error = errno;
    closeQuietly(descriptor);
    return classify(error);
  }
  const int result =
      connect(descriptor, reinterpret_cast<sockaddr *>(&storage), length);
  if (result != 0 && errno != EINPROGRESS && errno != EINTR) {
    const int error = errno;
    closeQuietly(descriptor);
    return classify(error);
  }
  recordIdentity(descriptor);
  *output_pending = result != 0 ? 1 : 0;
  *output_descriptor = descriptor;
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_connect_finish_v1(int32_t descriptor) {
  int pending = 0;
  socklen_t pendingLength = sizeof(pending);
  if (getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &pending, &pendingLength) !=
      0) {
    return classify(errno);
  }
  if (pending != 0) {
    return classify(pending);
  }
  return GTI_TCP_OK_V1;
}

namespace {
thread_local int32_t jobStopDescriptor = -1;
}

gti_tcp_status_v1 gti_rt_tcp_job_pair_v1(int32_t *output_scheduler,
                                         int32_t *output_worker) {
  if (output_scheduler == nullptr || output_worker == nullptr) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_scheduler = -1;
  *output_worker = -1;
  int ends[2] = {-1, -1};
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0) {
    return classify(errno);
  }
  for (const int end : ends) {
    if (!prepareDescriptor(end) || !setNonblocking(end, true)) {
      const int error = errno;
      closeQuietly(ends[0]);
      closeQuietly(ends[1]);
      return classify(error);
    }
  }
  recordIdentity(ends[0]);
  recordIdentity(ends[1]);
  *output_scheduler = ends[0];
  *output_worker = ends[1];
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_job_signal_v1(int32_t descriptor) {
  if (descriptor < 0) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  const char byte = 1;
#ifdef MSG_NOSIGNAL
  const int flags = MSG_NOSIGNAL;
#else
  const int flags = 0;
#endif
  for (;;) {
    if (send(descriptor, &byte, 1, flags) == 1) {
      return GTI_TCP_OK_V1;
    }
    if (errno == EINTR) {
      continue;
    }
    // A full buffer already holds an unread signal; a closed peer no longer
    // waits for one.
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EPIPE ||
        errno == ECONNRESET) {
      return GTI_TCP_OK_V1;
    }
    return classify(errno);
  }
}

void gti_rt_tcp_job_stop_install_v1(int32_t descriptor) {
  jobStopDescriptor = descriptor < 0 ? -1 : descriptor;
}

uint32_t gti_rt_tcp_job_stop_requested_v1(void) {
  if (jobStopDescriptor < 0) {
    return 0;
  }
  pollfd entry{jobStopDescriptor, POLLIN, 0};
  for (;;) {
    const int ready = poll(&entry, 1, 0);
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    return ready > 0 && (entry.revents & (POLLIN | POLLHUP | POLLERR)) != 0 ? 1
                                                                            : 0;
  }
}

int32_t gti_rt_tcp_job_stop_descriptor_v1(void) { return jobStopDescriptor; }

gti_tcp_status_v1 gti_rt_tcp_listen_v1(const uint8_t *address, int32_t backlog,
                                       gti_tcp_listen_flags_v1 flags,
                                       int32_t *output_descriptor) {
  sockaddr_storage storage{};
  socklen_t length = 0;
  if (output_descriptor == nullptr ||
      !decodeAddress(address, storage, length)) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_descriptor = -1;
  const int descriptor = openStreamSocket(storage.ss_family);
  if (descriptor < 0) {
    return classify(errno);
  }
  int enabled = 1;
  bool ok = prepareDescriptor(descriptor);
  if (ok && (flags & GTI_TCP_LISTEN_REUSE_ADDRESS_V1) != 0) {
    ok = setsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &enabled,
                    sizeof(enabled)) == 0;
  }
  if (ok && storage.ss_family == AF_INET6) {
    int only = (flags & GTI_TCP_LISTEN_IPV6_ONLY_V1) != 0 ? 1 : 0;
    ok = setsockopt(descriptor, IPPROTO_IPV6, IPV6_V6ONLY, &only,
                    sizeof(only)) == 0;
  }
  if (ok) {
    ok = bind(descriptor, reinterpret_cast<sockaddr *>(&storage), length) == 0;
  }
  if (ok) {
    ok = listen(descriptor, backlog > 0 ? backlog : SOMAXCONN) == 0;
  }
  if (!ok) {
    const int error = errno;
    closeQuietly(descriptor);
    return classify(error);
  }
  recordIdentity(descriptor);
  *output_descriptor = descriptor;
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_accept_v1(int32_t listener, uint8_t *output_peer,
                                       int32_t *output_descriptor) {
  if (output_peer == nullptr || output_descriptor == nullptr) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_descriptor = -1;
  sockaddr_storage storage{};
  socklen_t length = sizeof(storage);
  int descriptor = -1;
  do {
    length = sizeof(storage);
    descriptor =
        accept(listener, reinterpret_cast<sockaddr *>(&storage), &length);
  } while (descriptor < 0 && errno == EINTR);
  if (descriptor < 0) {
    return classifyTransfer(listener, errno);
  }
  // An accepted socket may inherit O_NONBLOCK from the listener on some
  // hosts; the documented contract is a blocking stream.
  if (!prepareDescriptor(descriptor) || !setNonblocking(descriptor, false) ||
      !encodeAddress(reinterpret_cast<sockaddr *>(&storage), output_peer)) {
    const int error = errno;
    closeQuietly(descriptor);
    return classify(error == 0 ? EINVAL : error);
  }
  recordIdentity(descriptor);
  *output_descriptor = descriptor;
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_read_v1(int32_t descriptor, uint8_t *output,
                                     uint64_t capacity,
                                     uint64_t *output_count) {
  if (output_count == nullptr || (capacity != 0 && output == nullptr)) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_count = 0;
  if (capacity == 0) {
    return GTI_TCP_OK_V1;
  }
  const size_t request =
      capacity > uint64_t(0x7fffffff) ? size_t(0x7fffffff) : size_t(capacity);
  ssize_t count = -1;
  do {
    count = recv(descriptor, output, request, 0);
  } while (count < 0 && errno == EINTR);
  if (count < 0) {
    return classifyTransfer(descriptor, errno);
  }
  *output_count = uint64_t(count);
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_write_v1(int32_t descriptor, const uint8_t *input,
                                      uint64_t length, uint64_t *output_count) {
  if (output_count == nullptr || (length != 0 && input == nullptr)) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_count = 0;
  if (length == 0) {
    return GTI_TCP_OK_V1;
  }
  const size_t request =
      length > uint64_t(0x7fffffff) ? size_t(0x7fffffff) : size_t(length);
#ifdef MSG_NOSIGNAL
  const int flags = MSG_NOSIGNAL;
#else
  const int flags = 0;
#endif
  ssize_t count = -1;
  do {
    count = send(descriptor, input, request, flags);
  } while (count < 0 && errno == EINTR);
  if (count < 0) {
    return classifyTransfer(descriptor, errno);
  }
  *output_count = uint64_t(count);
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_shutdown_v1(int32_t descriptor, uint32_t how) {
  int native = 0;
  switch (how) {
  case 0:
    native = SHUT_RD;
    break;
  case 1:
    native = SHUT_WR;
    break;
  case 2:
    native = SHUT_RDWR;
    break;
  default:
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  return shutdown(descriptor, native) == 0 ? gti_tcp_status_v1(GTI_TCP_OK_V1)
                                           : classify(errno);
}

gti_tcp_status_v1 gti_rt_tcp_close_v1(int32_t descriptor) {
  if (descriptor < 0) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  // Forget the identity before the number can be reused by another socket.
  forgetIdentity(descriptor);
  // POSIX leaves the descriptor state unspecified after EINTR; never retry,
  // since another thread may already have reused the number.
  if (close(descriptor) == 0 || errno == EINTR) {
    return GTI_TCP_OK_V1;
  }
  return classify(errno);
}

gti_tcp_status_v1 gti_rt_tcp_local_address_v1(int32_t descriptor,
                                              uint8_t *output) {
  if (output == nullptr) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  sockaddr_storage storage{};
  socklen_t length = sizeof(storage);
  if (getsockname(descriptor, reinterpret_cast<sockaddr *>(&storage),
                  &length) != 0) {
    return classify(errno);
  }
  return encodeAddress(reinterpret_cast<sockaddr *>(&storage), output)
             ? gti_tcp_status_v1(GTI_TCP_OK_V1)
             : gti_tcp_status_v1(GTI_TCP_UNSUPPORTED_V1);
}

gti_tcp_status_v1 gti_rt_tcp_peer_address_v1(int32_t descriptor,
                                             uint8_t *output) {
  if (output == nullptr) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  sockaddr_storage storage{};
  socklen_t length = sizeof(storage);
  if (getpeername(descriptor, reinterpret_cast<sockaddr *>(&storage),
                  &length) != 0) {
    return classify(errno);
  }
  return encodeAddress(reinterpret_cast<sockaddr *>(&storage), output)
             ? gti_tcp_status_v1(GTI_TCP_OK_V1)
             : gti_tcp_status_v1(GTI_TCP_UNSUPPORTED_V1);
}

gti_tcp_status_v1 gti_rt_tcp_set_option_v1(int32_t descriptor,
                                           gti_tcp_option_v1 option,
                                           int64_t value) {
  switch (option) {
  case GTI_TCP_OPTION_NONBLOCKING_V1:
    if (value != 0 && value != 1) {
      return GTI_TCP_INVALID_ARGUMENT_V1;
    }
    return setNonblocking(descriptor, value == 1)
               ? gti_tcp_status_v1(GTI_TCP_OK_V1)
               : classify(errno);
  case GTI_TCP_OPTION_NODELAY_V1:
  case GTI_TCP_OPTION_KEEPALIVE_V1: {
    if (value != 0 && value != 1) {
      return GTI_TCP_INVALID_ARGUMENT_V1;
    }
    int enabled = int(value);
    const int level =
        option == GTI_TCP_OPTION_NODELAY_V1 ? IPPROTO_TCP : SOL_SOCKET;
    const int name =
        option == GTI_TCP_OPTION_NODELAY_V1 ? TCP_NODELAY : SO_KEEPALIVE;
    return setsockopt(descriptor, level, name, &enabled, sizeof(enabled)) == 0
               ? gti_tcp_status_v1(GTI_TCP_OK_V1)
               : classify(errno);
  }
  case GTI_TCP_OPTION_READ_TIMEOUT_MS_V1:
  case GTI_TCP_OPTION_WRITE_TIMEOUT_MS_V1: {
    if (value < 0) {
      return GTI_TCP_INVALID_ARGUMENT_V1;
    }
    timeval timeout{};
    timeout.tv_sec = time_t(value / 1000);
    timeout.tv_usec = suseconds_t((value % 1000) * 1000);
    const int name =
        option == GTI_TCP_OPTION_READ_TIMEOUT_MS_V1 ? SO_RCVTIMEO : SO_SNDTIMEO;
    return setsockopt(descriptor, SOL_SOCKET, name, &timeout,
                      sizeof(timeout)) == 0
               ? gti_tcp_status_v1(GTI_TCP_OK_V1)
               : classify(errno);
  }
  default:
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
}

gti_tcp_status_v1 gti_rt_tcp_wait_v1(int32_t descriptor,
                                     gti_tcp_interest_v1 interest,
                                     int64_t timeout_ms,
                                     uint32_t *output_ready) {
  if (output_ready == nullptr || interest == 0 ||
      (interest &
       ~uint32_t(GTI_TCP_INTEREST_READ_V1 | GTI_TCP_INTEREST_WRITE_V1)) != 0) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_ready = 0;
  short events = 0;
  if ((interest & GTI_TCP_INTEREST_READ_V1) != 0) {
    events |= POLLIN;
  }
  if ((interest & GTI_TCP_INTEREST_WRITE_V1) != 0) {
    events |= POLLOUT;
  }
  short revents = 0;
  const int result = pollOnce(descriptor, events, timeout_ms, revents);
  if (result < 0) {
    return classify(errno);
  }
  if (result == 0) {
    return GTI_TCP_TIMED_OUT_V1;
  }
  if ((revents & POLLNVAL) != 0) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  uint32_t ready = 0;
  if ((revents & (POLLERR | POLLHUP)) != 0) {
    ready = interest;
  }
  if ((revents & POLLIN) != 0) {
    ready |= GTI_TCP_INTEREST_READ_V1;
  }
  if ((revents & POLLOUT) != 0) {
    ready |= GTI_TCP_INTEREST_WRITE_V1;
  }
  *output_ready = ready & interest;
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_resolve_v1(gti_c_string_view host, uint32_t port,
                                        uint32_t family, uint8_t *output,
                                        uint64_t capacity,
                                        uint64_t *output_count) {
  if (output_count == nullptr || (capacity != 0 && output == nullptr) ||
      port > 65535 || (family != 0 && family != 4 && family != 6) ||
      host.length == 0 || host.data == nullptr) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_count = 0;
  const std::string name(host.data, size_t(host.length));
  if (name.find('\0') != std::string::npos) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  hints.ai_family =
      family == 4 ? AF_INET : (family == 6 ? AF_INET6 : AF_UNSPEC);
  hints.ai_flags = AI_ADDRCONFIG;
  addrinfo *results = nullptr;
  const int status = getaddrinfo(name.c_str(), nullptr, &hints, &results);
  if (status != 0) {
    switch (status) {
    case EAI_NONAME:
#if defined(EAI_NODATA) && EAI_NODATA != EAI_NONAME
    case EAI_NODATA:
#endif
      return GTI_TCP_NAME_NOT_FOUND_V1;
    case EAI_MEMORY:
      return GTI_TCP_RESOURCE_EXHAUSTED_V1;
    case EAI_FAMILY:
      return GTI_TCP_UNSUPPORTED_V1;
    case EAI_SYSTEM:
      return classify(errno);
    default:
      return GTI_TCP_NAME_RESOLUTION_FAILED_V1;
    }
  }
  uint64_t written = 0;
  for (addrinfo *entry = results; entry != nullptr && written < capacity;
       entry = entry->ai_next) {
    if (entry->ai_addr == nullptr) {
      continue;
    }
    uint8_t *record = output + written * GTI_TCP_ADDRESS_SIZE_V1;
    if (!encodeAddress(entry->ai_addr, record)) {
      continue;
    }
    record[2] = uint8_t(port >> 8);
    record[3] = uint8_t(port);
    ++written;
  }
  freeaddrinfo(results);
  *output_count = written;
  return written == 0 ? gti_tcp_status_v1(GTI_TCP_NAME_NOT_FOUND_V1)
                      : gti_tcp_status_v1(GTI_TCP_OK_V1);
}

gti_tcp_status_v1 gti_rt_tcp_identity_v1(int32_t descriptor,
                                         uint64_t *output_identity) {
  if (output_identity == nullptr) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_identity = 0;
  const std::lock_guard<std::mutex> guard(identityMutex);
  const auto found = identities().find(descriptor);
  if (found == identities().end()) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_identity = found->second.identity;
  return GTI_TCP_OK_V1;
}

gti_tcp_status_v1 gti_rt_tcp_poll_v1(const int32_t *descriptors,
                                     const uint32_t *interests,
                                     const uint64_t *entryIdentities,
                                     uint32_t *ready, uint64_t count,
                                     int64_t timeout_ms,
                                     uint64_t *output_ready_count) {
  if (output_ready_count == nullptr ||
      (count != 0 && (descriptors == nullptr || interests == nullptr ||
                      entryIdentities == nullptr || ready == nullptr)) ||
      count > uint64_t(0x7fffffff)) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_ready_count = 0;
  const uint32_t allInterest =
      uint32_t(GTI_TCP_INTEREST_READ_V1 | GTI_TCP_INTEREST_WRITE_V1);
  std::vector<pollfd> entries(static_cast<size_t>(count));
  {
    const std::lock_guard<std::mutex> guard(identityMutex);
    for (uint64_t index = 0; index < count; ++index) {
      ready[index] = 0;
      if ((interests[index] & ~allInterest) != 0) {
        return GTI_TCP_INVALID_ARGUMENT_V1;
      }
      // A stale entry is excluded from the host wait: poll ignores a
      // negative descriptor.
      entries[index].fd =
          currentIdentity(descriptors[index], entryIdentities[index])
              ? descriptors[index]
              : -1;
      entries[index].events = 0;
      if ((interests[index] & GTI_TCP_INTEREST_READ_V1) != 0) {
        entries[index].events |= POLLIN;
      }
      if ((interests[index] & GTI_TCP_INTEREST_WRITE_V1) != 0) {
        entries[index].events |= POLLOUT;
      }
    }
  }
  timeval start{};
  gettimeofday(&start, nullptr);
  int result = 0;
  for (;;) {
    int wait = -1;
    if (timeout_ms >= 0) {
      timeval now{};
      gettimeofday(&now, nullptr);
      const int64_t elapsed =
          (int64_t(now.tv_sec) - int64_t(start.tv_sec)) * 1000 +
          (int64_t(now.tv_usec) - int64_t(start.tv_usec)) / 1000;
      const int64_t remaining = timeout_ms - elapsed;
      wait = remaining <= 0
                 ? 0
                 : (remaining > 0x7fffffff ? 0x7fffffff : int(remaining));
    }
    for (auto &entry : entries) {
      entry.revents = 0;
    }
    result = poll(entries.data(), nfds_t(entries.size()), wait);
    if (result < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (result < 0) {
    return classify(errno);
  }
  uint64_t readyCount = 0;
  const std::lock_guard<std::mutex> guard(identityMutex);
  for (uint64_t index = 0; index < count; ++index) {
    // The descriptor may have been closed, or closed and reused, during the
    // wait: only an entry whose identity still matches reports readiness.
    if (entries[index].fd < 0 ||
        !currentIdentity(descriptors[index], entryIdentities[index])) {
      ready[index] = GTI_TCP_READY_STALE_V1;
      continue;
    }
    const short revents = entries[index].revents;
    if ((revents & POLLNVAL) != 0) {
      ready[index] = GTI_TCP_READY_STALE_V1;
      continue;
    }
    uint32_t bits = 0;
    if ((revents & POLLIN) != 0) {
      bits |= GTI_TCP_INTEREST_READ_V1;
    }
    if ((revents & POLLOUT) != 0) {
      bits |= GTI_TCP_INTEREST_WRITE_V1;
    }
    bits &= interests[index];
    if ((revents & POLLHUP) != 0) {
      bits |= GTI_TCP_READY_HANGUP_V1;
    }
    if ((revents & POLLERR) != 0) {
      bits |= GTI_TCP_READY_ERROR_V1;
    }
    ready[index] = bits;
    if (bits != 0) {
      ++readyCount;
    }
  }
  *output_ready_count = readyCount;
  return GTI_TCP_OK_V1;
}

} // extern "C"

namespace {

// A reactor's host queue and what other threads post to it. A poster may
// still hold it after the reactor's thread has ended.
struct Mailbox {
  int host = -1;
#if defined(__linux__)
  int event = -1;
#endif
  std::mutex mutex;
  // The finished watches' tokens and signals. mutex guards them and blocked;
  // any lets the reactor skip the lock.
  std::vector<std::pair<uint64_t, uint64_t>> posted;
  std::atomic<bool> any{false};
  // Whether the reactor is in, or entering, a host wait that a post must end.
  bool blocked = false;

  Mailbox() = default;
  Mailbox(const Mailbox &) = delete;
  Mailbox &operator=(const Mailbox &) = delete;
  ~Mailbox() {
#if defined(__linux__)
    if (event >= 0) {
      close(event);
    }
#endif
    if (host >= 0) {
      close(host);
    }
  }

  // Lets wake end a host wait. Returns 0 or errno.
  int enableWake() {
#if defined(__linux__)
    if (event < 0) {
      event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
      if (event < 0) {
        return errno;
      }
      epoll_event change{};
      change.events = uint32_t(EPOLLIN) | uint32_t(EPOLLET);
      change.data.u64 = ~uint64_t(0);
      if (epoll_ctl(host, EPOLL_CTL_ADD, event, &change) != 0) {
        const int error = errno;
        close(event);
        event = -1;
        return error;
      }
    }
    return 0;
#else
    struct kevent change;
    EV_SET(&change, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    while (kevent(host, &change, 1, nullptr, 0, nullptr) != 0) {
      if (errno != EINTR) {
        return errno;
      }
    }
    return 0;
#endif
  }

  void post(uint64_t token, uint64_t signal) {
    bool asleep = false;
    {
      const std::lock_guard<std::mutex> guard(mutex);
      posted.emplace_back(token, signal);
      any.store(true, std::memory_order_release);
      asleep = blocked;
      blocked = false;
    }
    if (asleep) {
      wake();
    }
  }

private:
  void wake() {
#if defined(__linux__)
    // Each write is a new edge, so the counter is never read.
    const uint64_t one = 1;
    while (write(event, &one, sizeof(one)) < 0 && errno == EINTR) {
    }
#else
    struct kevent change;
    EV_SET(&change, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    while (kevent(host, &change, 1, nullptr, 0, nullptr) != 0 &&
           errno == EINTR) {
    }
#endif
  }
};

// Signals that have not ended.
struct Signal {
  bool posted = false;
  std::shared_ptr<Mailbox> watcher;
  uint64_t token = 0;
};
gti::runtime::detail::ProcessLifetime<std::mutex> signalMutexStorage;
std::mutex &signalMutex = signalMutexStorage.value;
std::unordered_map<uint64_t, Signal> &signals() {
  // Never destroyed: a thread may post while the process exits.
  static auto *table = new std::unordered_map<uint64_t, Signal>();
  return *table;
}
uint64_t nextSignal = 1;

void dropSignal(uint64_t signal) {
  const std::lock_guard<std::mutex> guard(signalMutex);
  signals().erase(signal);
}

// One thread's std.async readiness wait; see gti_rt_tcp_reactor_watch_v1.
class Reactor {
public:
  Reactor() = default;
  Reactor(const Reactor &) = delete;
  Reactor &operator=(const Reactor &) = delete;

  gti_tcp_status_v1 watch(int32_t descriptor, uint64_t identity,
                          uint32_t interest, uint64_t token) {
    if (interest == 0 || (interest & ~allDirections) != 0 || !claim(token)) {
      return GTI_TCP_INVALID_ARGUMENT_V1;
    }
    takeClosed();
    if (descriptor < 0) {
      finish(token);
      return GTI_TCP_OK_V1;
    }
    if (size_t(descriptor) >= sockets.size()) {
      sockets.resize(size_t(descriptor) + 1);
    }
    if (sockets[descriptor].identity != identity) {
      if (identity < sockets[descriptor].identity) {
        // Identities grow, so the descriptor already has a newer owner.
        finish(token);
        return GTI_TCP_OK_V1;
      }
      finishAll(descriptor);
      sockets[descriptor].identity = identity;
    }
    Socket &socket = sockets[descriptor];
    const uint32_t missing = interest & ~socket.registered;
    if (missing != 0) {
      if (socket.registered == 0 && !tellOnClose(descriptor, identity)) {
        socket = Socket{};
        finish(token);
        return GTI_TCP_OK_V1;
      }
      const int error = registerWithHost(descriptor, socket, missing);
      if (error == EBADF || error == ENOENT) {
        // Closed by another thread since the check above.
        finish(token);
        return GTI_TCP_OK_V1;
      }
      if (error != 0) {
        return classify(error);
      }
      socket.registered |= missing;
    } else if ((socket.unclaimed & interest) != 0) {
      // Readiness reported since the last watch may have come after the
      // operation that would have blocked: let the caller try again.
      socket.unclaimed &= ~interest;
      finish(token);
      return GTI_TCP_OK_V1;
    }
    link(descriptor, interest, token);
    return GTI_TCP_OK_V1;
  }

  gti_tcp_status_v1 watchSignal(uint64_t signal, uint64_t token) {
    if (!claim(token)) {
      return GTI_TCP_INVALID_ARGUMENT_V1;
    }
    if (!wakeEnabled) {
      int error = openHost();
      if (error == 0) {
        error = mailbox->enableWake();
      }
      if (error != 0) {
        return classify(error);
      }
      wakeEnabled = true;
    }
    {
      const std::lock_guard<std::mutex> guard(signalMutex);
      const auto found = signals().find(signal);
      if (found != signals().end() && !found->second.posted) {
        found->second.watcher = mailbox;
        found->second.token = token;
        watches[token] = Watch{};
        watches[token].state = State::Waiting;
        watches[token].signal = signal;
        return GTI_TCP_OK_V1;
      }
      if (found != signals().end()) {
        signals().erase(found);
      }
    }
    finish(token);
    return GTI_TCP_OK_V1;
  }

  void cancel(uint64_t token) {
    if (token >= watches.size()) {
      return;
    }
    if (watches[token].state == State::Waiting) {
      if (watches[token].signal != 0) {
        dropSignal(watches[token].signal);
      } else {
        unlink(token);
      }
    }
    // An entry left in finished is skipped: its watch is no longer Finished.
    watches[token].state = State::Idle;
  }

  gti_tcp_status_v1 wait(int64_t timeoutNs, uint64_t *tokens, uint64_t capacity,
                         uint64_t &count) {
    takeClosed();
    takePosted();
    int64_t allowed = finished.empty() ? timeoutNs : 0;
    const bool wakeable = wakeEnabled && allowed != 0;
    if (wakeable && !block()) {
      allowed = 0;
    }
    const int error = waitOnHost(allowed);
    if (wakeable) {
      const std::lock_guard<std::mutex> guard(mailbox->mutex);
      mailbox->blocked = false;
    }
    if (error != 0) {
      return classify(error);
    }
    takeClosed();
    takePosted();
    while (next < finished.size() && count < capacity) {
      const uint64_t token = finished[next++];
      if (watches[token].state == State::Finished) {
        watches[token].state = State::Idle;
        tokens[count++] = token;
      }
    }
    if (next == finished.size()) {
      finished.clear();
      next = 0;
    }
    return GTI_TCP_OK_V1;
  }

private:
  static constexpr uint64_t none = ~uint64_t(0);
  static constexpr uint64_t maximumTokens = uint64_t(1) << 31;
  static constexpr int hostEvents = 256;
  static constexpr uint32_t readDirection = GTI_TCP_INTEREST_READ_V1;
  static constexpr uint32_t writeDirection = GTI_TCP_INTEREST_WRITE_V1;
  static constexpr uint32_t allDirections = readDirection | writeDirection;

  enum class State : uint8_t { Idle, Waiting, Finished };

  struct Watch {
    State state = State::Idle;
    uint32_t interest = 0;
    int32_t descriptor = -1;
    uint64_t previous = none;
    uint64_t following = none;
    // The signal watched, or 0 for a descriptor.
    uint64_t signal = 0;
  };

  // Indexed by descriptor number, which the host keeps small.
  struct Socket {
    uint64_t identity = 0;
    uint32_t registered = 0;
    // Directions reported ready while nothing watched them.
    uint32_t unclaimed = 0;
    uint64_t first = none;
    uint64_t last = none;
  };

  std::shared_ptr<Mailbox> mailbox = std::make_shared<Mailbox>();
  bool wakeEnabled = false;
  std::shared_ptr<ClosedDescriptors> closed =
      std::make_shared<ClosedDescriptors>();
  std::vector<Watch> watches;
  std::vector<Socket> sockets;
  std::vector<uint64_t> finished;
  size_t next = 0;

  // What the host returns with an event. The identity's low half tells a
  // closed socket's late event from one for the descriptor's new owner.
  static uint64_t hostTag(int32_t descriptor, uint64_t identity) {
    return (identity << 32) | uint32_t(descriptor);
  }

  // Makes room for a watch; false if the token cannot name a new one.
  bool claim(uint64_t token) {
    if (token >= maximumTokens) {
      return false;
    }
    if (token >= watches.size()) {
      watches.resize(static_cast<size_t>(token) + 1);
    }
    return watches[token].state != State::Waiting;
  }

  // Finishes the watches other threads have posted. A watch cancelled, or
  // its token used again, since the post no longer has that signal.
  void takePosted() {
    if (!mailbox->any.load(std::memory_order_acquire)) {
      return;
    }
    std::vector<std::pair<uint64_t, uint64_t>> posted;
    {
      const std::lock_guard<std::mutex> guard(mailbox->mutex);
      posted.swap(mailbox->posted);
      mailbox->any.store(false, std::memory_order_relaxed);
    }
    for (const auto &[token, signal] : posted) {
      if (watches[token].state == State::Waiting &&
          watches[token].signal == signal) {
        finish(token);
      }
    }
  }

  // Asks posters to end the coming host wait; false if one already posted.
  bool block() {
    const std::lock_guard<std::mutex> guard(mailbox->mutex);
    mailbox->blocked = mailbox->posted.empty();
    return mailbox->blocked;
  }

  void link(int32_t descriptor, uint32_t interest, uint64_t token) {
    Socket &socket = sockets[descriptor];
    watches[token] =
        Watch{State::Waiting, interest, descriptor, socket.last, none, 0};
    if (socket.last == none) {
      socket.first = token;
    } else {
      watches[socket.last].following = token;
    }
    socket.last = token;
  }

  void unlink(uint64_t token) {
    const Watch &watch = watches[token];
    Socket &socket = sockets[watch.descriptor];
    if (watch.previous == none) {
      socket.first = watch.following;
    } else {
      watches[watch.previous].following = watch.following;
    }
    if (watch.following == none) {
      socket.last = watch.previous;
    } else {
      watches[watch.following].previous = watch.previous;
    }
  }

  void finish(uint64_t token) {
    watches[token].state = State::Finished;
    finished.push_back(token);
  }

  // Finishes every watch of a descriptor that has closed and forgets it.
  void finishAll(int32_t descriptor) {
    for (uint64_t token = sockets[descriptor].first; token != none;
         token = watches[token].following) {
      finish(token);
    }
    sockets[descriptor] = Socket{};
  }

  // Asks to be told when the descriptor closes; false if it already has.
  bool tellOnClose(int32_t descriptor, uint64_t identity) {
    const std::lock_guard<std::mutex> guard(identityMutex);
    if (!currentIdentity(descriptor, identity)) {
      return false;
    }
    auto &watchers = identities()[descriptor].watchers;
    for (const auto &watcher : watchers) {
      if (watcher == closed) {
        return true;
      }
    }
    watchers.push_back(closed);
    return true;
  }

  void takeClosed() {
    if (!closed->any.load(std::memory_order_acquire)) {
      return;
    }
    std::vector<std::pair<int32_t, uint64_t>> entries;
    {
      const std::lock_guard<std::mutex> guard(identityMutex);
      entries.swap(closed->entries);
      closed->any.store(false, std::memory_order_relaxed);
    }
    for (const auto &[descriptor, identity] : entries) {
      if (size_t(descriptor) < sockets.size() &&
          sockets[descriptor].identity == identity) {
        finishAll(descriptor);
      }
    }
  }

  void reportReady(uint64_t tag, uint32_t directions) {
    const int32_t descriptor = int32_t(uint32_t(tag));
    if (size_t(descriptor) >= sockets.size() ||
        hostTag(descriptor, sockets[descriptor].identity) != tag) {
      return;
    }
    directions &= sockets[descriptor].registered;
    uint32_t claimed = 0;
    for (uint64_t token = sockets[descriptor].first; token != none;) {
      const uint64_t following = watches[token].following;
      if ((watches[token].interest & directions) != 0) {
        claimed |= watches[token].interest;
        unlink(token);
        finish(token);
      }
      token = following;
    }
    sockets[descriptor].unclaimed |= directions & ~claimed;
  }

  static timespec hostTimeout(std::chrono::nanoseconds remaining) {
    timespec result{};
    result.tv_sec = time_t(remaining.count() / 1000000000);
    result.tv_nsec = long(remaining.count() % 1000000000);
    return result;
  }

  // Registers more directions with the host, which reports at once any that
  // are already ready. Returns 0 or errno.
  int registerWithHost(int32_t descriptor, const Socket &socket,
                       uint32_t directions) {
    if (const int error = openHost(); error != 0) {
      return error;
    }
    const int host = mailbox->host;
    const uint64_t tag = hostTag(descriptor, socket.identity);
#if defined(__linux__)
    const uint32_t wanted = socket.registered | directions;
    epoll_event event{};
    event.events = uint32_t(EPOLLET) | uint32_t(EPOLLRDHUP);
    if ((wanted & readDirection) != 0) {
      event.events |= uint32_t(EPOLLIN);
    }
    if ((wanted & writeDirection) != 0) {
      event.events |= uint32_t(EPOLLOUT);
    }
    event.data.u64 = tag;
    const int operation =
        socket.registered == 0 ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
    return epoll_ctl(host, operation, descriptor, &event) == 0 ? 0 : errno;
#else
    struct kevent changes[2];
    int count = 0;
    for (const auto &[direction, filter] :
         {std::pair{readDirection, EVFILT_READ},
          std::pair{writeDirection, EVFILT_WRITE}}) {
      if ((directions & direction) != 0) {
        EV_SET(&changes[count], uintptr_t(descriptor), filter,
               EV_ADD | EV_CLEAR, 0, 0,
               reinterpret_cast<void *>(uintptr_t(tag)));
        ++count;
      }
    }
    while (kevent(host, changes, count, nullptr, 0, nullptr) != 0) {
      // Interrupted changes have been applied; applying them again is
      // harmless.
      if (errno != EINTR) {
        return errno;
      }
    }
    return 0;
#endif
  }

  int openHost() {
    int &host = mailbox->host;
    if (host >= 0) {
      return 0;
    }
#if defined(__linux__)
    host = epoll_create1(EPOLL_CLOEXEC);
    return host >= 0 ? 0 : errno;
#else
    host = kqueue();
    if (host < 0) {
      return errno;
    }
    if (fcntl(host, F_SETFD, FD_CLOEXEC) != 0) {
      const int error = errno;
      close(host);
      host = -1;
      return error;
    }
    return 0;
#endif
  }

  // Waits once for host events. Returns 0 or errno.
  int waitOnHost(int64_t timeoutNs) {
    using clock = std::chrono::steady_clock;
    if (const int error = openHost(); error != 0) {
      return error;
    }
    const int host = mailbox->host;
    // Longer waits return early, with nothing finished.
    constexpr int64_t longest = int64_t(86400) * 1000000000;
    const bool bounded = timeoutNs >= 0;
    const std::chrono::nanoseconds total(timeoutNs > longest ? longest
                                                             : timeoutNs);
    const clock::time_point start =
        total.count() > 0 ? clock::now() : clock::time_point();
    std::chrono::nanoseconds remaining = total;
    for (;;) {
#if defined(__linux__)
      epoll_event events[hostEvents];
      const int wait =
          bounded ? int((remaining.count() + 999999) / 1000000) : -1;
      const int count = epoll_wait(host, events, hostEvents, wait);
#else
      struct kevent events[hostEvents];
      const timespec wait =
          hostTimeout(bounded ? remaining : std::chrono::nanoseconds(0));
      const int count = kevent(host, nullptr, 0, events, hostEvents,
                               bounded ? &wait : nullptr);
#endif
      if (count < 0) {
        if (errno != EINTR) {
          return errno;
        }
        if (total.count() > 0) {
          remaining =
              total - std::chrono::duration_cast<std::chrono::nanoseconds>(
                          clock::now() - start);
          if (remaining.count() < 0) {
            remaining = std::chrono::nanoseconds(0);
          }
        }
        continue;
      }
      for (int index = 0; index < count; ++index) {
#if defined(__linux__)
        const uint32_t bits = events[index].events;
        uint32_t directions = 0;
        if ((bits & uint32_t(EPOLLIN | EPOLLRDHUP)) != 0) {
          directions |= readDirection;
        }
        if ((bits & uint32_t(EPOLLOUT)) != 0) {
          directions |= writeDirection;
        }
        if ((bits & uint32_t(EPOLLHUP | EPOLLERR)) != 0) {
          directions |= allDirections;
        }
        reportReady(events[index].data.u64, directions);
#else
        if (events[index].filter == EVFILT_USER) {
          continue;
        }
        reportReady(uint64_t(reinterpret_cast<uintptr_t>(events[index].udata)),
                    events[index].filter == EVFILT_WRITE ? writeDirection
                                                         : readDirection);
#endif
      }
      return 0;
    }
  }
};

Reactor &threadReactor() {
  thread_local Reactor reactor;
  return reactor;
}

} // namespace

extern "C" {

gti_tcp_status_v1 gti_rt_tcp_reactor_watch_v1(int32_t descriptor,
                                              uint64_t identity,
                                              uint32_t interest,
                                              uint64_t token) {
  return threadReactor().watch(descriptor, identity, interest, token);
}

void gti_rt_tcp_reactor_cancel_v1(uint64_t token) {
  threadReactor().cancel(token);
}

gti_tcp_status_v1 gti_rt_tcp_reactor_wait_v1(int64_t timeout_ns,
                                             uint64_t *tokens,
                                             uint64_t capacity,
                                             uint64_t *output_count) {
  if (output_count == nullptr || tokens == nullptr || capacity == 0) {
    return GTI_TCP_INVALID_ARGUMENT_V1;
  }
  *output_count = 0;
  return threadReactor().wait(timeout_ns, tokens, capacity, *output_count);
}

uint64_t gti_rt_tcp_reactor_signal_create_v1(void) {
  const std::lock_guard<std::mutex> guard(signalMutex);
  const uint64_t signal = nextSignal++;
  signals().emplace(signal, Signal{});
  return signal;
}

void gti_rt_tcp_reactor_signal_post_v1(uint64_t signal) {
  std::shared_ptr<Mailbox> watcher;
  uint64_t token = 0;
  {
    const std::lock_guard<std::mutex> guard(signalMutex);
    const auto found = signals().find(signal);
    if (found == signals().end()) {
      return;
    }
    if (found->second.watcher == nullptr) {
      found->second.posted = true;
      return;
    }
    watcher = std::move(found->second.watcher);
    token = found->second.token;
    signals().erase(found);
  }
  watcher->post(token, signal);
}

void gti_rt_tcp_reactor_signal_drop_v1(uint64_t signal) { dropSignal(signal); }

gti_tcp_status_v1 gti_rt_tcp_reactor_signal_watch_v1(uint64_t signal,
                                                     uint64_t token) {
  return threadReactor().watchSignal(signal, token);
}

} // extern "C"

#endif
