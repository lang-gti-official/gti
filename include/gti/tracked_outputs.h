#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace lang {

struct FrontendOptions;
struct FrontendResult;

inline constexpr std::size_t kMaxTrackedOutputFiles = 256;
inline constexpr std::size_t kMaxTrackedOutputBytes = 4 * 1024 * 1024;
inline constexpr std::size_t kMaxTrackedOutputTotalBytes = 16 * 1024 * 1024;
inline constexpr std::size_t kMaxTrackedOutputPathBytes = 240;

struct TrackedOutputFile {
  std::string name;
  std::string owner;
  std::string bytes;
};

struct TrackedOutputInput {
  std::string name;
  std::string digest;
  bool operator==(const TrackedOutputInput &) const = default;
};

struct TrackedOutputProducerIdentity {
  std::string owner;
  std::string producer;
  std::string publicSnapshot;
  std::vector<TrackedOutputInput> inputs;
  bool operator==(const TrackedOutputProducerIdentity &) const = default;
};

struct TrackedOutputSet {
  std::vector<TrackedOutputFile> files;
  std::vector<TrackedOutputProducerIdentity> producers;
};

using TrackedOutputEvaluator =
    std::function<void(FrontendResult &, const FrontendOptions &)>;

} // namespace lang
