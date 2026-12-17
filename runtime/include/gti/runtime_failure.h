#pragma once

#include "gti/c_abi.h"

#include <stdint.h>

#define GTI_FAILURE_ABI_VERSION_V1 UINT32_C(1)
#define GTI_FAILURE_ABI_VERSION_V2 UINT32_C(2)
#define GTI_FAILURE_MESSAGE_CAPACITY_V2 UINT32_C(512)
#define GTI_FAILURE_EXIT_STATUS 70
#define GTI_FAILURE_ARTIFACT_IDENTITY_SIZE UINT32_C(32)

typedef uint16_t gti_failure_code_v1;

enum {
  GTI_FAILURE_CODE_NONE_V1 = 0,
  GTI_FAILURE_CODE_INTEGER_OVERFLOW_V1 = 1,
  GTI_FAILURE_CODE_DIVISION_BY_ZERO_V1 = 2,
  GTI_FAILURE_CODE_MODULO_BY_ZERO_V1 = 3,
  GTI_FAILURE_CODE_NEGATIVE_SHIFT_COUNT_V1 = 4,
  GTI_FAILURE_CODE_SHIFT_COUNT_OUT_OF_RANGE_V1 = 5,
  GTI_FAILURE_CODE_NUMERIC_CONVERSION_OUT_OF_RANGE_V1 = 6,
  GTI_FAILURE_CODE_INDEX_OUT_OF_BOUNDS_V1 = 7,
  GTI_FAILURE_CODE_EMPTY_OWNER_ACCESS_V1 = 8,
  GTI_FAILURE_CODE_INVALID_EXPECTED_ACCESS_V1 = 9,
  GTI_FAILURE_CODE_INVALID_STORAGE_STATE_V1 = 10,
  GTI_FAILURE_CODE_ALLOCATION_FAILURE_V1 = 11,
  GTI_FAILURE_CODE_INFALLIBLE_HOST_OPERATION_FAILED_V1 = 12,
  GTI_FAILURE_CODE_HOSTED_RUNTIME_CONTRACT_FAILURE_V1 = 13,
  /* 14 is reserved for the cleanup-failure emergency envelope. */
  GTI_FAILURE_CODE_KEY_NOT_FOUND_V1 = 15,
  GTI_FAILURE_CODE_INVALID_CONTAINER_ARGUMENT_V1 = 16,
  GTI_FAILURE_CODE_PANIC_V2 = 17,
};

typedef uint16_t gti_failure_detail_v1;

