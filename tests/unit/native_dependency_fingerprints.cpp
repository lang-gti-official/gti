// Native include fingerprints notice preserved-mtime replacements and changes
// in include search order.
#include "../../src/driver/native_dependency_fingerprints.h"
#include "../temporary_directory.h"
#include "unit_test.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

GTI_UNIT_TEST(native_dependency_fingerprints) {
  namespace fs = std::filesystem;
  using namespace lang::driver::detail;
  using namespace std::chrono_literals;
  const auto &root = gti_test::temporaryDirectory();
  const auto path = root / "header.h";
  std::ofstream(path) << "abcdefgh";
  const auto originalTime = fs::last_write_time(path);
  // Exercise the settled paths without adding two seconds to every run.
  NativeDependencyFingerprints fingerprints(std::chrono::system_clock::now() +
                                            1h);
  const auto first = fingerprints.header(path);
  const auto again = fingerprints.header(path);
  if (!first || !again || first->usesTimeMacro ||
      first->digest != again->digest)
    return 1;

  // Preserve the file identity, size and last-write time. A coarse filesystem
  // can require a tick before a test can synthesize a distinct change time.
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  do {
    std::ofstream(path, std::ios::trunc) << "__DATE__";
    fs::last_write_time(path, originalTime);
#if !defined(_WIN32)
    if (nativeFileStamp(path) == first->stamp) {
      std::this_thread::sleep_for(10ms);
      continue;
    }
#endif
    break;
  } while (std::chrono::steady_clock::now() < deadline);
  const auto rewritten = fingerprints.header(path);
  if (!rewritten || !rewritten->usesTimeMacro ||
      first->digest == rewritten->digest) {
    std::cerr
        << "accepted a stale native header after a preserved-mtime write\n";
    return 1;
  }

  fs::rename(path, root / "original.h");
  std::ofstream(path) << "replaced";
  fs::last_write_time(path, originalTime);
  const auto replaced = fingerprints.header(path);
  if (!replaced || replaced->usesTimeMacro ||
      replaced->digest == rewritten->digest)
    return 1;

  const auto include = root / "include";
  if (fingerprints.directory(include) != "absent")
    return 1;
  fs::create_directory(include);
  const auto empty = fingerprints.directory(include);
  if (!empty || empty == "absent" || fingerprints.directory(include) != empty)
    return 1;
  // Preserve the directory's mtime as an editor or unpacker may do.
  const auto directoryTime = fs::last_write_time(include);
  std::ofstream(include / "header.h") << "shadow";
  fs::last_write_time(include, directoryTime);
  const auto shadow = fingerprints.directory(include);
  if (!shadow || shadow == empty) {
    std::cerr << "missed a new shadowing header in a watched directory\n";
    return 1;
  }
  fs::remove(include / "header.h");
  return fingerprints.directory(include) == empty ? 0 : 1;
}
