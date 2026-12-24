#include "gti/macro_inputs.h"

#include "gti/build_inputs.h"
#include "gti/source_graph.h"
#include "gti/source_owner.h"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace lang {
namespace {

auto hostFileDigest(std::string_view bytes) {
  return llvm::SHA256::hash(
      llvm::arrayRefFromStringRef(llvm::StringRef(bytes)));
}

std::shared_ptr<const MacroPackage>
describe(const SourceOwnerDescriptor &owner) {
  auto package = std::make_shared<MacroPackage>();
  package->identity = owner.identity;
  package->name = owner.name;
  package->root = owner.packageRoot;
  for (const auto &edge : owner.dependencies)
    package->dependencies.emplace_back(edge.alias, edge.targetIdentity);
  std::error_code error;
  if (owner.packageRoot.empty())
    package->unreadable = "Package '" + owner.name + "' has no root directory.";
  else if (!std::filesystem::is_directory(owner.packageRoot, error) || error)
    package->unreadable =
        "The files of package '" + owner.name +
        "' are not available on disk (it may be a precompiled package).";
  return package;
}

// Whether `directory` holds an entry spelled exactly `name`. On a
// case-insensitive file system a differently cased entry is not a match, so
// every platform agrees (RFC 0018: case-exact matching).
bool hasExactEntry(const std::filesystem::path &directory,
                   std::string_view name) {
  std::error_code error;
  for (std::filesystem::directory_iterator it(directory, error), end;
       !error && it != end; it.increment(error))
    if (it->path().filename().generic_string() == name)
      return true;
  return false;
}

// Where `path` leads under `root`, before any bytes are read.
struct Probe {
  MacroFileRead::Status status = MacroFileRead::Status::Absent;
  std::filesystem::path hostPath;
  std::uintmax_t size = 0;
  std::string error;
};

// Walks the components of `path`, matching each one exactly. An absence is
// noted at the nearest existing ancestor, so creating the file is noticed.
// Symbolic links are followed, including to targets outside `root`.
Probe probeFile(const std::filesystem::path &root, std::string_view path) {
  auto current = root;
  std::size_t begin = 0;
  while (true) {
    const auto end = std::min(path.find('/', begin), path.size());
    const auto component = path.substr(begin, end - begin);
    std::error_code error;
    if (!std::filesystem::is_directory(current, error) || error ||
        !hasExactEntry(current, component)) {
      BuildInputs::note(current);
      return {.status = MacroFileRead::Status::Absent,
              .hostPath = current / std::string(component)};
    }
    current /= std::string(component);
    if (end == path.size())
      break;
    begin = end + 1;
  }
  const auto rejected = [&](std::string error) {
    return Probe{.status = MacroFileRead::Status::Rejected,
                 .hostPath = current,
                 .error = std::move(error)};
  };
  std::error_code error;
  const auto status = std::filesystem::status(current, error);
  if (error)
    return rejected("Cannot inspect '" + std::string(path) +
                    "': " + error.message() + ".");
  if (std::filesystem::is_directory(status))
    return rejected("'" + std::string(path) +
                    "' is a directory; read() requires a file.");
  if (!std::filesystem::is_regular_file(status))
    return rejected("'" + std::string(path) + "' is not a regular file.");
  const auto size = std::filesystem::file_size(current, error);
  if (error)
    return rejected("Cannot determine the size of '" + std::string(path) +
                    "'.");
  if (size > MacroInputSnapshot::fileLimit)
    return rejected("'" + std::string(path) +
                    "' exceeds the 16 MiB file-input limit.");
  return {.status = MacroFileRead::Status::Found,
          .hostPath = current,
          .size = size};
}

// The probed file's bytes, or nullopt with `probe.error` set.
std::optional<std::string> readProbed(Probe &probe, std::string_view path) {
  BuildInputs::note(probe.hostPath);
  std::ifstream input(probe.hostPath, std::ios::binary);
  std::string bytes(static_cast<std::size_t>(probe.size), '\0');
  if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      input.peek() != std::char_traits<char>::eof() || input.bad()) {
    probe.error = "Cannot read '" + std::string(path) +
                  "', or it changed while being read.";
    return std::nullopt;
  }
  return bytes;
}

} // namespace