enum {
  GTI_FAILURE_DETAIL_NONE_V1 = 0,
  GTI_FAILURE_DETAIL_ADDITION_V1 = 1,
  GTI_FAILURE_DETAIL_SUBTRACTION_V1 = 2,
  GTI_FAILURE_DETAIL_MULTIPLICATION_V1 = 3,
  GTI_FAILURE_DETAIL_DIVISION_V1 = 4,
  GTI_FAILURE_DETAIL_NEGATION_V1 = 5,
  GTI_FAILURE_DETAIL_INTEGER_DIVISION_V1 = 6,
  GTI_FAILURE_DETAIL_INTEGER_MODULO_V1 = 7,
  GTI_FAILURE_DETAIL_LEFT_SHIFT_V1 = 8,
  GTI_FAILURE_DETAIL_RIGHT_SHIFT_V1 = 9,
  GTI_FAILURE_DETAIL_NUMERIC_CAST_V1 = 10,
  GTI_FAILURE_DETAIL_HOSTED_ARGUMENT_COUNT_V1 = 11,
  GTI_FAILURE_DETAIL_FIXED_ARRAY_V1 = 12,
  GTI_FAILURE_DETAIL_STRING_VIEW_V1 = 13,
  GTI_FAILURE_DETAIL_VECTOR_V1 = 14,
  GTI_FAILURE_DETAIL_STRING_V1 = 15,
  GTI_FAILURE_DETAIL_PRIVATE_STORAGE_V1 = 16,
  GTI_FAILURE_DETAIL_DEREFERENCE_V1 = 17,
  GTI_FAILURE_DETAIL_MEMBER_ACCESS_V1 = 18,
  GTI_FAILURE_DETAIL_VALUE_ON_ERROR_V1 = 19,
  GTI_FAILURE_DETAIL_ERROR_ON_VALUE_V1 = 20,
  GTI_FAILURE_DETAIL_DUPLICATE_CONSTRUCTION_V1 = 21,
  GTI_FAILURE_DETAIL_UNINITIALIZED_ACCESS_V1 = 22,
  GTI_FAILURE_DETAIL_RELOCATION_CAPACITY_V1 = 23,
  GTI_FAILURE_DETAIL_INVALID_RELOCATION_SOURCE_V1 = 24,
  GTI_FAILURE_DETAIL_OCCUPIED_RELOCATION_DESTINATION_V1 = 25,
  GTI_FAILURE_DETAIL_UNIQUE_OWNER_V1 = 26,
  GTI_FAILURE_DETAIL_ELEMENT_CONSTRUCTION_V1 = 27,
  GTI_FAILURE_DETAIL_HOSTED_ARGUMENTS_V1 = 28,
  GTI_FAILURE_DETAIL_STDOUT_WRITE_V1 = 29,
  GTI_FAILURE_DETAIL_AUTOMATIC_JOIN_V1 = 30,
  GTI_FAILURE_DETAIL_NEGATIVE_ARGUMENT_COUNT_V1 = 31,
  GTI_FAILURE_DETAIL_RECURSIVE_THREAD_LOCAL_INITIALIZATION_V1 = 32,
  GTI_FAILURE_DETAIL_MUTEX_LOCK_V1 = 33,
  GTI_FAILURE_DETAIL_KEY_LOOKUP_V1 = 34,
  GTI_FAILURE_DETAIL_CONTAINER_ARGUMENT_V1 = 35,
  GTI_FAILURE_DETAIL_SHARED_OWNER_V1 = 36,
  GTI_FAILURE_DETAIL_EXPLICIT_PANIC_V2 = 37,
  GTI_FAILURE_DETAIL_THREAD_LOCAL_INITIALIZATION_DURING_SHUTDOWN_V2 = 38,
  GTI_FAILURE_DETAIL_THREAD_LOCAL_OUTSIDE_ATTACHED_LIFETIME_V2 = 39,
};

typedef struct gti_failure_record_v1 {
  uint32_t abi_version;
  gti_failure_code_v1 code;
  gti_failure_detail_v1 detail;
  uint32_t site_index;
  uint32_t reserved;
  uint8_t artifact_identity[32];
} gti_failure_record_v1;

/* Version 1 remains byte-for-byte ABI compatible. Version 2 retains a bounded
 * owned message, never a pointer into a value that language cleanup can drop.
 * The artifact/site descriptor protocol remains version 1. */
typedef struct gti_failure_record_v2 {
  uint32_t abi_version;
  gti_failure_code_v1 code;
  gti_failure_detail_v1 detail;
  uint32_t site_index;
  uint32_t reserved;
  uint8_t artifact_identity[32];
  uint32_t message_size;
  uint32_t message_flags;
  uint8_t message[512];
} gti_failure_record_v2;

enum { GTI_FAILURE_MESSAGE_TRUNCATED_V2 = 1 };

typedef struct gti_failure_outcome_descriptor_v1 {
  gti_failure_code_v1 code;
  gti_failure_detail_v1 detail;
  uint32_t reserved;
} gti_failure_outcome_descriptor_v1;

typedef struct gti_failure_site_descriptor_v1 {
  gti_c_string_view logical_source;
  uint64_t line;
  uint64_t start;
  uint64_t end;
  const gti_failure_outcome_descriptor_v1 *outcomes;
  uint32_t outcome_count;
  uint32_t reserved;
} gti_failure_site_descriptor_v1;

typedef struct gti_failure_artifact_descriptor_v1 {
  uint32_t abi_version;
  uint32_t reserved;
  uint8_t artifact_identity[32];
  const gti_failure_site_descriptor_v1 *sites;
  uint32_t site_count;
  uint32_t sites_reserved;
  const uint8_t *canonical_descriptor;
  uint64_t canonical_descriptor_size;
} gti_failure_artifact_descriptor_v1;

typedef struct gti_failure_emergency_v1 {
  uint32_t abi_version;
  uint32_t reserved;
  gti_failure_record_v1 primary;
  gti_failure_record_v1 secondary;
} gti_failure_emergency_v1;

