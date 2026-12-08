#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace lang {

// What file metadata says about one path. Every member is zero for a path
// that does not name a file or directory.
struct InputStamp {
  std::uint64_t size = 0;
  std::uint64_t modifiedNs = 0;
  std::uint64_t changedNs = 0;
  std::uint64_t inode = 0;

  [[nodiscard]] static InputStamp of(const std::filesystem::path &path);
  bool operator==(const InputStamp &) const = default;
};

// The files this process has read as compilation inputs, so that a later run
// of the same command can tell that none has changed. Records nothing until
// record().
class BuildInputs final {
public:
  BuildInputs() = delete;
  static void record();
  static void note(const std::filesystem::path &path);
  // Notes a file that this process has just written.
  static void noteWritten(const std::filesystem::path &path);
  // Work on this thread that is no part of what the process remembers.
  struct Unnoted {
    Unnoted();
    ~Unnoted();
    Unnoted(const Unnoted &) = delete;
    Unnoted &operator=(const Unnoted &) = delete;

  private:
    bool outer_;
  };
  // While this lives, the process remembers what it reads apart from the rest,
  // and describe() describes only that. Not for concurrent builds.
  struct Apart {
    Apart();
    ~Apart();
    Apart(const Apart &) = delete;
    Apart &operator=(const Apart &) = delete;

  private:
    std::map<std::string, InputStamp> outer_;
  };
  // Each path with its stamp from before it was first read, as text, and
  // whether a later process finds what it describes. unchanged() notes every
  // path that it describes.
  [[nodiscard]] static std::string describe();
  [[nodiscard]] static bool unchanged(std::string_view description);
};

} // namespace lang
