#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace lang {

class SourceOwnerRegistry;

// What one procedural invocation learned from the file system (RFC 0018), in
// portable terms: the observed package's identity and a package-relative
// path, never a host path. An expansion is a function of its key and the
// observations it recorded.
struct MacroObservation {
  enum class Kind : std::uint8_t { File, Absent };
  std::string package;
  std::string path;
  Kind kind = Kind::Absent;
  // sourceTextDigest of the bytes read; zero for an absence.
  std::uint64_t digest = 0;
  // Exact byte identity for an independently authenticated expansion row.
  std::string contentSha256;

  bool operator==(const MacroObservation &) const = default;
  auto operator<=>(const MacroObservation &) const = default;
};

// A package a procedural macro can name through std.macro.
struct MacroPackage {
  std::string identity;
  std::string name;
  std::filesystem::path root;
  // Manifest dependency aliases, each with the target owner's identity.
  std::vector<std::pair<std::string, std::string>> dependencies;
  // Why this package's files cannot be read (for example, a precompiled
  // package whose sources are not on disk). Empty when readable.
  std::string unreadable;
};

struct MacroFileRead {
  enum class Status : std::uint8_t { Found, Absent, Rejected };
  Status status = Status::Absent;
  std::shared_ptr<const std::string> contents;
  std::uint64_t digest = 0;
  std::string contentSha256;
  // Where the bytes came from, for diagnostics and build-input recording
  // only. It never enters an observation or a cache key.
  std::filesystem::path hostPath;
  // Why the read was rejected.
  std::string error;
  // A failed directory probe preserves ordinary read() behaviour but
  // cannot establish that an authenticated negative observation still holds.
  bool verifiedAbsence = false;
};

// One file a build's procedural macros looked for, in host terms: the
// package root, the package-relative path, and what was found. A build's
// cached results stay valid only while every one of its inputs still holds.
struct MacroHostInput {
  std::filesystem::path root;
  std::string path;
  MacroObservation::Kind kind = MacroObservation::Kind::Absent;
  // Lowercase SHA-256 of the consumed bytes, empty for an absence.
  std::string digest;

  bool operator==(const MacroHostInput &) const = default;
  auto operator<=>(const MacroHostInput &) const = default;
};

// What `path` (valid by macroPathError) under `root` is now, as the snapshot
// would record it, or nullopt when reading it would be rejected.
[[nodiscard]] std::optional<MacroHostInput>
currentMacroHostInput(const std::filesystem::path &root, std::string_view path);

// A line-based, versioned text form of sorted inputs, and its inverse.
[[nodiscard]] std::string
renderMacroHostInputs(const std::vector<MacroHostInput> &inputs);
[[nodiscard]] std::optional<std::vector<MacroHostInput>>
parseMacroHostInputs(std::string_view text);

// The located reason a path written to std.macro is invalid, or empty.
// Paths are relative, use '/', and have nonempty components other than '.'
// and '..'; backslashes and a leading '/' are rejected.
[[nodiscard]] std::string macroPathError(std::string_view path);

// RFC 0024 generators can observe data files. GTI sources and archived
// source recipes are outside their tracked-file authority.
[[nodiscard]] bool
declarationGeneratorSourcePath(const std::filesystem::path &path);

[[nodiscard]] bool producerOutputTreePath(const std::filesystem::path &root,
                                          const std::filesystem::path &path);

// One file-system snapshot per loaded source graph. Every worker shares it,
// so a path is read at most once and every invocation in one build sees the
// same bytes even if the file changes during the build. Reads are recorded
// for the build's caches. Thread-safe.
class MacroInputSnapshot {
  using DirectPackages =
      std::map<std::string, std::shared_ptr<const MacroPackage>, std::less<>>;
  struct Captured {
    std::thread::id thread;
    std::vector<MacroObservation> observations;
    bool complete = true;
  };

public:
  static constexpr std::size_t fileLimit = std::size_t(16) << 20;
  static constexpr std::size_t compilationLimit = std::size_t(64) << 20;

  // `embeddedBytes` is what embed_bytes already read: the two features
  // share one compilation-wide byte budget.
  MacroInputSnapshot(std::shared_ptr<const SourceOwnerRegistry> owners,
                     std::size_t embeddedBytes,
                     bool declarationGeneration = false,
                     std::filesystem::path forbiddenOutputTree = {});

  // The package owning `sourceFile`. A direct compile without a manifest
  // treats the file's own directory as its package root, as embed_bytes
  // does.
  [[nodiscard]] std::shared_ptr<const MacroPackage>
  packageFor(const std::filesystem::path &sourceFile);
  [[nodiscard]] std::shared_ptr<const MacroPackage>
  package(std::string_view identity) const;

  // Package names and dependency aliases observable through std.macro,
  // including negative lookups, rooted at the indicated package. Empty
  // means no unambiguous evidence. File contents are checked separately.
  [[nodiscard]] std::string packageIdentity(std::string_view identity) const;