std::string macroPathError(std::string_view path) {
  if (path.empty())
    return "A std.macro path must not be empty.";
  if (path.front() == '/')
    return "A std.macro path is relative to its package root and must not "
           "start with '/'.";
  if (path.find('\\') != std::string_view::npos)
    return "A std.macro path separates components with '/', not '\\'.";
  if (path.find('\0') != std::string_view::npos)
    return "A std.macro path must not contain a NUL byte.";
  std::size_t begin = 0;
  while (begin <= path.size()) {
    const auto end = std::min(path.find('/', begin), path.size());
    const auto component = path.substr(begin, end - begin);
    if (component.empty())
      return "A std.macro path must not contain an empty component.";
    if (component == "." || component == "..")
      return "A std.macro path must not contain a '.' or '..' component.";
    begin = end + 1;
  }
  return {};
}

MacroInputSnapshot::MacroInputSnapshot(
    std::shared_ptr<const SourceOwnerRegistry> owners,
    std::size_t embeddedBytes)
    : bytesRead_(embeddedBytes), owners_(std::move(owners)) {
  if (owners_)
    for (const auto &owner : owners_->owners())
      if (owner.kind != SourceOwnerKind::Direct)
        packages_.push_back(describe(owner));
}

std::shared_ptr<const MacroPackage>
MacroInputSnapshot::packageFor(const std::filesystem::path &sourceFile) {
  const std::lock_guard lock(mutex_);
  const auto *owner = owners_ ? owners_->ownerForPath(sourceFile) : nullptr;
  if (owner && owner->kind != SourceOwnerKind::Direct &&
      !owner->packageRoot.empty()) {
    for (const auto &package : packages_)
      if (package->identity == owner->identity)
        return package;
  }
  // A direct compile has no manifest: its root is the source file's own
  // directory, the directory embed_bytes reads from.
  const auto directory = sourceFile.parent_path().lexically_normal();
  const auto key = directory.generic_string();
  if (const auto found = direct_.find(key); found != direct_.end())
    return found->second;
  auto package = std::make_shared<MacroPackage>();
  package->identity = "direct:" + key;
  package->name = "direct";
  package->root = directory;
  return direct_.emplace(key, std::move(package)).first->second;
}

std::shared_ptr<const MacroPackage>
MacroInputSnapshot::package(std::string_view identity) const {
  const std::lock_guard lock(mutex_);
  for (const auto &package : packages_)
    if (package->identity == identity)
      return package;
  for (const auto &[key, package] : direct_)
    if (package->identity == identity)
      return package;
  return nullptr;
}

MacroFileRead MacroInputSnapshot::read(const MacroPackage &package,
                                       std::string_view path,
                                       std::set<MacroHostInput> *pending) {
  const std::lock_guard lock(mutex_);
  return readLocked(package, path, nullptr, pending);
}

