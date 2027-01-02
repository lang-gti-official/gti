#pragma once

#include "gti/failure.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace lang {

namespace mir_detail {
struct StagedProgramCodec;
}
class HirProgram;
class SourceManager;
class SourceGraph;

using FailureSiteId = std::uint32_t;

struct FailureArtifactIdentity {
  std::array<std::uint8_t, 32> bytes{};

  [[nodiscard]] bool isZero() const;
  [[nodiscard]] std::string hex() const;

  friend bool operator==(const FailureArtifactIdentity &,
                         const FailureArtifactIdentity &) = default;
};

struct FailureSourceDescriptor {
  SourceUnitId sourceUnit = 0;
  // Identifies the unit within this artifact.
  std::string logicalName;
  // What a message prints, where that is not the logical name: a unit of
  // another package has the name that its own package gives it.
  std::string packageName;

  [[nodiscard]] const std::string &printedName() const {
    return packageName.empty() ? logicalName : packageName;
  }

  friend bool operator==(const FailureSourceDescriptor &,
                         const FailureSourceDescriptor &) = default;
};

struct FailureSiteDescriptor {
  FailureSiteId id = 0;
  std::string logicalSource;
  // As in the source's descriptor.
  std::string packageSource;
  int line = 1;
  std::size_t start = 0;
  std::size_t end = 0;
  std::vector<DefinedFailureOutcome> outcomes;

  [[nodiscard]] const std::string &printedSource() const {
    return packageSource.empty() ? logicalSource : packageSource;
  }

  friend bool operator==(const FailureSiteDescriptor &,
                         const FailureSiteDescriptor &) = default;
};

struct FailureOriginAssignment {
  SourceUnitId sourceUnit = 0;
  std::size_t start = 0;
  std::size_t end = 0;
  int line = 1;
  std::vector<DefinedFailureOutcome> outcomes;
  FailureSiteId site = 0;

  friend bool operator==(const FailureOriginAssignment &,
                         const FailureOriginAssignment &) = default;
};

// Caller attribution admits a reported location; it does not authorize a call
// to originate a failure. Detector assignments above retain that separate role.
struct CallerLocationAssignment {
  CallerLocationOrigin origin;
  FailureSiteId site = 0;

  friend bool operator==(const CallerLocationAssignment &,
                         const CallerLocationAssignment &) = default;
};

// What native code needs to report the failures of one build.
struct FailureTable {
  FailureArtifactIdentity identity;
  std::vector<std::uint8_t> canonical;
  std::vector<FailureSiteDescriptor> sites;
};

// Source bytes that an edit moved without changing them.
struct MovedSource {
  std::string logicalSource;
  std::size_t start = 0;
  std::size_t end = 0;
  std::ptrdiff_t lines = 0;
  std::ptrdiff_t bytes = 0;
};

[[nodiscard]] inline FailureSiteDescriptor
movedFailureSite(FailureSiteDescriptor site,
                 const std::vector<MovedSource> &moved) {
  for (const auto &source : moved)
    if (source.logicalSource == site.logicalSource &&
        site.start >= source.start && site.start < source.end) {
      site.line += static_cast<int>(source.lines);
      site.start += static_cast<std::size_t>(source.bytes);
      site.end += static_cast<std::size_t>(source.bytes);
      break;
    }
  return site;
}

class FailureMetadata {
public:
  [[nodiscard]] const FailureArtifactIdentity &artifactIdentity() const {
    return identity;
  }

  [[nodiscard]] const std::vector<std::uint8_t> &descriptorBytes() const {
    return serialization;
  }

  [[nodiscard]] const std::vector<FailureSourceDescriptor> &
  sourceUnits() const {
    return sources;
  }

  // Logical source identities cover every loaded unit, including declarations
  // with no failure sites. Representation names must not depend on host paths.
  [[nodiscard]] const FailureSourceDescriptor *
  findSource(SourceUnitId id) const;

  [[nodiscard]] const std::vector<FailureSiteDescriptor> &sites() const {
    return siteTable;
  }

  [[nodiscard]] const std::vector<FailureOriginAssignment> &
  assignments() const {
    return originAssignments;
  }

  [[nodiscard]] const std::vector<CallerLocationAssignment> &
  callerAssignments() const {
    return callerLocationAssignments;
  }

  // Reporting permissions collected from checked caller-tracked operations;
  // these do not create local failure detectors or change call effects.
  [[nodiscard]] const std::vector<DefinedFailureOutcome> &
  callerOutcomes() const {
    return callerOutcomes_;
  }

  [[nodiscard]] const FailureSiteDescriptor *findSite(FailureSiteId id) const;

  [[nodiscard]] std::optional<FailureSiteId>
  siteFor(const DefinedFailureOrigin &origin) const;

  [[nodiscard]] std::optional<FailureSiteId>
  callerSiteFor(const CallerLocationOrigin &origin) const;

  friend bool operator==(const FailureMetadata &,
                         const FailureMetadata &) = default;

private:
  friend class FailureMetadataBuilder;
  friend struct mir_detail::StagedProgramCodec;

  FailureArtifactIdentity identity;
  std::vector<std::uint8_t> serialization;
  std::vector<FailureSourceDescriptor> sources;
  std::vector<FailureSiteDescriptor> siteTable;
  std::vector<FailureOriginAssignment> originAssignments;
  std::vector<CallerLocationAssignment> callerLocationAssignments;
  std::vector<DefinedFailureOutcome> callerOutcomes_;
};

struct FailureMetadataVerificationResult {
  std::vector<std::string> errors;

  [[nodiscard]] bool valid() const { return errors.empty(); }
};

[[nodiscard]] FailureMetadataVerificationResult
verifyFailureMetadata(const FailureMetadata &metadata);

struct FailureMetadataBuildResult {
  FailureMetadata metadata;
  std::vector<std::string> errors;

  [[nodiscard]] bool valid() const { return errors.empty(); }
};

class FailureMetadataBuilder {
public:
  class Session;
  [[nodiscard]] FailureMetadataBuildResult
  build(const SourceGraph &sourceGraph, const SourceManager &sources,
        const HirProgram &hir, const std::filesystem::path &entryPath) const;
};

} // namespace lang