typedef struct gti_failure_emergency_v2 {
  uint32_t abi_version;
  uint32_t reserved;
  gti_failure_record_v2 primary;
  gti_failure_record_v2 secondary;
} gti_failure_emergency_v2;

typedef void (*gti_failure_observer_v1)(const gti_failure_record_v1 *record,
                                        void *context);
typedef void (*gti_failure_observer_v2)(const gti_failure_record_v2 *record,
                                        void *context);

typedef uint32_t gti_failure_report_result_v1;

enum {
  GTI_FAILURE_REPORT_OK_V1 = 0,
  GTI_FAILURE_REPORT_INVALID_ARGUMENT_V1 = 1,
  GTI_FAILURE_REPORT_IO_ERROR_V1 = 2,
};

#if defined(__cplusplus)
#define GTI_FAILURE_NORETURN [[noreturn]]
#elif defined(_MSC_VER)
#define GTI_FAILURE_NORETURN __declspec(noreturn)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define GTI_FAILURE_NORETURN _Noreturn
#else
#define GTI_FAILURE_NORETURN
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Descriptors and every pointer they contain are immutable and pinned for the
 * complete call. A nonzero record uses a one-based site_index and must match
 * the artifact identity and that site's allowed outcome set. The only
 * descriptor-free record has an all-zero identity and site_index zero.
 * Reporting performs no allocation and writes exactly one LF-terminated line.
 */
gti_failure_report_result_v1 gti_rt_failure_write_report_v1(
    const gti_failure_record_v1 *record,
    const gti_failure_artifact_descriptor_v1 *artifact);

gti_failure_report_result_v1 gti_rt_failure_write_cleanup_report_v1(
    const gti_failure_emergency_v1 *failure,
    const gti_failure_artifact_descriptor_v1 *primary_artifact,
    const gti_failure_artifact_descriptor_v1 *secondary_artifact);

/* The compiler prepares the version/code/detail/site/identity header before
 * calling this helper, before cleanup starts. Only Panic/ExplicitPanic admits
 * a message. At most 512 source bytes are copied, without splitting a valid
 * UTF-8 scalar at the truncation boundary. Malformed bytes remain byte-exact
 * and are escaped by the reporter. A null view is valid only when empty.
 * Returns OK or INVALID_ARGUMENT; invalid arguments leave the record alone.
 * No allocation, formatting, retained view, or thread-local payload is used. */
gti_failure_report_result_v1
gti_rt_failure_capture_panic_v2(gti_failure_record_v2 *record,
                                gti_c_string_view message);

/* Scalar-ABI form of capture_panic_v2 for native code generators. Identical
 * validation, bounded copying and ownership; no retained message pointer. */
gti_failure_report_result_v1
gti_rt_failure_capture_panic_bytes_v2(gti_failure_record_v2 *record,
                                      const uint8_t *data, uint64_t size);

/* Compiler cleanup context for synchronous calls on the current thread.
 * The first scope borrows its immutable primary record/artifact until leave;
 * nested scopes return a null token and cannot replace the primary. The token
 * is thread-confined and must be left exactly once. No allocation or record
 * copying occurs on entry. Check only after an operation has failed, before
 * further language cleanup: an inherited primary takes the terminal cleanup
 * path, preserving both records. These services do not select a call transport.
 */
const gti_failure_record_v2 *gti_rt_failure_cleanup_enter_v1(
    const gti_failure_record_v2 *record,
    const gti_failure_artifact_descriptor_v1 *artifact);
void gti_rt_failure_cleanup_leave_v1(const gti_failure_record_v2 *token);
void gti_rt_failure_cleanup_check_v1(
    const gti_failure_record_v2 *secondary,
    const gti_failure_artifact_descriptor_v1 *artifact);
/* 1 while the current thread is inside a cleanup scope entered above, else 0.
 * A failure chain enters its scope before running any cleanup code. */
uint8_t gti_rt_failure_cleanup_active_v1(void);

gti_failure_report_result_v1 gti_rt_failure_write_report_v2(
    const gti_failure_record_v2 *record,
    const gti_failure_artifact_descriptor_v1 *artifact);

/* Validates the complete record, bounded payload, descriptor identity and
 * admitted outcome without reporting or other observable effects. */
gti_failure_report_result_v1
gti_rt_failure_validate_v2(const gti_failure_record_v2 *record,
                           const gti_failure_artifact_descriptor_v1 *artifact);