MacroFileRead MacroInputSnapshot::readLocked(
    const MacroPackage &package, std::string_view path,
    std::vector<MacroHostInput> *recorded, std::set<MacroHostInput> *pending) {
  // Record cache hits too. The first lookup may have been cancelled, and a
  // worker's pending set starts empty for each invocation.
  const auto record = [&](const MacroFileRead &read) -> const MacroFileRead & {
    if (read.status == MacroFileRead::Status::Rejected)
      return read;
    MacroHostInput input{.root = package.root,
                         .path = std::string(path),
                         .kind = read.status == MacroFileRead::Status::Found
                                     ? MacroObservation::Kind::File
                                     : MacroObservation::Kind::Absent,
                         .digest = llvm::toHex(read.contentSha256,
                                               /*LowerCase=*/true)};
    if (pending) {
      pending->insert(std::move(input));
      return read;
    }
    const auto [entry, inserted] = hostInputs_.insert(std::move(input));
    if (recorded && inserted)
      recorded->push_back(*entry);
    return read;
  };
  const auto key = std::pair{package.identity, std::string(path)};
  if (const auto found = reads_.find(key); found != reads_.end())
    return record(found->second);
  const auto remember = [&](MacroFileRead result) {
    return record(reads_.emplace(key, std::move(result)).first->second);
  };
  if (!package.unreadable.empty())
    return remember({.status = MacroFileRead::Status::Rejected,
                     .error = package.unreadable});
  auto probe = probeFile(package.root, path);
  if (probe.status == MacroFileRead::Status::Absent) {
    return remember({.status = MacroFileRead::Status::Absent,
                     .hostPath = std::move(probe.hostPath)});
  }
  if (probe.status == MacroFileRead::Status::Rejected)
    return remember({.status = MacroFileRead::Status::Rejected,
                     .hostPath = std::move(probe.hostPath),
                     .error = std::move(probe.error)});
  if (probe.size > compilationLimit - std::min(bytesRead_, compilationLimit))
    return remember(
        {.status = MacroFileRead::Status::Rejected,
         .hostPath = std::move(probe.hostPath),
         .error = "Reading '" + std::string(path) +
                  "' exceeds the 64 MiB compilation limit shared by "
                  "std.macro and embed_bytes."});
  auto bytes = readProbed(probe, path);
  if (!bytes)
    return remember({.status = MacroFileRead::Status::Rejected,
                     .hostPath = std::move(probe.hostPath),
                     .error = std::move(probe.error)});
  bytesRead_ += bytes->size();
  const auto digest = sourceTextDigest(*bytes);
  const auto sha256 = hostFileDigest(*bytes);
  return remember(
      {.status = MacroFileRead::Status::Found,
       .contents = std::make_shared<const std::string>(std::move(*bytes)),
       .digest = digest,
       .contentSha256 = {reinterpret_cast<const char *>(sha256.data()),
                         sha256.size()},
       .hostPath = std::move(probe.hostPath)});
}

void MacroInputSnapshot::commit(std::set<MacroHostInput> pending) {
  const std::lock_guard lock(mutex_);
  hostInputs_.merge(pending);
}

MacroInputSnapshot::Checkpoint MacroInputSnapshot::checkpoint() const {
  const std::lock_guard lock(mutex_);
  Checkpoint saved;
  saved.owner = this;
  saved.reads = reads_;
  saved.inputs = hostInputs_;
  saved.bytes = bytesRead_;
  return saved;
}

void MacroInputSnapshot::restore(Checkpoint saved) {
  if (saved.owner != this)
    throw std::invalid_argument(
        "macro input checkpoint belongs to another compilation");
  const std::lock_guard lock(mutex_);
  reads_ = std::move(saved.reads);
  hostInputs_ = std::move(saved.inputs);
  bytesRead_ = saved.bytes;
}

bool MacroInputSnapshot::replay(
    const std::vector<MacroObservation> &observations) {
  if (observations.size() > MacroInputAccess::observationLimit)
    return false;
  std::vector<std::shared_ptr<const MacroPackage>> observedPackages;
  observedPackages.reserve(observations.size());
  for (const auto &observation : observations) {
    // Paths in the build output tree can issue warnings. A warning may
    // have been suppressed by an earlier invocation at the producer.
    if (!macroPathError(observation.path).empty() ||
        observation.path.starts_with("build/gti/") ||
        (observation.kind != MacroObservation::Kind::File &&
         observation.kind != MacroObservation::Kind::Absent) ||
        (observation.kind == MacroObservation::Kind::File
             ? observation.contentSha256.size() != 32
             : !observation.contentSha256.empty()))
      return false;
    auto owner = package(observation.package);
    if (!owner)
      return false;
    observedPackages.push_back(std::move(owner));
  }

  const std::lock_guard lock(mutex_);
  const auto previousBytes = bytesRead_;
  std::vector<std::pair<std::string, std::string>> newReads;
  std::vector<MacroHostInput> newInputs;
  for (std::size_t i = 0; i < observations.size(); ++i) {
    const auto &observation = observations[i];
    const auto &owner = *observedPackages[i];
    auto key = std::pair{owner.identity, observation.path};
    if (!reads_.contains(key))
      newReads.push_back(std::move(key));
    const auto result = readLocked(owner, observation.path, &newInputs);
    if ((observation.kind == MacroObservation::Kind::File &&
         result.status == MacroFileRead::Status::Found &&
         result.contentSha256 == observation.contentSha256) ||
        (observation.kind == MacroObservation::Kind::Absent &&
         result.status == MacroFileRead::Status::Absent &&
         observation.digest == 0))
      continue;
    for (const auto &read : newReads)
      reads_.erase(read);
    for (const auto &input : newInputs)
      hostInputs_.erase(input);
    bytesRead_ = previousBytes;
    return false;
  }
  return true;
}

