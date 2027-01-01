#pragma once

#include "gti/frontend.h"
#include "gti/instance_identities.h"
#include "gti/llvm_backend.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace lang::driver::detail {

// What compiled code assumes of data that it names rather than contains. An
// edit keeps the previous build's code and data, so none of it may differ.
struct ProgramData {
  // A datum of static or thread-local storage. Several can share an identity,
  // such as those of two blocks in one function.
  struct Datum {
    std::string file;
    // The function that declares it, by its source signature. Empty outside
    // the application's functions.
    std::string function;
    std::string name;
    // Empty if it cannot be compared.
    std::string facts;
    // In the program that this describes.
    SymbolId symbol = 0;
    // Whether each thread has its own. Only an edited program knows this.
    bool threadLocal = false;

    [[nodiscard]] std::string identity() const {
      return file + '\n' + function + '\n' + name;
    }
  };
  // In the order of their declarations.
  std::vector<Datum> storage;
  // The code that initializes static storage before `main`. Only a whole
  // program has all of it. `unknownCode` once an edit has changed what storage
  // there is.
  static constexpr std::string_view unknownCode = "-";
  std::string initializers;
  // What the dispatch table of each named polymorphic class selects.
  std::map<std::string, std::string> dispatch;

  // Fills `facts` from what the backend generated. Until then they hold what
  // only the frontend can describe.
  void describe(const std::vector<LlvmStorage> &,
                const PersistentInstanceIdentities &);

  // Whether a class of `current` has another table than here. An edit has only
  // some of the classes.
  [[nodiscard]] bool sameDispatch(const ProgramData &current) const;
  // The first difference between two whole programs. Empty if none.
  [[nodiscard]] std::string differs(const ProgramData &whole) const;
};

// The signature of the application's function that has this position in its
// file. Empty if none has.
using FunctionAt =
    std::function<std::string(const std::string &file, std::size_t position)>;

[[nodiscard]] ProgramData programData(const FrontendResult &,
                                      const PersistentInstanceIdentities &,
                                      const FunctionAt &);

// The body without where its code is written.
[[nodiscard]] MirBody withoutPlaces(MirBody);

} // namespace lang::driver::detail
