#pragma once
#include "gti/source_graph.h"
#include <functional>
#include <memory>

namespace lang {
struct CompileLimits;
// One load owns this index. Its entries are lexical facts only, including
// declarations from branches never admitted to the semantic symbol table.
class ProceduralInputs {
public:
  ProceduralInputs(const SourceGraph &, const SourceManager &,
                   std::vector<Diagnostic> &);
  ~ProceduralInputs();
  void registerUnit(SourceUnitId);
  struct Impl;

private:
  std::unique_ptr<Impl> impl;
  friend class ProceduralPrefix;
};

class ProceduralPrefix {
public:
  struct AmbiguousInput {};
  using Import = std::function<SourceUnitId(const std::vector<Token> &,
                                            std::size_t, bool)>;
  ProceduralPrefix(ProceduralInputs &, Import);
  ~ProceduralPrefix();
  void stageMember(SourceUnitId, const std::vector<Token> &, std::size_t begin,
                   std::size_t end);
  void includeMember(SourceUnitId);
  void advanceMembers(const CompileLimits &, const std::function<bool()> &);
  bool selectsSource(const std::vector<Token> &, std::size_t);

private:
  struct Impl;
  std::unique_ptr<Impl> impl;
};
} // namespace lang
