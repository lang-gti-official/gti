#pragma once

#include "gti/failure_metadata.h"

namespace lang {
// Bound to the immutable inputs of one frontend request. Only the logical
// source table is shared. Origins, caller sites and checks belong to each HIR.
class FailureMetadataBuilder::Session {
public:
  Session(const SourceGraph &graph, const SourceManager &manager,
          const std::filesystem::path &entry)
      : sourceGraph(graph), sources(manager), entryPath(entry) {}

  [[nodiscard]] bool matches(const SourceGraph &graph,
                             const SourceManager &manager,
                             const std::filesystem::path &entry) const {
    return &graph == &sourceGraph && &manager == &sources && entry == entryPath;
  }

  [[nodiscard]] FailureMetadataBuildResult build(const HirProgram &hir);

private:
  const SourceGraph &sourceGraph;
  const SourceManager &sources;
  std::filesystem::path entryPath;
  std::vector<FailureSourceDescriptor> sourceTable;
};
} // namespace lang
