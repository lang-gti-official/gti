#pragma once

#include <memory>
#include <string_view>

namespace lang {
class FunctionDecl;
struct Token;

// A trace of observed query inputs. Missing edges cannot certify reuse.
class FunctionQueryReads {
public:
  FunctionQueryReads(const char *stage, const FunctionDecl &function,
                     std::string_view qualifiedName);
  ~FunctionQueryReads();
  FunctionQueryReads(const FunctionQueryReads &) = delete;
  FunctionQueryReads &operator=(const FunctionQueryReads &) = delete;

  static void observe(const char *kind, const Token &name);
  static void lookup(const Token &name);

private:
  struct State;
  std::unique_ptr<State> state_;
  static thread_local State *current_;
};
} // namespace lang
