#include "gti/macro_inputs.h"

#include "gti/build_inputs.h"
#include "gti/source_graph.h"
#include "gti/source_owner.h"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>

#include <algorithm>
#include <cctype>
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
                   std::string_view name, std::error_code &error) {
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
  bool verifiedAbsence = false;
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
        !hasExactEntry(current, component, error)) {
      BuildInputs::note(current);
      return {.status = MacroFileRead::Status::Absent,
              .hostPath = current / std::string(component),
              .verifiedAbsence = !error};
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

bool validObservation(const MacroObservation &observation) {
  if (!macroPathError(observation.path).empty())
    return false;
  switch (observation.kind) {
  case MacroObservation::Kind::File:
    return observation.contentSha256.size() == 32;
  case MacroObservation::Kind::Absent:
    return observation.contentSha256.empty() && observation.digest == 0;
  }
  return false;
}

bool sameObservation(const MacroFileRead &read,
                     const MacroObservation &observation) {
  if (observation.kind == MacroObservation::Kind::Absent)
    return read.status == MacroFileRead::Status::Absent && read.verifiedAbsence;
  return read.status == MacroFileRead::Status::Found &&
         read.contentSha256 == observation.contentSha256 &&
         read.digest == observation.digest;
}

MacroHostInput hostInput(const MacroPackage &package, std::string_view path,
                         const MacroFileRead &read) {
  return {.root = package.root,
          .path = std::string(path),
          .kind = read.status == MacroFileRead::Status::Found
                      ? MacroObservation::Kind::File
                      : MacroObservation::Kind::Absent,
          .digest = llvm::toHex(read.contentSha256, /*LowerCase=*/true)};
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

bool declarationGeneratorSourcePath(const std::filesystem::path &path) {
  auto extension = path.extension().string();
  for (char &character : extension)
    character =
        static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  return extension == ".gti" || extension == ".gtilib" ||
         extension == ".gtimeta" || extension == ".gtipkg";
}

bool producerOutputTreePath(const std::filesystem::path &root,
                            const std::filesystem::path &path) {
  if (root.empty())
    return false;
  const auto below = [](const std::filesystem::path &base,
                        const std::filesystem::path &candidate) {
    const auto baseName = base.lexically_normal().generic_string();
    const auto pathName = candidate.lexically_normal().generic_string();
    if (pathName.size() < baseName.size() ||
        (pathName.size() > baseName.size() && pathName[baseName.size()] != '/'))
      return false;
    return std::equal(baseName.begin(), baseName.end(), pathName.begin(),
                      [](unsigned char a, unsigned char b) {
                        return std::tolower(a) == std::tolower(b);
                      });
  };
  if (below(root, path))
    return true;
  std::error_code rootError, pathError;
  const auto resolvedRoot = std::filesystem::weakly_canonical(root, rootError);
  const auto resolvedPath = std::filesystem::weakly_canonical(path, pathError);
  return !rootError && !pathError && below(resolvedRoot, resolvedPath);
}

MacroInputSnapshot::MacroInputSnapshot(
    std::shared_ptr<const SourceOwnerRegistry> owners,
    std::size_t embeddedBytes, bool declarationGeneration,
    std::filesystem::path forbiddenOutputTree)
    : declarationGeneration_(declarationGeneration),
      forbiddenOutputTree_(std::move(forbiddenOutputTree)),
      bytesRead_(embeddedBytes), owners_(std::move(owners)) {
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

const MacroPackage *
MacroInputSnapshot::uniquePackageLocked(std::string_view identity) const {
  // Never derive a root from an observation's package string. Direct
  // packages must already have been registered by loading current sources.
  if (identity.empty())
    return nullptr;
  const MacroPackage *found = nullptr;
  const auto consider = [&](const auto &package) {
    if (package->identity != identity)
      return true;
    if (found)
      return false;
    found = package.get();
    return true;
  };
  for (const auto &package : packages_)
    if (!consider(package))
      return nullptr;
  for (const auto &[key, package] : direct_)
    if (!consider(package))
      return nullptr;
  return found;
}

std::string
MacroInputSnapshot::packageIdentity(std::string_view identity) const {
  const std::lock_guard lock(mutex_);
  // A macro may ask whether an alias exists without reading a single
  // file. Include every name and alias the package handle can reach,
  // including the set searched by an unsuccessful lookup.
  std::string bytes;
  const auto add = [&](std::string_view part) {
    bytes += std::to_string(part.size()) + ":";
    bytes.append(part);
  };
  add("gti-macro-package-v1");
  add(identity);
  std::vector<std::string_view> pending{identity};
  std::set<std::string_view> visited;
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (!visited.insert(id).second)
      continue;
    const auto *package = uniquePackageLocked(id);
    if (!package)
      return {};
    add(id);
    add(package->name);
    const auto *owner = owners_ ? owners_->find(id) : nullptr;
    add(owner && owner->packageVersion ? "versioned" : "unversioned");
    if (owner && owner->packageVersion)
      add(*owner->packageVersion);
    add(std::to_string(package->dependencies.size()));
    std::set<std::string_view> aliases;
    for (const auto &[alias, target] : package->dependencies) {
      if (!aliases.insert(alias).second)
        return {};
      add(alias);
      add(target);
      pending.push_back(target);
    }
  }
  return llvm::toHex(hostFileDigest(bytes), /*LowerCase=*/true);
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
    auto input = hostInput(package, path, read);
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
  const auto sourceInput = [&] {
    return remember({.status = MacroFileRead::Status::Rejected,
                     .error = "Declaration generators cannot read GTI source "
                              "or compiled source inputs."});
  };
  if (declarationGeneration_ && declarationGeneratorSourcePath(path))
    return sourceInput();
  const auto outputInput = [&] {
    return remember({.status = MacroFileRead::Status::Rejected,
                     .error = "Tracked output producers cannot read this "
                              "build's output tree."});
  };
  if (producerOutputTreePath(forbiddenOutputTree_, package.root / path))
    return outputInput();
  auto probe = probeFile(package.root, path);
  if (probe.status == MacroFileRead::Status::Absent) {
    return remember({.status = MacroFileRead::Status::Absent,
                     .hostPath = std::move(probe.hostPath),
                     .verifiedAbsence = probe.verifiedAbsence});
  }
  if (probe.status == MacroFileRead::Status::Rejected)
    return remember({.status = MacroFileRead::Status::Rejected,
                     .hostPath = std::move(probe.hostPath),
                     .error = std::move(probe.error)});
  if (declarationGeneration_) {
    std::error_code fileError, rootError;
    const auto canonical =
        std::filesystem::canonical(probe.hostPath, fileError);
    const auto root = std::filesystem::canonical(package.root, rootError);
    const auto relative = canonical.lexically_relative(root);
    if (!fileError && declarationGeneratorSourcePath(canonical))
      return sourceInput();
    if (!fileError && producerOutputTreePath(forbiddenOutputTree_, canonical))
      return outputInput();
    if (fileError || rootError || relative.empty() || *relative.begin() == "..")
      return remember(
          {.status = MacroFileRead::Status::Rejected,
           .error = "A declaration generator's data file must stay within "
                    "its package root."});
    // Open the checked canonical path instead of following the authored
    // symbolic link a second time.
    probe.hostPath = canonical;
  }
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
  saved.captures = captures_;
  saved.declarations = declarations_;
  saved.direct = direct_;
  saved.bytes = bytesRead_;
  return saved;
}

void MacroInputSnapshot::restore(Checkpoint saved) {
  if (saved.owner != this)
    throw std::invalid_argument(
        "macro input checkpoint belongs to another compilation");
  const std::lock_guard lock(mutex_);
  reads_ = std::move(saved.reads);
  declarations_ = std::move(saved.declarations);
  hostInputs_ = std::move(saved.inputs);
  direct_ = std::move(saved.direct);
  bytesRead_ = saved.bytes;
  // Never resurrect a capture whose preparing frame has already left.
  // A still-active frame created after this checkpoint cannot publish.
  for (auto &[id, capture] : captures_) {
    if (auto it = saved.captures.find(id); it != saved.captures.end())
      capture = std::move(it->second);
    else
      capture.complete = false;
  }
}

MacroInputSnapshot::Capture::Capture(MacroInputSnapshot &snapshot)
    : snapshot_(snapshot) {
  const std::lock_guard lock(snapshot_.mutex_);
  id_ = snapshot_.nextCapture_++;
  snapshot_.captures_.emplace(id_, Captured{std::this_thread::get_id()});
}

MacroInputSnapshot::Capture::~Capture() {
  const std::lock_guard lock(snapshot_.mutex_);
  snapshot_.captures_.erase(id_);
}

std::optional<std::vector<MacroObservation>>
MacroInputSnapshot::Capture::observations() const {
  const std::lock_guard lock(snapshot_.mutex_);
  const auto &capture = snapshot_.captures_.at(id_);
  if (!capture.complete)
    return std::nullopt;
  return capture.observations;
}

std::optional<std::vector<MacroObservation>>
MacroInputSnapshot::declarationInputs(std::string_view source) const {
  const std::lock_guard lock(mutex_);
  const auto it = declarations_.find(source);
  if (it == declarations_.end())
    return std::vector<MacroObservation>{};
  if (!it->second.complete)
    return std::nullopt;
  return it->second.observations;
}

void MacroInputSnapshot::record(
    const std::vector<MacroObservation> &observations,
    std::string_view source) {
  if (observations.empty())
    return;
  const std::lock_guard lock(mutex_);
  if (!source.empty())
    appendLocked(declarations_[std::string(source)], observations, false);
  recordLocked(observations);
}

void MacroInputSnapshot::recordLocked(
    const std::vector<MacroObservation> &observations) {
  for (auto &[id, capture] : captures_)
    if (capture.thread == std::this_thread::get_id())
      appendLocked(capture, observations, true);
}

void MacroInputSnapshot::appendLocked(
    Captured &capture, const std::vector<MacroObservation> &observations,
    bool mustReplay) {
  if (!capture.complete)
    return;
  for (const auto &observation : observations) {
    const auto *package = uniquePackageLocked(observation.package);
    const auto read = reads_.find({observation.package, observation.path});
    // Worker reads can be pending or cancelled. Only a successful
    // expansion with a committed observation can contribute evidence.
    if (!package || !validObservation(observation) || read == reads_.end() ||
        !sameObservation(read->second, observation) ||
        !hostInputs_.contains(
            hostInput(*package, observation.path, read->second)) ||
        (mustReplay && observation.path.starts_with("build/gti/"))) {
      capture.complete = false;
      break;
    }
    auto &saved = capture.observations;
    if (std::ranges::find(saved, observation) != saved.end())
      continue;
    if (saved.size() == MacroInputAccess::observationLimit) {
      capture.complete = false;
      break;
    }
    saved.push_back(observation);
  }
}

bool MacroInputSnapshot::matches(
    const std::vector<MacroObservation> &observations) const {
  const std::lock_guard lock(mutex_);
  return matchesLocked(observations, nullptr);
}

bool MacroInputSnapshot::matchesLocked(
    const std::vector<MacroObservation> &observations,
    std::vector<const MacroPackage *> *replayOwners) const {
  if (observations.size() > MacroInputAccess::observationLimit)
    return false;
  // Only real reads establish a snapshot. A rejected proof must not pin
  // speculative bytes, consume embed_bytes allowance, or reach the build
  // driver's quick freshness record. Use already-pinned bytes when present.
  const BuildInputs::Unnoted unnoted;
  MacroInputSnapshot trial(nullptr, replayOwners ? bytesRead_ : 0,
                           declarationGeneration_, forbiddenOutputTree_);
  for (const auto &observation : observations) {
    // Output tree reads may have a warning to replay. A fresh execution
    // still diagnoses them, but silently replaying preparation cannot.
    if (!validObservation(observation) ||
        (replayOwners && observation.path.starts_with("build/gti/")))
      return false;
    const auto *owner = uniquePackageLocked(observation.package);
    if (!owner || !owner->unreadable.empty())
      return false;
    const auto pinned = reads_.find({owner->identity, observation.path});
    const auto read = pinned == reads_.end()
                          ? trial.readLocked(*owner, observation.path)
                          : pinned->second;
    if (!sameObservation(read, observation))
      return false;
    if (replayOwners)
      replayOwners->push_back(owner);
  }
  return true;
}

bool MacroInputSnapshot::replay(
    const std::vector<MacroObservation> &observations) {
  const std::lock_guard lock(mutex_);
  std::vector<const MacroPackage *> observedPackages;
  if (!matchesLocked(observations, &observedPackages))
    return false;

  // The real read stamps the host input before consuming it. Recheck the
  // exact bytes in case a file changed after the non-publishing probe.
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
    if (sameObservation(result, observation))
      continue;
    for (const auto &read : newReads)
      reads_.erase(read);
    for (const auto &input : newInputs)
      hostInputs_.erase(input);
    bytesRead_ = previousBytes;
    return false;
  }
  recordLocked(observations);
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