  // Reads `path` (already validated by macroPathError) under the package
  // root with case-exact component matching. Symbolic links are followed,
  // including to targets outside the package.
  [[nodiscard]] MacroFileRead read(const MacroPackage &package,
                                   std::string_view path,
                                   std::set<MacroHostInput> *pending = nullptr);
  // A worker shares snapshot bytes but commits dependencies only after
  // validation of its complete invocation.
  void commit(std::set<MacroHostInput> pending);

  // Check authenticated execution observations against this snapshot
  // without publishing a read, pinning its bytes, or charging a future
  // invocation. A newly executed invocation still owns all of its reads.
  [[nodiscard]] bool
  matches(const std::vector<MacroObservation> &observations) const;

  // While preparing a program, capture committed observations of nested
  // expansions on this thread. Include cache hits even if a previous user
  // already read the same file. Discard the scope before executing the
  // program being prepared. A null answer prevents publication.
  class Capture {
  public:
    explicit Capture(MacroInputSnapshot &snapshot);
    ~Capture();
    Capture(const Capture &) = delete;
    Capture &operator=(const Capture &) = delete;
    [[nodiscard]] std::optional<std::vector<MacroObservation>>
    observations() const;

  private:
    MacroInputSnapshot &snapshot_;
    std::size_t id_;
  };
  [[nodiscard]] Capture capture() { return Capture(*this); }
  // Called when expansion succeeds, including in-memory expansion hits.
  void record(const std::vector<MacroObservation> &observations,
              std::string_view source = {});
  // An earlier expansion can supply a constant used by a producer. Keep
  // these observations with the source of the consuming declaration.
  [[nodiscard]] std::optional<std::vector<MacroObservation>>
  declarationInputs(std::string_view source) const;

  // Recheck a saved invocation in its original observation order. A hit
  // records the ordinary host inputs and consumes the same shared byte
  // budget. A miss preserves the snapshot for fresh execution.
  [[nodiscard]] bool replay(const std::vector<MacroObservation> &observations);

  // Only at a quiescent frontend boundary. Failed speculative analysis must
  // not consume the next attempt's byte allowance or publish its file reads.
  class Checkpoint {
    friend class MacroInputSnapshot;
    const MacroInputSnapshot *owner = nullptr;
    std::map<std::pair<std::string, std::string>, MacroFileRead> reads;
    std::set<MacroHostInput> inputs;
    std::map<std::size_t, Captured> captures;
    std::map<std::string, Captured, std::less<>> declarations;
    DirectPackages direct;
    std::size_t bytes = 0;
  };
  [[nodiscard]] Checkpoint checkpoint() const;
  void restore(Checkpoint checkpoint);

  // Every file this snapshot looked for and found or found absent, sorted
  // and unique. Rejected reads fail the compilation and are not recorded.
  [[nodiscard]] std::vector<MacroHostInput> hostInputs() const;

private:
  const MacroPackage *uniquePackageLocked(std::string_view identity) const;
  bool matchesLocked(const std::vector<MacroObservation> &observations,
                     std::vector<const MacroPackage *> *replayOwners) const;
  void recordLocked(const std::vector<MacroObservation> &observations);
  std::size_t nextCapture_ = 0;
  void appendLocked(Captured &, const std::vector<MacroObservation> &,
                    bool mustReplay);
  std::map<std::size_t, Captured> captures_;
  std::map<std::string, Captured, std::less<>> declarations_;
  // Records into `pending` when given (a worker's uncommitted set), else
  // into the snapshot, appending new entries to `recorded`.
  MacroFileRead readLocked(const MacroPackage &, std::string_view,
                           std::vector<MacroHostInput> *recorded = nullptr,
                           std::set<MacroHostInput> *pending = nullptr);
  mutable std::mutex mutex_;
  bool declarationGeneration_ = false;
  std::filesystem::path forbiddenOutputTree_;
  std::vector<std::shared_ptr<const MacroPackage>> packages_;
  DirectPackages direct_;
  std::map<std::pair<std::string, std::string>, MacroFileRead> reads_;
  std::set<MacroHostInput> hostInputs_;
  std::size_t bytesRead_ = 0;
  std::shared_ptr<const SourceOwnerRegistry> owners_;
};

// The file input given to one procedural invocation.
struct MacroInputAccess {
  static constexpr std::size_t observationLimit = 4096;

  MacroInputSnapshot *snapshot = nullptr;
  std::shared_ptr<const MacroPackage> caller;
  std::shared_ptr<const MacroPackage> definition;
  // Unique, in order of first observation.
  std::vector<MacroObservation> observations;

  // False when the per-invocation observation limit is exhausted.
  bool observe(MacroObservation observation);
  std::set<MacroHostInput> *pending = nullptr;
};

} // namespace lang
