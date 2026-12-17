#include "gti/build_inputs.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace lang {
namespace {
std::atomic<bool> recording = false;
thread_local bool unnoted = false;
std::mutex inputsMutex;
std::map<std::string, InputStamp> &inputs() {
  static std::map<std::string, InputStamp> paths;
  return paths;
}

std::map<std::string, std::uint64_t> &directories() {
  static std::map<std::string, std::uint64_t> names;
  return names;
}

// Identifies the names in a directory, whose own stamp changes whenever an
// editor writes a temporary file. Zero for anything else.
std::uint64_t namesIn(const std::string &path) {
#if defined(_WIN32)
  static_cast<void>(path);
  return 0;
#else
  DIR *listing = opendir(path.c_str());
  if (!listing)
    return 0;
  std::vector<std::string> names;
  while (const dirent *entry = readdir(listing))
    if (const std::string_view name(entry->d_name);
        !name.starts_with('.') && !name.ends_with('~'))
      names.emplace_back(name);
  closedir(listing);
  std::ranges::sort(names);
  std::uint64_t hash = 0xcbf29ce484222325U;
  for (const auto &name : names)
    for (const char c : name + '/')
      hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3U;
  return hash | 1;
#endif
}

std::string absoluteName(const std::filesystem::path &path) {
  std::error_code error;
  return std::filesystem::absolute(path, error).lexically_normal().string();
}
} // namespace

InputStamp InputStamp::of(const std::filesystem::path &path) {
#if defined(_WIN32)
  static_cast<void>(path);
  return {};
#else
  struct stat status{};
  if (::stat(path.c_str(), &status) != 0)
    return {};
  const auto nanoseconds = [](const timespec &time) {
    return static_cast<std::uint64_t>(time.tv_sec) * 1000000000U +
           static_cast<std::uint64_t>(time.tv_nsec);
  };
#if defined(__APPLE__)
  const auto &modified = status.st_mtimespec;
  const auto &changed = status.st_ctimespec;
#else
  const auto &modified = status.st_mtim;
  const auto &changed = status.st_ctim;
#endif
  return {.size = static_cast<std::uint64_t>(status.st_size),
          .modifiedNs = nanoseconds(modified),
          .changedNs = nanoseconds(changed),
          .inode = static_cast<std::uint64_t>(status.st_ino)};
#endif
}

void BuildInputs::record() { recording = true; }

BuildInputs::Unnoted::Unnoted() : outer_(std::exchange(unnoted, true)) {}
BuildInputs::Unnoted::~Unnoted() { unnoted = outer_; }

BuildInputs::Apart::Apart() {
  const std::lock_guard lock(inputsMutex);
  outer_.swap(inputs());
}
BuildInputs::Apart::~Apart() {
  const std::lock_guard lock(inputsMutex);
  outer_.swap(inputs());
}

void BuildInputs::noteWritten(const std::filesystem::path &path) {
  if (!recording || unnoted)
    return;
  const auto name = absoluteName(path);
  const std::lock_guard lock(inputsMutex);
  inputs()[name] = InputStamp::of(name);
}

void BuildInputs::note(const std::filesystem::path &path) {
  if (!recording || unnoted)
    return;
  auto name = absoluteName(path);
  const std::lock_guard lock(inputsMutex);
  if (const auto [it, added] = inputs().try_emplace(std::move(name)); added)
    it->second = InputStamp::of(it->first);
}

std::string BuildInputs::describe() {
  std::string text;
  const auto add = [&](std::uint64_t value) {
    text.append(std::to_string(value)).push_back(' ');
  };
  const std::lock_guard lock(inputsMutex);
  for (const auto &[path, stamp] : inputs()) {
    // What this process wrote in order to rename it is not there later.
    if (path.find(".gti-stage-") != std::string::npos)
      continue;
    const auto [it, unread] = directories().try_emplace(path);
    if (unread)
      it->second = namesIn(path);
    const auto names = it->second;
    add(names);
    add(names ? 0 : stamp.size);
    add(names ? 0 : stamp.modifiedNs);
    add(names ? 0 : stamp.changedNs);
    add(names ? 0 : stamp.inode);
    text.append(path).push_back('\n');
  }
  return text;
}

bool BuildInputs::unchanged(std::string_view description) {
  const std::lock_guard lock(inputsMutex);
  std::map<std::string, InputStamp> found;
  while (!description.empty()) {
    const auto end = description.find('\n');
    if (end == std::string_view::npos)
      return false;
    auto line = description.substr(0, end);
    description.remove_prefix(end + 1);
    std::uint64_t values[5];
    for (auto &value : values) {
      const auto [next, error] =
          std::from_chars(line.data(), line.data() + line.size(), value);
      if (error != std::errc{} || next == line.data() + line.size())
        return false;
      line.remove_prefix(static_cast<std::size_t>(next - line.data()) + 1);
    }
    std::string path(line);
    const auto noted = inputs().find(path);
    const auto stamp =
        noted != inputs().end() ? noted->second : InputStamp::of(path);
    if (values[0]) {
      const auto [names, unread] = directories().try_emplace(path);
      if (unread)
        names->second = namesIn(path);
      if (names->second != values[0])
        return false;
    } else if (stamp != InputStamp{.size = values[1],
                                   .modifiedNs = values[2],
                                   .changedNs = values[3],
                                   .inode = values[4]}) {
      return false;
    }
    if (noted == inputs().end())
      found.emplace_hint(found.end(), std::move(path), stamp);
  }
  inputs().merge(found);
  return true;
}

} // namespace lang
