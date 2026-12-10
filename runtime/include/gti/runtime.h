#pragma once

#include "gti/c_abi.h"
#include "gti/charconv.h"
#include "gti/chrono.h"
#include "gti/cthread.h"
#include "gti/environment.h"
#include "gti/filesystem.h"
#include "gti/http.h"
#include "gti/math.h"
#include "gti/memory.h"
#include "gti/random.h"
#include "gti/runtime_execution.h"
#include "gti/runtime_failure.h"
#include "gti/tcp.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// IO
typedef uint32_t gti_file_open_mode_v1;
enum {
  GTI_FILE_OPEN_READ_V1 = 0,
  GTI_FILE_OPEN_WRITE_V1 = 1,
  GTI_FILE_OPEN_APPEND_V1 = 2,
  GTI_FILE_OPEN_READ_WRITE_V1 = 3,
  GTI_FILE_OPEN_READ_WRITE_TRUNCATE_V1 = 4,
  GTI_FILE_OPEN_READ_APPEND_V1 = 5,
  GTI_FILE_OPEN_WRITE_EXCLUSIVE_V1 = 6,
  GTI_FILE_OPEN_READ_WRITE_EXCLUSIVE_V1 = 7,
};

typedef uint32_t gti_file_seek_origin_v1;
enum {
  GTI_FILE_SEEK_BEGIN_V1 = 0,
  GTI_FILE_SEEK_CURRENT_V1 = 1,
  GTI_FILE_SEEK_END_V1 = 2,
};

int32_t gti_rt_write_stdout(gti_c_string_view value);
int32_t gti_rt_write_stdout_byte(uint8_t value);
int64_t gti_rt_write_stdout_bytes_v1(gti_c_string_view value);
int64_t gti_rt_write_stderr_bytes_v1(gti_c_string_view value);
int32_t gti_rt_flush_stdout_v1(void);
int32_t gti_rt_flush_stderr_v1(void);
int32_t gti_rt_read_stdin_byte(void);
int64_t gti_rt_read_stdin_bytes_v1(uint8_t *output, uint64_t capacity);
int64_t gti_rt_open_file_read(gti_c_string_view path);
int64_t gti_rt_open_file_v1(gti_c_string_view path, gti_file_open_mode_v1 mode);
int32_t gti_rt_read_file_byte(int64_t descriptor);
int64_t gti_rt_read_file_v1(int64_t descriptor, uint8_t *output,
                            uint64_t capacity);
int64_t gti_rt_write_file_v1(int64_t descriptor, gti_c_string_view value);
// One descriptor transfer, with EINTR retried. For a valid descriptor number,
// zero length returns zero without probing the handle; otherwise success is
// the exact prefix transferred and failure is -1.
int64_t gti_rt_write_file_some_v1(int64_t descriptor, const uint8_t *input,
                                  uint64_t length);
// One serialized stdio submission. Empty input returns zero; otherwise success
// is the accepted prefix and failure is -1. Flush reports later errors.
int64_t gti_rt_write_stdout_some_v1(const uint8_t *input, uint64_t length);
int64_t gti_rt_write_stderr_some_v1(const uint8_t *input, uint64_t length);
int64_t gti_rt_seek_file_v1(int64_t descriptor, int64_t offset,
                            gti_file_seek_origin_v1 origin);
int32_t gti_rt_close_file(int64_t descriptor);

// Host process execution used by GTI-authored package build programs. The
// counted payload is one or more NUL-terminated argv elements, including a
// non-empty executable at index zero. The child inherits the caller's working
// directory, environment, and standard streams. Windows support is deferred
// with the rest of package build-script execution.
int32_t gti_rt_run_process_v1(gti_c_string_view arguments);

// Public <std/process> transport. The result is one GTI_PROCESS_* error. On
// success, termination_kind is GTI_PROCESS_TERMINATION_EXITED with an ordinary
// exit code or GTI_PROCESS_TERMINATION_SIGNALED with a signal number. The
// native code is zero on success and carries errno-style detail on a host
// failure; it is intentionally not part of the public GTI error vocabulary.
typedef uint32_t gti_process_error_v1;
enum {
  GTI_PROCESS_OK_V1 = 0,
  GTI_PROCESS_INVALID_ARGUMENT_V1 = 1,
  GTI_PROCESS_UNSUPPORTED_V1 = 2,
  GTI_PROCESS_SPAWN_FAILED_V1 = 3,
  GTI_PROCESS_EXECUTE_FAILED_V1 = 4,
  GTI_PROCESS_WAIT_FAILED_V1 = 5,
  // The calling thread's stop descriptor (gti/tcp.h) was signalled while the
  // child ran; the child was killed and reaped.
  GTI_PROCESS_CANCELLED_V1 = 6,
};

typedef uint32_t gti_process_termination_kind_v1;
enum {
  GTI_PROCESS_TERMINATION_EXITED_V1 = 0,
  GTI_PROCESS_TERMINATION_SIGNALED_V1 = 1,
};

// Replaces the current process by exact path, inheriting the environment.
// Success never returns. Failure returns an error and snapshots errno in
// native_code (zero for invalid transport or unsupported platform). Argument
// bytes are borrowed only for this call and argv[0] is the executable path.
gti_process_error_v1 gti_rt_process_exec_v1(gti_c_string_view arguments,
                                            int32_t *native_code);

gti_process_error_v1 gti_rt_process_run_v1(gti_c_string_view arguments,
                                           int32_t *termination_kind,
                                           int32_t *termination_value,
                                           int32_t *native_code);

// Bounded captured execution. Exact argv, inherited environment, optional cwd,
// stdin /dev/null. timeout_ms: 1..86400000; combined stdout/stderr limit:
// 1..67108864 bytes. Child groups are killed/reaped on completion and limits.
// Result uniquely owns captured bytes. Info selectors: 0 termination kind
// (0 exited, 1 signaled), 1 status, 2 stdout size, 3 stderr size, 4 stop reason
// (0 normal, 1 deadline exceeded, 2 output limit exceeded).
gti_process_error_v1
gti_rt_process_output_v1(gti_c_string_view arguments,
                         gti_c_string_view working_directory,
                         uint64_t timeout_ms, uint64_t output_limit,
                         int64_t *result, int32_t *native_code);
int64_t gti_rt_process_output_info_v1(int64_t result, uint32_t selector);
uint64_t gti_rt_process_output_read_v1(int64_t result, uint32_t stream,
                                       uint64_t offset, uint8_t *output,
                                       uint64_t capacity);
void gti_rt_process_output_destroy_v1(int64_t result);

#ifdef __cplusplus
}
#endif