gti_failure_report_result_v1 gti_rt_failure_write_cleanup_report_v2(
    const gti_failure_emergency_v2 *failure,
    const gti_failure_artifact_descriptor_v1 *primary_artifact,
    const gti_failure_artifact_descriptor_v1 *secondary_artifact);

/*
 * Generated containment code calls this only after GTI cleanup completes.
 * The optional observer is invoked once over an immutable copy before the
 * report. Observer re-entry, mutation, or an escaping C++ exception reports
 * the protected original record. The process terminates immediately with
 * GTI_FAILURE_EXIT_STATUS; report-I/O failure never changes that status.
 */
GTI_FAILURE_NORETURN void
gti_rt_failure_terminate_v1(const gti_failure_record_v1 *record,
                            const gti_failure_artifact_descriptor_v1 *artifact,
                            gti_failure_observer_v1 observer,
                            void *observer_context);

GTI_FAILURE_NORETURN void gti_rt_failure_terminate_cleanup_v1(
    const gti_failure_emergency_v1 *failure,
    const gti_failure_artifact_descriptor_v1 *primary_artifact,
    const gti_failure_artifact_descriptor_v1 *secondary_artifact);

GTI_FAILURE_NORETURN void
gti_rt_failure_terminate_v2(const gti_failure_record_v2 *record,
                            const gti_failure_artifact_descriptor_v1 *artifact,
                            gti_failure_observer_v2 observer,
                            void *observer_context);

GTI_FAILURE_NORETURN void gti_rt_failure_terminate_cleanup_v2(
    const gti_failure_emergency_v2 *failure,
    const gti_failure_artifact_descriptor_v1 *primary_artifact,
    const gti_failure_artifact_descriptor_v1 *secondary_artifact);

/* Infallible allocation exhaustion is not a containable failure. Call at the
 * allocation detector, BEFORE cleanup or managed-worker handoff. This performs
 * a best-effort, allocation-free GTI-R0011 report and aborts the entire
 * process. It never invokes observers, flushes streams, runs cleanup, or waits
 * for a competing terminal report. An invalid record falls back to a
 * descriptor-free allocation report; it cannot select another failure family.
 */
GTI_FAILURE_NORETURN void gti_rt_failure_abort_allocation_v2(
    const gti_failure_record_v2 *record,
    const gti_failure_artifact_descriptor_v1 *artifact);

/* The pending awaits of a failing async task (draft RFC 0015). A program that
 * runs tasks describes each async function once: its resume entry, its name,
 * and the source location of the await that each suspend state k >= 1 waits
 * at (`awaits[k - 1]`). `report` asks the program's scheduler, which alone
 * knows how frames wait for each other, to name the frames to list. */
typedef struct gti_async_await_v1 {
  gti_c_string_view source;
  uint64_t line;
} gti_async_await_v1;

typedef struct gti_async_function_v1 {
  void (*resume)(void *frame);
  gti_c_string_view name;
  const gti_async_await_v1 *awaits;
  uint64_t await_count;
} gti_async_function_v1;

typedef struct gti_async_report_v1 {
  uint32_t abi_version;
  uint32_t reserved;
  void (*report)(void);
  const gti_async_function_v1 *functions;
  uint64_t function_count;
} gti_async_report_v1;

/* Lists pending awaits after each terminal failure report of this thread. The
 * descriptor has static lifetime; null stops listing. */
void gti_rt_async_report_begin_v1(const gti_async_report_v1 *description);

/* Names one frame by its resume entry and state. Only `report` calls it: first
 * for the running frame, whose state is ignored, then for each frame with a
 * pending await, innermost first. */
void gti_rt_async_report_frame_v1(const void *resume, uint32_t state);

/* A broken native or private runtime contract that is not a GTI failure: a
 * foreign exception reaching a GTI callback boundary, a thread-confined
 * callback bound on a second thread, or a malformed private runtime handle.
 * This calls std::terminate, so it reaches the C++ terminate handler a host
 * installed exactly as generated C++ does; without one the process aborts.
 * It reports nothing, runs no cleanup and never returns.
 */
GTI_FAILURE_NORETURN void gti_rt_contract_terminate_v1(void);

#ifdef __cplusplus
}
#endif

#undef GTI_FAILURE_NORETURN
