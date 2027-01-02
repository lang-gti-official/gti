#pragma once

#include "gti/tracked_outputs.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lang::driver {

struct TrackedOutputPlan {
  // Stable per logical target and variant. Use a SHA-256 hex digest.
  std::string key;
  // The effective plan and implementation identities for this build.
  std::string effectivePlan;
  std::string toolchain;
  bool operator==(const TrackedOutputPlan &) const = default;
};

struct TrackedOutputEntry {
  std::string name;
  std::string owner;
  std::uint64_t size = 0;
  std::string digest;
  bool operator==(const TrackedOutputEntry &) const = default;
};

struct TrackedOutputPublication {
  TrackedOutputPlan plan;
  std::string generation;
  TrackedOutputEntry executable;
  std::vector<TrackedOutputProducerIdentity> producers;
  std::vector<TrackedOutputEntry> files;
  bool cacheHit = false;

  // The directory contains the immutable executable and a 'data' subtree.
  // Use readTrackedOutput for a verified read that is safe across writers.
  std::filesystem::path
  generationDirectory(const std::filesystem::path &root) const;
  std::filesystem::path executablePath(const std::filesystem::path &root) const;
};

// Validate the whole declared set to detect ownership collisions across
// producers, including portable case folding and directory conflicts.
std::optional<std::string>
validateTrackedOutputNames(std::span<const std::string> names);

// Verify every byte before reusing a current record. Missing, stale, or
// corrupt state is a cache miss. The caller must then evaluate the producer
// and pass its results to publishTrackedOutputs.
std::optional<TrackedOutputPublication> matchTrackedOutputPublication(
    const std::filesystem::path &root, const TrackedOutputPlan &plan,
    const std::filesystem::path &linkedExecutable,
    std::span<const TrackedOutputProducerIdentity> producers,
    std::span<const TrackedOutputEntry> declaredFiles);

// Publish a generation from a successfully linked executable and validated
// producer results. Reuse an existing generation only if the complete record
// and on-disk data match. Errors preserve the previous current record.
// The optional callback runs after the files are verified, with the plan
// write lock held. It must keep the publication store untouched and avoid
// reentering publication or lookup on this plan.
std::optional<TrackedOutputPublication> publishTrackedOutputs(
    const std::filesystem::path &root, const TrackedOutputPlan &plan,
    const std::filesystem::path &linkedExecutable,
    std::span<const TrackedOutputProducerIdentity> producers,
    std::span<const TrackedOutputFile> files, std::string &error,
    const std::function<bool(const TrackedOutputPublication &, std::string &)>
        &beforeCommit = {});

// Both readers resolve one current record and hold it for the operation.
// They create no directories, locks, or files.
std::optional<TrackedOutputPublication>
readTrackedOutputPublication(const std::filesystem::path &root,
                             std::string_view planKey, std::string &error);
std::optional<std::string> readTrackedOutput(const std::filesystem::path &root,
                                             std::string_view planKey,
                                             std::string_view name,
                                             std::string &error);

} // namespace lang::driver