std::vector<MacroHostInput> MacroInputSnapshot::hostInputs() const {
  const std::lock_guard lock(mutex_);
  return {hostInputs_.begin(), hostInputs_.end()};
}

std::optional<MacroHostInput>
currentMacroHostInput(const std::filesystem::path &root,
                      std::string_view path) {
  auto probe = probeFile(root, path);
  if (probe.status == MacroFileRead::Status::Absent)
    return MacroHostInput{.root = root,
                          .path = std::string(path),
                          .kind = MacroObservation::Kind::Absent};
  if (probe.status == MacroFileRead::Status::Rejected)
    return std::nullopt;
  const auto bytes = readProbed(probe, path);
  if (!bytes)
    return std::nullopt;
  return MacroHostInput{
      .root = root,
      .path = std::string(path),
      .kind = MacroObservation::Kind::File,
      .digest = llvm::toHex(hostFileDigest(*bytes), /*LowerCase=*/true)};
}

namespace {
constexpr std::string_view hostInputsFormat = "gti-macro-inputs-v2";
} // namespace

std::string renderMacroHostInputs(const std::vector<MacroHostInput> &inputs) {
  std::ostringstream text;
  text << hostInputsFormat << '\n';
  for (const auto &input : inputs) {
    text << (input.kind == MacroObservation::Kind::File ? "file " : "absent ")
         << std::quoted(input.digest) << ' '
         << std::quoted(input.root.generic_string()) << ' '
         << std::quoted(input.path) << '\n';
  }
  return text.str();
}

std::optional<std::vector<MacroHostInput>>
parseMacroHostInputs(std::string_view text) {
  std::istringstream input{std::string(text)};
  std::string format;
  if (!std::getline(input, format) || format != hostInputsFormat)
    return std::nullopt;
  std::vector<MacroHostInput> result;
  std::string kind;
  while (input >> kind) {
    MacroHostInput entry;
    std::string root;
    if ((kind != "file" && kind != "absent") ||
        !(input >> std::quoted(entry.digest) >> std::quoted(root) >>
          std::quoted(entry.path)) ||
        !macroPathError(entry.path).empty() || root.empty())
      return std::nullopt;
    entry.kind = kind == "file" ? MacroObservation::Kind::File
                                : MacroObservation::Kind::Absent;
    if (entry.kind == MacroObservation::Kind::File) {
      if (entry.digest.size() != 64 ||
          entry.digest.find_first_not_of("0123456789abcdef") !=
              std::string::npos)
        return std::nullopt;
    } else if (!entry.digest.empty()) {
      return std::nullopt;
    }
    entry.root = root;
    if (!result.empty() && !(result.back() < entry))
      return std::nullopt;
    result.push_back(std::move(entry));
  }
  if (!input.eof())
    return std::nullopt;
  return result;
}

bool MacroInputAccess::observe(MacroObservation observation) {
  if (std::find(observations.begin(), observations.end(), observation) !=
      observations.end())
    return true;
  if (observations.size() >= observationLimit)
    return false;
  observations.push_back(std::move(observation));
  return true;
}

} // namespace lang
