#pragma once

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/IR/Module.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lang::native_llvm {

// Dividing a program into units before optimization. A unit is compiled from
// its own bitcode alone, so what it may contain is the contract:
//
//   1. The definitions the program assigns to it (`UnitHomes`).
//   2. The body of each small function those reach through other small
//      functions, and of the generated code they need. Only a unit that holds
//      application code has bodies of that, and only there are the bodies of
//      library functions imports, which are inlined or called. The others are
//      internal copies. Whether one is small enough depends on its body and on
//      the functions it was reached through.
//   3. The value of each small immutable global they read.
//   4. A declaration of everything else they refer to, with the ABI it has
//      between object files however its own unit optimizes it.
//
// Two facts come from the rest of the program: which of the unit's private
// definitions another unit refers to, since those cannot become internal, and
// the targets `promoteGuardedDispatchCalls` found for a virtual call. The
// order of the definitions, the name of each copy and the numbers of failure
// sites follow from the list.

struct UnitHome {
  // The unit that holds the definition. Absent for code the compiler generates
  // for a type, which each unit that needs it gets a copy of.
  std::optional<unsigned> unit;
  // Whether the program compares the definition's address.
  bool identity = false;
  // Whether it was written to be compiled into its callers: a generic
  // instance, the standard library, a closure or generated code.
  bool shared = false;
  // Whether it is the application's own, which only units with some of that
  // copy. An edit to the application then leaves the others as they were.
  bool application = false;
};
using UnitHomes = llvm::function_ref<UnitHome(const llvm::GlobalValue &)>;

// What each unit of a module holds. The module's bitcode is written once, and
// each worker loads its own unit from that in its own context.
class OptimizedUnits final {
public:
  // Gives every definition a name that its unit can find it by.
  OptimizedUnits(llvm::Module &module, unsigned units, UnitHomes homes);

  // The bytes of the unit, written to bitcode, depend only on the contents
  // listed above.
  [[nodiscard]] std::unique_ptr<llvm::Module> load(llvm::StringRef bitcode,
                                                   llvm::LLVMContext &context,
                                                   unsigned unit,
      llvm::function_ref<void(llvm::Module &)> observeLoaded = {}) const;

  // Whether the unit holds application code, which imports library functions
  // instead of copying them.
  [[nodiscard]] bool imports(unsigned unit) const {
    return contents_[unit].application;
  }

  [[nodiscard]] bool applications() const { return applications_; }

  // What a library unit tells the application's, as bitcode: what LLVM found
  // out about each function they can call, and the body of each that is small
  // once simplified. Called at that point of the library unit's pipeline.
  [[nodiscard]] std::string shared(llvm::Module &unit, unsigned index) const;
  // What that depends on besides the unit's bitcode.
  [[nodiscard]] std::string sharedNames(unsigned index) const;
  // Adds that to an application unit.
  static void import(llvm::Module &unit,
                     llvm::ArrayRef<llvm::StringRef> shared);

  // About how much there is to compile.
  [[nodiscard]] std::size_t size(unsigned unit) const {
    return contents_[unit].instructions;
  }

private:
  enum class Role : unsigned char { Owned, Copied, Available };
  struct Entry {
    std::string name;
    Role role;
    bool internal;
  };
  struct Contents {
    std::vector<Entry> entries;
    // The table of the unit's failure sites, and where in it each one is.
    std::string artifact;
    llvm::DenseMap<unsigned, unsigned> sites;
    std::size_t instructions = 0;
    bool application = false;
  };
  // The unit's names for functions it copied, with the symbols of those.
  [[nodiscard]] std::vector<std::pair<std::string, llvm::StringRef>>
  callableCopies(unsigned index) const;

  std::vector<Contents> contents_;
  // Private definitions, which other units find by a hidden symbol.
  llvm::StringSet<> hidden_;
  // Functions that have a symbol for other units to call.
  llvm::StringSet<> callable_;
  bool applications_ = false;
};

} // namespace lang::native_llvm
