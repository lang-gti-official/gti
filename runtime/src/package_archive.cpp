#include "gti/package_archive.h"
#include "../../src/driver/package_archive_codec.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace {
struct Archive {
  std::vector<gtipkg::Entry> entries;
  std::string encoded;
  size_t rawBytes = 12;
};

Archive *get(int64_t handle) { return reinterpret_cast<Archive *>(handle); }

bool view(gti_c_string_view input, std::string_view &output) {
  if (input.length > std::numeric_limits<size_t>::max() ||
      (input.data == nullptr && input.length != 0))
    return false;
  output = std::string_view(input.data ? input.data : "",
                            static_cast<size_t>(input.length));
  return true;
}

const std::string *field(const Archive *archive, uint64_t index,
                         uint32_t selector) {
  if (archive == nullptr)
    return nullptr;
  if (selector == 2)
    return &archive->encoded;
  if (index >= archive->entries.size())
    return nullptr;
  if (selector == 0)
    return &archive->entries[static_cast<size_t>(index)].path;
  if (selector == 1)
    return &archive->entries[static_cast<size_t>(index)].contents;
  return nullptr;
}
} // namespace

extern "C" uint32_t gti_rt_package_archive_create_v1(int64_t *result) {
  if (result == nullptr)
    return 1;
  try {
    *result = reinterpret_cast<int64_t>(new Archive);
    return 0;
  } catch (const std::bad_alloc &) {
    return 2;
  }
}

extern "C" uint32_t gti_rt_package_archive_decode_v1(gti_c_string_view bytes,
                                                     int64_t *result) {
  std::string_view input;
  if (result == nullptr || !view(bytes, input))
    return 1;
  try {
    auto archive = std::make_unique<Archive>();
    archive->entries = gtipkg::decode(input);
    *result = reinterpret_cast<int64_t>(archive.release());
    return 0;
  } catch (const std::bad_alloc &) {
    return 2;
  } catch (...) {
    return 1;
  }
}

extern "C" void gti_rt_package_archive_destroy_v1(int64_t archive) {
  delete get(archive);
}

extern "C" uint32_t gti_rt_package_archive_add_v1(int64_t archive,
                                                  gti_c_string_view path,
                                                  gti_c_string_view contents,
                                                  uint32_t executable) {
  std::string_view name, data;
  if (archive == 0 || !view(path, name) || !view(contents, data) ||
      executable > 1 || name.size() > 4096 ||
      data.size() > gtipkg::detail::fileLimit)
    return 1;
  try {
    auto *target = get(archive);
    if (target->entries.size() >= 10000 ||
        target->rawBytes >
            gtipkg::detail::archiveLimit - 13 - name.size() - data.size())
      return 1;
    target->entries.push_back(
        {std::string(name), std::string(data), executable != 0});
    target->rawBytes += 13 + name.size() + data.size();
    target->encoded.clear();
    return 0;
  } catch (const std::bad_alloc &) {
    return 2;
  }
}

extern "C" uint32_t gti_rt_package_archive_encode_v1(int64_t archive) {
  if (archive == 0)
    return 1;
  try {
    auto *target = get(archive);
    target->encoded = gtipkg::encode(target->entries);
    return 0;
  } catch (const std::bad_alloc &) {
    return 2;
  } catch (...) {
    return 1;
  }
}

extern "C" uint64_t gti_rt_package_archive_count_v1(int64_t archive) {
  return archive ? get(archive)->entries.size() : 0;
}

extern "C" uint64_t gti_rt_package_archive_field_size_v1(int64_t archive,
                                                         uint64_t index,
                                                         uint32_t selector) {
  const auto *value = field(get(archive), index, selector);
  return value ? value->size() : 0;
}

extern "C" uint64_t
gti_rt_package_archive_field_read_v1(int64_t archive, uint64_t index,
                                     uint32_t selector, uint64_t offset,
                                     uint8_t *output, uint64_t capacity) {
  const auto *value = field(get(archive), index, selector);
  if (!value || offset >= value->size() || output == nullptr)
    return 0;
  const auto count = std::min<uint64_t>(capacity, value->size() - offset);
  std::memcpy(output, value->data() + static_cast<size_t>(offset),
              static_cast<size_t>(count));
  return count;
}

extern "C" uint32_t gti_rt_package_archive_executable_v1(int64_t archive,
                                                         uint64_t index) {
  auto *target = get(archive);
  return target && index < target->entries.size() &&
         target->entries[static_cast<size_t>(index)].executable;
}
