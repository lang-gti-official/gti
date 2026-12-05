#include "function_query_reads.h"
#include "gti/ast.h"

#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

namespace lang {
namespace {
const char *traceDestination() {
  static const auto output = std::getenv("GTI_FUNCTION_QUERY_TRACE");
  return output && *output ? output : nullptr;
}
} // namespace

struct FunctionQueryReads::State {
  State *previous;
  const char *stage;
  const FunctionDecl &function;
  std::string qualified;
  std::set<std::tuple<std::string, std::string, std::size_t, std::string>>
      reads;
  std::set<std::string> names;
};

thread_local FunctionQueryReads::State *FunctionQueryReads::current_ = nullptr;

FunctionQueryReads::FunctionQueryReads(const char *stage,
                                       const FunctionDecl &function,
                                       std::string_view qualifiedName) {
  if (!traceDestination())
    return;
  observe("nested", function.name());
  state_ = std::make_unique<State>(
      State{current_, stage, function, std::string(qualifiedName), {}, {}});
  current_ = state_.get();
}

void FunctionQueryReads::observe(const char *kind, const Token &name) {
  if (current_)
    current_->reads.emplace(kind, name.source.text(), name.position,
                            name.lexeme);
}
void FunctionQueryReads::lookup(const Token &name) {
  if (current_)
    current_->names.insert(name.lexeme);
}
FunctionQueryReads::~FunctionQueryReads() {
  if (!state_)
    return;
  auto &s = *state_;
  current_ = s.previous;
  const auto &name = s.function.name();
  const auto *body = s.function.body().get();
  const auto extent = body ? body->extent() : std::nullopt;
  static std::mutex mutex;
  const std::lock_guard lock(mutex);
  static std::ofstream file(traceDestination(), std::ios::app);
  file << "query " << s.stage << ' ' << std::quoted(s.qualified) << ' '
       << std::quoted(std::string(name.source.text())) << ' ' << name.position
       << ' ' << (extent ? extent->start : 0) << ' '
       << (extent ? extent->end : 0) << '\n';
  for (const auto &[kind, source, offset, spelling] : s.reads)
    file << kind << ' ' << std::quoted(source) << ' ' << offset << ' '
         << std::quoted(spelling) << '\n';
  for (const auto &spelling : s.names)
    file << "lookup " << std::quoted(spelling) << '\n';
  file << "end\n";
}
} // namespace lang
