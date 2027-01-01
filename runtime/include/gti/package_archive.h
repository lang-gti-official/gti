#pragma once

#include "gti/c_abi.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// In-memory GTI source-package archive service. All input views are borrowed
// for the duration of the call. Handles are uniquely owned and process-local.
// 0 succeeds, 1 means invalid archive/path/argument, 2 means allocation failed.
uint32_t gti_rt_package_archive_create_v1(int64_t *result);
uint32_t gti_rt_package_archive_decode_v1(gti_c_string_view bytes,
                                          int64_t *result);
void gti_rt_package_archive_destroy_v1(int64_t archive);
uint32_t gti_rt_package_archive_add_v1(int64_t archive, gti_c_string_view path,
                                       gti_c_string_view contents,
                                       uint32_t executable);
uint32_t gti_rt_package_archive_encode_v1(int64_t archive);
uint64_t gti_rt_package_archive_count_v1(int64_t archive);
// Selectors: 0 = entry path, 1 = entry contents, 2 = encoded archive bytes.
uint64_t gti_rt_package_archive_field_size_v1(int64_t archive, uint64_t index,
                                              uint32_t selector);
uint64_t gti_rt_package_archive_field_read_v1(int64_t archive, uint64_t index,
                                              uint32_t selector,
                                              uint64_t offset, uint8_t *output,
                                              uint64_t capacity);
uint32_t gti_rt_package_archive_executable_v1(int64_t archive, uint64_t index);

#ifdef __cplusplus
}
#endif
