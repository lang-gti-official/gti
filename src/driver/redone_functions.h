#pragma once

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace lang::driver::detail {

// Why a function is among the edited ones. Without a reason, its own code
// changed.
struct RedoneCause {
  std::string reason;
  bool accepted = true;
  // The facts of checked code that the reason says changed, if it is about
  // such. One of them has to differ when the edit is accepted too.
  std::set<std::string> facts{};

  // Takes back a reason that was only true in an earlier round: none of its
  // facts is among those that still differ from the record in the last one.
  void confirm(const std::set<std::string> &changed);
};

// One function, constructor, destructor or lambda instance that an edited
// build checked and lowered from source.
struct RedoneFunction {
  std::string kind;
  // Its qualified name and where its declaration is.
  std::string name;
  std::string place;
  // Only its own edit, or a change to something it relies on, is accepted. Any
  // other reason is work that the build should have reused.
  std::string reason;
  bool accepted = false;
};

struct RedoneFunctions {
  std::vector<RedoneFunction> rows;
  // Unchanged bodies that were checked again because a macro or a constant may
  // run them at compile time. None of these is compiled again.
  std::vector<RedoneFunction> evaluated;
  std::size_t reused = 0;
  // How often the build checked the edited program before what it learned
  // stopped adding functions. Each round does the rows found so far again.
  int rounds = 0;

  [[nodiscard]] std::size_t unaccepted() const;
  // One line: the counts, each reason that is not accepted, and how many bodies
  // were checked to run at compile time.
  [[nodiscard]] std::string summary() const;
  // Every row, as tab-separated values.
  [[nodiscard]] std::string table() const;
};

} // namespace lang::driver::detail
