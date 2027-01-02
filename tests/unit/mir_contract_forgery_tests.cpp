// MIR and HIR verifier rejections of forged programs, which have no
// source-level form: a valid program's MIR (or HIR) is copied, one contract
// fact is corrupted, and the verifier must reject the result. Covers
// managed-thread, atomic and mutex intrinsic contracts, persistent storage
// and reference-valued pack inputs, native indirect calls, Expected lambda
// mappers, ephemeral carrier schedules, and the HIR plans of immediate void
// completions and bare returns. (Restored from the deleted
// managed_thread_tests.cpp, atomic_tests.cpp, mutex_tests.cpp,
// mir_persistent_storage_tests.cpp, native_callback_tests.cpp,
// expected_transform_error_tests.cpp, ephemeral_carrier_mir_tests.cpp and
// compiler_constexpr_tests.cpp, minimally adapted: whole test functions, so
// their source-level assertions run again beside the forgeries; their GTI
// sources are also tests/ui cases. Each namespace keeps its origin's helpers;
// the shared fixture helpers of compiler_test_fixture.h are at file scope.)
#include "../../src/compiler/mir_borrow_audits.h"
#include "../../src/compiler/mir_storage_effects.h"
#include "../llvm_backend_test_support.h"
#include "../lowered_program_test_support.h"
#include "../temporary_directory.h"
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/ast_printer.h"
#include "gti/backend.h"
#include "gti/binary_float.h"
#include "gti/driver/compilation.h"
#include "gti/executable_path.h"
#include "gti/format_config.h"
#include "gti/formatter.h"
#include "gti/frontend.h"
#include "gti/language_queries.h"
#include "gti/lexer.h"
#include "gti/llvm_backend.h"
#include "gti/lowered_program_builder.h"
#include "gti/lowered_program_printer.h"
#include "gti/mir_constant_evaluator.h"
#include "gti/mir_editor.h"
#include "gti/mir_effects.h"
#include "gti/mir_lowering.h"
#include "gti/mir_printer.h"
#include "gti/mir_verifier.h"
#include "gti/native_header.h"
#include "gti/optimizer.h"
#include "gti/parser.h"
#include "gti/semantic_analyzer.h"
#include "gti/source_loader.h"
#include "gti/standard_library.h"
#include "gti/support.h"
#include "unit_test.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

int failures = 0;

[[maybe_unused]] void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

[[maybe_unused]] bool containsMangledFunction(std::string_view text,
                                              std::string_view prefix,
                                              std::string_view sourceName,
                                              std::string_view suffix) {
  constexpr std::string_view legacyMarker = "__gti_fn_";
  constexpr std::string_view concreteMarker = "__gti_inst_";
  std::size_t search = 0;
  while (true) {
    const std::size_t legacy = text.find(legacyMarker, search);
    const std::size_t concrete = text.find(concreteMarker, search);
    const bool concreteName =
        concrete != std::string_view::npos &&
        (legacy == std::string_view::npos || concrete < legacy);
    const std::size_t function = concreteName ? concrete : legacy;
    if (function == std::string_view::npos) {
      return false;
    }
    const std::string_view marker =
        concreteName ? concreteMarker : legacyMarker;
    search = function + marker.size();
    if (function < prefix.size() ||
        text.substr(function - prefix.size(), prefix.size()) != prefix) {
      continue;
    }
    std::size_t tail = search;
    if (concreteName) {
      while (tail < text.size() && tail - search < 64 &&
             ((text[tail] >= '0' && text[tail] <= '9') ||
              (text[tail] >= 'a' && text[tail] <= 'f'))) {
        ++tail;
      }
      if (tail - search != 64) {
        continue;
      }
    } else {
      while (tail < text.size() && text[tail] >= '0' && text[tail] <= '9') {
        ++tail;
      }
      if (tail == search) {
        continue;
      }
    }
    if (tail >= text.size() || text[tail] != '_') {
      continue;
    }
    ++tail;
    if (text.substr(tail, sourceName.size()) != sourceName) {
      continue;
    }
    tail += sourceName.size();
    if (text.substr(tail, suffix.size()) == suffix) {
      return true;
    }
  }
}

[[maybe_unused]] std::unordered_set<std::string>
concreteBackendSymbols(std::string_view text, std::string_view marker,
                       std::string_view sourceName) {
  std::unordered_set<std::string> result;
  std::size_t search = 0;
  while ((search = text.find(marker, search)) != std::string_view::npos) {
    const std::size_t digest = search + marker.size();
    std::size_t tail = digest;
    while (tail < text.size() && tail - digest < 64 &&
           ((text[tail] >= '0' && text[tail] <= '9') ||
            (text[tail] >= 'a' && text[tail] <= 'f'))) {
      ++tail;
    }
    if (tail - digest == 64 && tail < text.size() && text[tail] == '_' &&
        text.substr(tail + 1, sourceName.size()) == sourceName) {
      const std::size_t end = tail + 1 + sourceName.size();
      result.emplace(text.substr(search, end - search));
    }
    search = digest;
  }
  return result;
}

// Analyzes a backend-neutral emission fixture and requires that it completes
// verified MIR lowering. Assert on the returned MIR/HIR/semantics, or on
// gti_test::llvmEmits for native emission.
[[maybe_unused]] lang::FrontendResult
analyzeEmissionFixture(std::string_view source,
                       lang::TargetInfo target = lang::TargetInfo::host()) {
  lang::FrontendResult frontend =
      lang::Frontend({.target = target})
          .analyze("compiler-emission-fixture.gti", std::string(source));
  expect(frontend.canGenerateCode(),
         "a semantically valid emission fixture should complete MIR "
         "lowering");
  if (!frontend.canGenerateCode()) {
    for (const lang::Diagnostic &diagnostic : frontend.diagnostics) {
      std::cerr << "Unexpected emission-fixture diagnostic: "
                << diagnostic.message << '\n';
    }
  } else {
    expect(lang::verifyMirProgram(frontend.mir).valid(),
           "an emission fixture should produce verified MIR");
  }
  return frontend;
}

[[maybe_unused]] bool hasDiagnostic(const lang::SemanticVisitor &semantic,
                                    const std::string &text) {
  for (const lang::SemanticDiagnostic &diagnostic : semantic.errors()) {
    if (diagnostic.message.find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

[[maybe_unused]] bool
hasDiagnostic(const std::vector<lang::Diagnostic> &diagnostics,
              const std::string &text) {
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    if (diagnostic.message.find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

[[maybe_unused]] bool
hasDiagnosticCode(const std::vector<lang::Diagnostic> &diagnostics,
                  const std::string &code) {
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    if (diagnostic.code == code) {
      return true;
    }
  }
  return false;
}

[[maybe_unused]] const lang::Diagnostic *
findDiagnosticByCode(const std::vector<lang::Diagnostic> &diagnostics,
                     const std::string &code) {
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    if (diagnostic.code == code) {
      return &diagnostic;
    }
  }
  return nullptr;
}

[[maybe_unused]] bool
hasDiagnosticAt(const std::vector<lang::Diagnostic> &diagnostics,
                std::string_view code, std::string_view source,
                std::size_t start, std::string_view reason) {
  const bool matched =
      std::any_of(diagnostics.begin(), diagnostics.end(),
                  [&](const lang::Diagnostic &diagnostic) {
                    const std::string_view actualSource =
                        diagnostic.primary.source;
                    const std::string actualFile =
                        std::filesystem::path(diagnostic.primary.source)
                            .filename()
                            .string();
                    return diagnostic.code == code &&
                           (actualSource == source || actualFile == source) &&
                           diagnostic.primary.start == start &&
                           diagnostic.message.find(reason) != std::string::npos;
                  });
  if (!matched) {
    std::cerr << "Expected diagnostic " << code << " at " << source << ':'
              << start << " containing '" << reason << "'.\n";
    for (const lang::Diagnostic &diagnostic : diagnostics) {
      std::cerr << "  found " << diagnostic.code << " at "
                << diagnostic.primary.source << ':' << diagnostic.primary.start
                << ": " << diagnostic.message << '\n';
    }
  }
  return matched;
}

[[maybe_unused]] bool
hasMirVerificationError(const lang::MirVerificationResult &result,
                        std::string_view reason) {
  return std::any_of(result.errors.begin(), result.errors.end(),
                     [&](const lang::MirVerificationError &error) {
                       return error.message.find(reason) != std::string::npos;
                     });
}

[[maybe_unused]] bool
hasRelatedDiagnostic(const std::vector<lang::Diagnostic> &diagnostics,
                     const std::string &text) {
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    for (const lang::RelatedDiagnostic &related : diagnostic.related) {
      if (related.message.find(text) != std::string::npos) {
        return true;
      }
    }
  }
  return false;
}

[[maybe_unused]] bool
hasDiagnosticHint(const std::vector<lang::Diagnostic> &diagnostics,
                  const std::string &text) {
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    for (const std::string &hint : diagnostic.hints) {
      if (hint.find(text) != std::string::npos) {
        return true;
      }
    }
  }
  return false;
}

[[maybe_unused]] std::size_t
countDiagnosticCode(const lang::SemanticVisitor &semantic,
                    const std::string &code) {
  std::size_t count = 0;
  for (const lang::SemanticDiagnostic &diagnostic : semantic.errors()) {
    if (diagnostic.code == code) {
      ++count;
    }
  }
  return count;
}

[[maybe_unused]] std::size_t
countDiagnosticCode(const std::vector<lang::Diagnostic> &diagnostics,
                    const std::string &code) {
  std::size_t count = 0;
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    if (diagnostic.code == code) {
      ++count;
    }
  }
  return count;
}

[[maybe_unused]] std::size_t
countDiagnosticContaining(const std::vector<lang::Diagnostic> &diagnostics,
                          const std::string &text) {
  return static_cast<std::size_t>(
      std::count_if(diagnostics.begin(), diagnostics.end(),
                    [&](const lang::Diagnostic &item) {
                      return item.message.find(text) != std::string::npos;
                    }));
}

[[maybe_unused]] std::filesystem::path standardLibraryPrelude() {
  return std::filesystem::path(__FILE__)
             .parent_path()
             .parent_path()
             .parent_path() /
         "stdlib/prelude.gti";
}

[[maybe_unused]] std::filesystem::path standardLibraryRoot() {
  return standardLibraryPrelude().parent_path();
}

[[maybe_unused]] lang::FrontendResult
analyzeTrustedPreludeFixture(const std::string &name, const std::string &source,
                             lang::FrontendOptions options = {}) {
  const std::filesystem::path entry =
      std::filesystem::temp_directory_path() / ("gti-trusted-" + name);
  const std::string entryKey =
      std::filesystem::weakly_canonical(entry).string();
  return lang::Frontend(std::move(options))
      .analyze(entry, source, {standardLibraryPrelude(), entry},
               {{entryKey, source}}, {standardLibraryRoot()});
}

[[maybe_unused]] lang::FrontendResult
analyzeTrustedMemoryFixture(const std::string &name, const std::string &source,
                            lang::FrontendOptions options = {}) {
  const auto entry = standardLibraryRoot() / "__trusted_tests__" /
                     std::filesystem::path(name).filename();
  const std::string body =
      "import std.memory; import \"../std/detail/memory_capabilities.gti\";\n" +
      source;
  return lang::Frontend(std::move(options))
      .analyze(entry, body, {standardLibraryPrelude(), entry},
               {{std::filesystem::weakly_canonical(entry).string(), body}},
               {standardLibraryRoot()});
}

[[maybe_unused]] lang::FrontendResult
analyzeTrustedStandalonePreludeFixture(const std::string &name,
                                       const std::string &source,
                                       lang::FrontendOptions options = {}) {
  const std::filesystem::path entry = std::filesystem::temp_directory_path() /
                                      ("gti-trusted-standalone-" + name);
  const std::string entryKey =
      std::filesystem::weakly_canonical(entry).string();
  return lang::Frontend(std::move(options))
      .analyze(entry, source, {entry}, {{entryKey, source}});
}

[[maybe_unused]] const lang::FunctionDecl *
findTopLevelFunction(const lang::Program &program, const std::string &name) {
  for (const lang::StmtPtr &declaration : program.declarations()) {
    const auto *function =
        dynamic_cast<const lang::FunctionDecl *>(declaration.get());
    if (function != nullptr && function->name().lexeme == name) {
      return function;
    }
  }
  return nullptr;
}

[[maybe_unused]] const lang::ClassDecl *
findTopLevelClass(const lang::Program &program, const std::string &name) {
  for (const lang::StmtPtr &declaration : program.declarations()) {
    const auto *classDecl =
        dynamic_cast<const lang::ClassDecl *>(declaration.get());
    if (classDecl != nullptr && classDecl->name().lexeme == name) {
      return classDecl;
    }
  }
  return nullptr;
}

[[maybe_unused]] const lang::ClassDecl *
findClassRecursive(const lang::StmtList &statements, const std::string &name) {
  for (const lang::StmtPtr &statement : statements) {
    const auto *classDecl =
        dynamic_cast<const lang::ClassDecl *>(statement.get());
    if (classDecl != nullptr && classDecl->name().lexeme == name) {
      return classDecl;
    }
    const auto *namespaceDecl =
        dynamic_cast<const lang::NamespaceDecl *>(statement.get());
    if (namespaceDecl != nullptr) {
      if (const lang::ClassDecl *nested =
              findClassRecursive(namespaceDecl->declarations(), name)) {
        return nested;
      }
    }
  }
  return nullptr;
}

[[maybe_unused]] const lang::VariableDecl *
findDirectLocal(const lang::FunctionDecl *function, const std::string &name) {
  if (function == nullptr || !function->body()) {
    return nullptr;
  }
  for (const lang::StmtPtr &statement : function->body()->statements()) {
    const auto *variable =
        dynamic_cast<const lang::VariableDecl *>(statement.get());
    if (variable != nullptr && variable->name().lexeme == name) {
      return variable;
    }
  }
  return nullptr;
}

[[maybe_unused]] std::string nonNullReferenceSource() {
  return R"(
struct Counter {
public:
  Counter() = default;
  mut int value = 0;
  void bump() mut { this.value += 1; }
};

int read(Counter& counter) { return counter.value; }
void increment(mut Counter& counter) { counter.bump(); }

int main() {
  mut Counter counter = Counter();
  mut Counter& writable = counter;
  increment(writable);
  Counter& read_only = counter;

  mut int value = 1;
  mut int& alias = value;
  alias += 2;
  if (read(read_only) == 1 and value == 3) {
    return 0;
  }
  return 1;
}
)";
}

struct NamedTest {
  std::string_view name;
  void (*run)();
};

} // namespace

namespace managed_thread {
namespace {

int failures = 0;

void expect(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

lang::TargetInfo concurrentTarget(bool threads = true) {
  lang::TargetInfo target = lang::TargetInfo::host();
  target.executionProfile = lang::ExecutionProfile::Concurrent;
  target.runtimeCapabilities.threads = threads;
  return target;
}

lang::FrontendResult analyze(std::string_view name, std::string source,
                             lang::TargetInfo target = concurrentTarget()) {
  lang::FrontendOptions options;
  options.target = std::move(target);
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend(std::move(options))
      .analyze(std::string(name), std::move(source),
               {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

std::string validProgram() {
  return R"(
import std.thread;
import std.memory;

class resource {
  int32_t value;
public:
  resource(int32_t value) : value(value) {}
  int32_t read() { return this.value; }
};

class class_task {
public:
  void operator()() { std::println("class read task"); }
  void operator()() mut { std::println("class mutable task"); }
  void operator()() && { std::println("class once task"); }
public:
  class_task() = default;
};

class fresh_task {
public:
  void operator()() { std::println("fresh class task"); }
public:
  fresh_task() = default;
};

int main() {
  auto first_started = std::thread::start(
      []() -> void { std::println("first task"); });
  if (!first_started.has_value()) { return 1; }
  std::thread first = std::move(first_started).value();
  mut std::thread moved = std::move(first);
  auto first_join = moved.join();
  if (!first_join.has_value() || moved.joinable()) { return 2; }

  auto owner = std::make_unique<resource>(42);
  auto second_started = std::thread::start(
      [owned = std::move(owner)]() -> void {
        std::println(owned->read());
      });
  if (!second_started.has_value()) { return 3; }
  mut std::thread second = std::move(second_started).value();
  auto second_join = second.join();
  if (!second_join.has_value()) { return 4; }

  class_task task = class_task();
  auto third_started = std::thread::start(std::move(task));
  if (!third_started.has_value()) { return 5; }
  mut std::thread third = std::move(third_started).value();
  auto third_join = third.join();
  if (!third_join.has_value()) { return 6; }

  {
    auto fourth_started = std::thread::start(fresh_task());
    if (!fourth_started.has_value()) { return 7; }
    std::thread fourth = std::move(fourth_started).value();
  }
  std::println("after automatic join");
  return 0;
}
)";
}

template <typename Function>
void forEachInstruction(lang::MirProgram &program, Function &&function) {
  auto visit = [&](lang::MirBody &body) {
    for (lang::MirBlock &block :
         const_cast<std::vector<lang::MirBlock> &>(body.blocks)) {
      for (lang::MirInstruction &instruction :
           const_cast<std::vector<lang::MirInstruction> &>(
               block.instructions)) {
        function(instruction);
      }
    }
  };
  visit(const_cast<lang::MirBody &>(program.module()));
  for (lang::MirFunctionInstance &instance :
       const_cast<std::vector<lang::MirFunctionInstance> &>(
           program.functionInstances())) {
    visit(instance.body);
  }
  for (lang::MirConstructorInstance &instance :
       const_cast<std::vector<lang::MirConstructorInstance> &>(
           program.constructorInstances())) {
    visit(instance.body);
  }
  for (lang::MirDestructorInstance &instance :
       const_cast<std::vector<lang::MirDestructorInstance> &>(
           program.destructorInstances())) {
    visit(instance.body);
  }
  for (lang::MirLambdaInstance &instance :
       const_cast<std::vector<lang::MirLambdaInstance> &>(
           program.lambdaInstances())) {
    visit(instance.body);
  }
}

lang::MirInstruction *findIntrinsic(lang::MirProgram &program,
                                    lang::IntrinsicKind kind) {
  lang::MirInstruction *found = nullptr;
  forEachInstruction(program, [&](lang::MirInstruction &instruction) {
    if (found == nullptr && instruction.intrinsic == kind) {
      found = &instruction;
    }
  });
  return found;
}

void testVerifierMutations() {
  const lang::FrontendResult frontend =
      analyze("managed-thread-verifier.gti", validProgram());
  if (!frontend.canGenerateCode()) {
    return;
  }

  lang::MirProgram missingCleanup = frontend.mir;
  bool corruptedActiveCapture = false;
  for (const auto &adapter : missingCleanup.threadTaskAdapters()) {
    if (!adapter.lambdaTarget)
      continue;
    auto *lambda = const_cast<lang::MirLambdaInstance *>(
        missingCleanup.findLambda(*adapter.lambdaTarget));
    if (!lambda || lambda->captureTypes.empty() ||
        !std::any_of(lambda->captureRequiresActiveCleanup.begin(),
                     lambda->captureRequiresActiveCleanup.end(),
                     [](bool active) { return active; }))
      continue;
    lambda->captureTypes.front() = lang::SemanticType::Unknown;
    corruptedActiveCapture = true;
    break;
  }
  const auto cleanupVerification = lang::verifyMirProgram(missingCleanup);
  expect(corruptedActiveCapture &&
             std::any_of(cleanupVerification.errors.begin(),
                         cleanupVerification.errors.end(),
                         [](const auto &error) {
                           return error.message ==
                                  "managed thread active task or result has no "
                                  "exact MIR cleanup recipe";
                         }),
         "MIR task adapter must reject active captures without an exact "
         "cleanup recipe");

  lang::MirProgram missing = frontend.mir;
  const_cast<std::vector<lang::MirThreadTaskAdapter> &>(
      missing.threadTaskAdapters())
      .clear();
  expect(!lang::verifyMirProgram(missing).valid(),
         "MIR should reject a missing task adapter inventory");

  lang::MirProgram stripped = frontend.mir;
  lang::MirInstruction *strippedSpawn =
      findIntrinsic(stripped, lang::IntrinsicKind::ThreadSpawn);
  if (strippedSpawn != nullptr) {
    strippedSpawn->threadTaskAdapter.reset();
  }
  const_cast<std::vector<lang::MirThreadTaskAdapter> &>(
      stripped.threadTaskAdapters())
      .clear();
  expect(strippedSpawn != nullptr && !lang::verifyMirProgram(stripped).valid(),
         "MIR should reject a spawn whose adapter reference and inventory row "
         "were both removed");

  lang::MirProgram duplicated = frontend.mir;
  auto &duplicateAdapters =
      const_cast<std::vector<lang::MirThreadTaskAdapter> &>(
          duplicated.threadTaskAdapters());
  duplicateAdapters.push_back(duplicateAdapters.front());
  expect(!lang::verifyMirProgram(duplicated).valid(),
         "MIR should reject a duplicated task adapter identity");

  lang::MirProgram reordered = frontend.mir;
  auto &reorderedAdapters =
      const_cast<std::vector<lang::MirThreadTaskAdapter> &>(
          reordered.threadTaskAdapters());
  std::swap(reorderedAdapters[0], reorderedAdapters[1]);
  expect(!lang::verifyMirProgram(reordered).valid(),
         "MIR should reject reordered adapter rows whose IDs no longer index "
         "them");

  lang::MirProgram retargeted = frontend.mir;
  auto &retargetedAdapters =
      const_cast<std::vector<lang::MirThreadTaskAdapter> &>(
          retargeted.threadTaskAdapters());
  retargetedAdapters.front().spawnInstruction = 0;
  expect(!lang::verifyMirProgram(retargeted).valid(),
         "MIR should reject an adapter detached from its exact spawn");

  lang::MirProgram missingEntry = frontend.mir;
  auto &missingEntryAdapters =
      const_cast<std::vector<lang::MirThreadTaskAdapter> &>(
          missingEntry.threadTaskAdapters());
  missingEntryAdapters.front().lambdaTarget.reset();
  missingEntryAdapters.front().functionTarget.reset();
  expect(!lang::verifyMirProgram(missingEntry).valid(),
         "MIR should reject a task adapter without its exact callable entry");

  lang::MirProgram forgedEntryCapability = frontend.mir;
  auto &forgedEntryAdapters =
      const_cast<std::vector<lang::MirThreadTaskAdapter> &>(
          forgedEntryCapability.threadTaskAdapters());
  forgedEntryAdapters.back().targetInvocation =
      lang::CallableInvocationCapability::Once;
  expect(!lang::verifyMirProgram(forgedEntryCapability).valid(),
         "MIR should reject a task adapter with a forged entry capability");

  lang::MirProgram forgedSpawn = frontend.mir;
  lang::MirInstruction *spawn =
      findIntrinsic(forgedSpawn, lang::IntrinsicKind::ThreadSpawn);
  if (spawn != nullptr) {
    spawn->synchronization.kind =
        lang::SynchronizationOperationKind::ThreadJoin;
  }
  expect(spawn != nullptr && !lang::verifyMirProgram(forgedSpawn).valid(),
         "MIR should reject forged spawn synchronization identity");

  lang::MirProgram forgedJoin = frontend.mir;
  lang::MirInstruction *join =
      findIntrinsic(forgedJoin, lang::IntrinsicKind::ThreadJoin);
  if (join != nullptr) {
    join->synchronization.kind = lang::SynchronizationOperationKind::None;
  }
  expect(join != nullptr && !lang::verifyMirProgram(forgedJoin).valid(),
         "MIR should reject a join without its synchronization record");

  const lang::LoweredProgram lowered = gti_test::lowerProgram(
      frontend, frontend.mir, frontend.mir, concurrentTarget());
  lang::LoweredProgram loweredMissing = lowered;
  auto &missingItems = const_cast<std::vector<lang::LoweredGeneratedItem> &>(
      loweredMissing.generatedItems());
  const auto missingItem =
      std::find_if(missingItems.begin(), missingItems.end(),
                   [](const lang::LoweredGeneratedItem &item) {
                     return item.identity.kind ==
                            lang::LoweredGeneratedItemKind::ThreadTaskAdapter;
                   });
  if (missingItem != missingItems.end()) {
    missingItems.erase(missingItem);
  }
  expect(!lang::verifyLoweredProgram(loweredMissing).empty(),
         "LoweredProgram should reject a missing generated task item");

  lang::LoweredProgram loweredReordered = lowered;
  auto &items = const_cast<std::vector<lang::LoweredGeneratedItem> &>(
      loweredReordered.generatedItems());
  std::vector<std::size_t> threadRows;
  for (std::size_t index = 0; index < items.size(); ++index) {
    if (items[index].identity.kind ==
        lang::LoweredGeneratedItemKind::ThreadTaskAdapter) {
      threadRows.push_back(index);
    }
  }
  if (threadRows.size() >= 2) {
    std::swap(items[threadRows[0]], items[threadRows[1]]);
  }
  expect(threadRows.size() >= 2 &&
             !lang::verifyLoweredProgram(loweredReordered).empty(),
         "LoweredProgram should reject reordered generated inventory");
}

} // namespace
} // namespace managed_thread

namespace atomic {
namespace {

int failures = 0;

void expect(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

[[maybe_unused]] lang::TargetInfo concurrentTarget(bool threads = true) {
  lang::TargetInfo target = lang::TargetInfo::host();
  target.executionProfile = lang::ExecutionProfile::Concurrent;
  target.runtimeCapabilities.threads = threads;
  return target;
}

lang::FrontendResult analyze(std::string_view name, std::string source,
                             lang::TargetInfo target = concurrentTarget()) {
  lang::FrontendOptions options;
  options.target = std::move(target);
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend(std::move(options))
      .analyze(std::string(name), std::move(source),
               {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

bool hasCode(const lang::FrontendResult &result, std::string_view code) {
  return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                     [&](const lang::Diagnostic &diagnostic) {
                       return diagnostic.code == code;
                     });
}

void printDiagnostics(const lang::FrontendResult &result) {
  for (const lang::Diagnostic &diagnostic : result.diagnostics) {
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  }
}

std::string fixtureSource(std::string_view name) {
  const std::filesystem::path path =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures" /
      name;
  std::ifstream input(path);
  return {std::istreambuf_iterator<char>(input),
          std::istreambuf_iterator<char>()};
}

template <typename Function>
void forEachInstruction(lang::MirProgram &program, Function &&function) {
  const auto visit = [&](lang::MirBody &body) {
    for (lang::MirBlock &block :
         const_cast<std::vector<lang::MirBlock> &>(body.blocks)) {
      for (lang::MirInstruction &instruction :
           const_cast<std::vector<lang::MirInstruction> &>(
               block.instructions)) {
        function(body, instruction);
      }
    }
  };
  visit(const_cast<lang::MirBody &>(program.module()));
  for (lang::MirFunctionInstance &instance :
       const_cast<std::vector<lang::MirFunctionInstance> &>(
           program.functionInstances())) {
    visit(instance.body);
  }
  for (lang::MirConstructorInstance &instance :
       const_cast<std::vector<lang::MirConstructorInstance> &>(
           program.constructorInstances())) {
    visit(instance.body);
  }
  for (lang::MirDestructorInstance &instance :
       const_cast<std::vector<lang::MirDestructorInstance> &>(
           program.destructorInstances())) {
    visit(instance.body);
  }
  for (lang::MirLambdaInstance &instance :
       const_cast<std::vector<lang::MirLambdaInstance> &>(
           program.lambdaInstances())) {
    visit(instance.body);
  }
}

lang::MirInstruction *findAtomic(lang::MirProgram &program,
                                 lang::IntrinsicKind kind) {
  lang::MirInstruction *found = nullptr;
  forEachInstruction(program,
                     [&](lang::MirBody &, lang::MirInstruction &instruction) {
                       if (found == nullptr && instruction.intrinsic == kind) {
                         found = &instruction;
                       }
                     });
  return found;
}

void testWrappingOperations() {
  auto target = lang::TargetInfo::host();
  target.runtimeCapabilities.threads = false;
  const auto frontend = analyze(
      "atomic-wrapping.gti", fixtureSource("llvm_atomic_wrapping.gti"), target);
  if (!frontend.canGenerateCode())
    printDiagnostics(frontend);
  expect(frontend.canGenerateCode(),
         "wrapping operations use exact integer storage without host threads");
  if (!frontend.canGenerateCode())
    return;
  for (auto intrinsic : {lang::IntrinsicKind::AtomicFetchAddWrapping,
                         lang::IntrinsicKind::AtomicFetchSubWrapping}) {
    for (int mutation = 0; mutation < 6; ++mutation) {
      auto invalid = frontend.mir;
      auto *operation = findAtomic(invalid, intrinsic);
      expect(operation != nullptr, "both wrapping operations reach MIR");
      if (!operation)
        continue;
      if (mutation == 0)
        operation->synchronization.order = lang::AtomicMemoryOrder::Count;
      if (mutation == 1)
        operation->parameterTypes.clear();
      if (mutation == 2)
        operation->operands[1].type = lang::SemanticType::Bool;
      if (mutation == 3)
        operation->operands[0].place = 0;
      if (mutation == 4)
        operation->result.reset();
      if (mutation == 5)
        operation->synchronization.kind =
            lang::SynchronizationOperationKind::AtomicLoad;
      expect(!lang::verifyMirProgram(invalid).valid(),
             "wrapping RMW rejects forged type/place/result/order contracts");
    }
  }
  for (const std::string body :
       {"std::atomic<bool> x{false}; x.fetch_add_wrapping(true);",
        "std::atomic<int> x{0}; x.fetch_sub_wrapping(uint64_t(1));",
        "std::atomic<int> x{0}; x.fetch_add_wrapping(1, 0);"}) {
    const auto invalid = analyze(
        "bad-wrapping.gti",
        "import std.atomic;\nint main() { " + body + " return 0; }", target);
    expect(!invalid.canGenerateCode() && !hasCode(invalid, "GTI-B0001"),
           "invalid wrapping calls reject in semantics");
  }
}

} // namespace
} // namespace atomic

namespace mutex {
namespace {

int failures = 0;

void expect(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

lang::TargetInfo concurrentTarget(bool threads = true) {
  lang::TargetInfo target = lang::TargetInfo::host();
  target.executionProfile = lang::ExecutionProfile::Concurrent;
  target.runtimeCapabilities.threads = threads;
  return target;
}

lang::FrontendResult analyze(std::string_view name, std::string source,
                             lang::TargetInfo target = concurrentTarget()) {
  lang::FrontendOptions options;
  options.target = std::move(target);
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend(std::move(options))
      .analyze(std::string(name), std::move(source),
               {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

std::string validProgram() {
  return R"(
import std.mutex;

std::mutex<int32_t> program_value{1};

int main() {
  {
    std::mutex_guard<int32_t> first = program_value.lock();
    mut std::mutex_guard<int32_t> moved = std::move(first);
    mut int32_t& current = moved.get();
    current = current + 1;
  }
  std::mutex_guard<int32_t> guard = program_value.lock();
  return guard.get() == 2 ? 0 : 1;
}
)";
}

template <typename Function>
void forEachInstruction(lang::MirProgram &program, Function &&function) {
  const auto visit = [&](lang::MirBody &body) {
    for (lang::MirBlock &block :
         const_cast<std::vector<lang::MirBlock> &>(body.blocks)) {
      for (lang::MirInstruction &instruction :
           const_cast<std::vector<lang::MirInstruction> &>(
               block.instructions)) {
        function(body, instruction);
      }
    }
  };
  visit(const_cast<lang::MirBody &>(program.module()));
  for (lang::MirFunctionInstance &instance :
       const_cast<std::vector<lang::MirFunctionInstance> &>(
           program.functionInstances())) {
    visit(instance.body);
  }
  for (lang::MirConstructorInstance &instance :
       const_cast<std::vector<lang::MirConstructorInstance> &>(
           program.constructorInstances())) {
    visit(instance.body);
  }
  for (lang::MirDestructorInstance &instance :
       const_cast<std::vector<lang::MirDestructorInstance> &>(
           program.destructorInstances())) {
    visit(instance.body);
  }
  for (lang::MirLambdaInstance &instance :
       const_cast<std::vector<lang::MirLambdaInstance> &>(
           program.lambdaInstances())) {
    visit(instance.body);
  }
}

[[maybe_unused]] lang::MirDropType *
findMutexDropRecipe(lang::MirProgram &program, lang::MirDropType &drop) {
  const lang::MirClassInstance *owner =
      drop.classInstance ? program.findClassInstance(*drop.classInstance)
                         : nullptr;
  if (owner != nullptr && owner->compilerCapability ==
                              lang::CompilerCapabilityTypeKind::MutexStorage) {
    return &drop;
  }
  for (lang::MirDropType &child : drop.aggregate) {
    if (lang::MirDropType *found = findMutexDropRecipe(program, child)) {
      return found;
    }
  }
  return nullptr;
}

lang::MirInstruction *findMutex(lang::MirProgram &program,
                                lang::IntrinsicKind kind) {
  lang::MirInstruction *found = nullptr;
  forEachInstruction(program,
                     [&](lang::MirBody &, lang::MirInstruction &instruction) {
                       if (found == nullptr && instruction.intrinsic == kind) {
                         found = &instruction;
                       }
                     });
  return found;
}

void testVerifierMutations() {
  const lang::FrontendResult frontend =
      analyze("mutex-verifier.gti", validProgram());
  if (!frontend.canGenerateCode()) {
    return;
  }

  lang::MirProgram wrongLock = frontend.mir;
  lang::MirInstruction *lock =
      findMutex(wrongLock, lang::IntrinsicKind::MutexLock);
  if (lock != nullptr) {
    lock->synchronization.kind =
        lang::SynchronizationOperationKind::MutexUnlock;
  }
  expect(lock != nullptr && !lang::verifyMirProgram(wrongLock).valid(),
         "MIR should reject a forged mutex lock operation identity");

  lang::MirProgram orderedUnlock = frontend.mir;
  lang::MirInstruction *unlock =
      findMutex(orderedUnlock, lang::IntrinsicKind::MutexUnlock);
  if (unlock != nullptr) {
    unlock->synchronization.order =
        lang::AtomicMemoryOrder::SequentiallyConsistent;
  }
  expect(unlock != nullptr && !lang::verifyMirProgram(orderedUnlock).valid(),
         "MIR should reject an atomic order attached to mutex unlock");

  lang::MirProgram strippedIntrinsic = frontend.mir;
  lang::MirInstruction *stripped =
      findMutex(strippedIntrinsic, lang::IntrinsicKind::MutexGuardRead);
  if (stripped != nullptr) {
    stripped->intrinsic = lang::IntrinsicKind::None;
  }
  expect(stripped != nullptr &&
             !lang::verifyMirProgram(strippedIntrinsic).valid(),
         "MIR should reject a guard loan detached from its private intrinsic");

  lang::MirProgram staleTrust = frontend.mir;
  lang::MirInstruction *read =
      findMutex(staleTrust, lang::IntrinsicKind::MutexGuardRead);
  bool changedTrust = false;
  if (read != nullptr) {
    forEachInstruction(staleTrust, [&](lang::MirBody &body,
                                       lang::MirInstruction &instruction) {
      if (&instruction == read) {
        body.compilerTrustedSynchronization = true;
        changedTrust = true;
      }
    });
  }
  expect(changedTrust && !lang::verifyMirProgram(staleTrust).valid(),
         "MIR should reject a stale trusted-synchronization marker on a "
         "guard-read body with no synchronization operation");
}

} // namespace
} // namespace mutex

namespace persistent_storage {
namespace {
lang::MirInstruction *findInstruction(lang::MirBody &body,
                                      lang::MirInstructionId id) {
  for (auto &block : body.blocks)
    for (auto &instruction : block.instructions)
      if (instruction.id == id)
        return &instruction;
  return nullptr;
}

lang::SymbolId symbol(const lang::FrontendResult &frontend,
                      std::string_view name) {
  for (const auto &record : frontend.semantics.database().symbols())
    if (record.name == name)
      return record.id;
  return 0;
}
void persistentTransferIsIndependentlyRejected() {
  const auto frontend =
      lang::Frontend().analyze("/tmp/gti-mir-persistent-storage/move.gti", R"(
thread_local mut int32_t value = 1;
int main() { return value; }
)");
  expect(frontend.canGenerateCode(), "persistent observation fixture is valid");
  if (!frontend.canGenerateCode())
    return;
  auto forged = frontend.mir;
  bool changed = false;
  for (const auto address : lang::enumerateMirBodyAddresses(forged)) {
    auto *body = lang::findMirBody(forged, address);
    if (address.kind != lang::MirBodyKind::Function)
      continue;
    for (auto &block : body->blocks)
      for (auto &instruction : block.instructions) {
        if (instruction.kind != lang::MirInstructionKind::Load ||
            instruction.operands.size() != 1)
          continue;
        auto &operand = instruction.operands.front();
        const auto *place = body->findPlace(operand.place);
        if (operand.kind == lang::MirOperandKind::Copy && place &&
            place->root == lang::MirPlaceRootKind::Symbol &&
            place->symbol == symbol(frontend, "value")) {
          instruction.kind = lang::MirInstructionKind::Move;
          operand.kind = lang::MirOperandKind::Move;
          changed = true;
        }
      }
  }
  expect(changed, "malformed fixture changes an actual persistent load");
  expect(!lang::verifyMirProgram(forged).valid(),
         "program verification rejects the malformed persistent move");
  const auto proof = lang::verifyMirPersistentStorageEffects(forged);
  expect(!proof.valid() &&
             std::any_of(proof.errors.begin(), proof.errors.end(),
                         [](const auto &error) {
                           return error.message.find(
                                      "destructively transferred") !=
                                  std::string::npos;
                         }),
         "independent storage proof rejects an unrepresented destructive "
         "transfer");
}

void foldHirProof() {
  const auto frontend = lang::Frontend().analyze(
      "/tmp/gti-mir-persistent-storage/fold-hir.gti", R"(
void touch<T>(mut int32_t& count, T& value) { count += 1; }
void folded<Args...>(mut int32_t& count, Args... args) {
  (touch(count, args), ...);
  (touch(count, args), ...);
}
int main() { mut int32_t count = 0; folded(count, 1, 2); return count - 4; }
)");
  expect(frontend.canGenerateCode(),
         "two unrelated user folds have ordinary concrete call plans");
  if (!frontend.canGenerateCode())
    return;
  lang::HirFunctionInstanceId owner = 0;
  std::vector<lang::HirValueId> folds;
  for (const auto &function : frontend.hir.functionInstances())
    for (const auto &value : function.body.values)
      if (value.kind == lang::HirValueKind::PackFold) {
        owner = function.id;
        folds.push_back(value.id);
      }
  expect(owner && folds.size() == 2,
         "typed expansion fixture has two exact fold owners");
  if (!owner || folds.size() != 2)
    return;
  for (int mutation = 0; mutation != 14; ++mutation) {
    auto forged = frontend.hir;
    auto &body =
        const_cast<lang::HirBody &>(forged.findFunctionInstance(owner)->body);
    auto *fold = const_cast<lang::HirValue *>(body.findValue(folds.front()));
    auto *call = const_cast<lang::HirValue *>(
        body.findValue(fold->packFoldElements.front().call));
    auto *prefix =
        const_cast<lang::HirValue *>(body.findValue(call->operands.front()));
    auto *element =
        const_cast<lang::HirValue *>(body.findValue(call->operands.back()));
    switch (mutation) {
    case 0:
      fold->packFoldElements.front().call = 0;
      break;
    case 1:
      fold->packFoldElements.front().call =
          body.findValue(folds.back())->packFoldElements.front().call;
      fold->operands[fold->packFoldArgument + 1] =
          fold->packFoldElements.front().call;
      break;
    case 2:
      fold->packFoldElements.back().call = fold->packFoldElements.front().call;
      fold->operands.back() = fold->packFoldElements.front().call;
      break;
    case 3:
      std::swap(fold->packFoldElements.front().call,
                fold->packFoldElements.back().call);
      std::swap(fold->operands[fold->packFoldArgument + 1],
                fold->operands.back());
      break;
    case 4:
      ++prefix->symbol;
      break;
    case 5:
      prefix->info.type = lang::SemanticType::Bool;
      break;
    case 6:
      call->callPlan->arguments.front().kind = lang::HirCallInputKind::Value;
      break;
    case 7:
      element->packElement = 2;
      break;
    case 8:
      element->info.type = lang::SemanticType::Bool;
      break;
    case 9:
      element->symbol = 0;
      break;
    case 10:
      element->operands.front() = fold->operands.front();
      break;
    case 11:
      element->info.access = lang::AccessMode::Mutable;
      break;
    case 12:
      element->info.traits.copyable = !element->info.traits.copyable;
      break;
    case 13:
      call->callPlan->arguments.front().kind =
          lang::HirCallInputKind::ReadBorrow;
      break;
    }
    if (mutation == 12) {
      expect(
          !lang::MirLowerer().lower(forged, frontend.failureMetadata).valid(),
          "pack-element traits must match independently resolved MIR types");
    } else {
      expect(!lang::verifyHirProgramPlans(frontend.semantics, forged).valid(),
             "HIR fold rejects a missing, substituted, duplicated, reordered "
             "or untyped expansion component");
    }
  }
}

void referenceValuedPackInputs() {
  const auto frontend = lang::Frontend().analyze(
      "/tmp/gti-mir-persistent-storage/reference-pack.gti", R"(
class Record { public: int value; Record(int value) : value(value) {} };
void consume<Values...>(Values... values) {}
void forward<Args...>(int tag, Args... args) { consume(args...); }
class Relay<R(Args...)> {
public:
  void forward(Args... args) { consume(args...); }
public:
  Relay() = default;
};
int main() {
  int value = 3;
  Record record{4};
  forward<int&>(0, value);
  forward<Record&>(0, record);
  mut int changed = 5;
  Relay<void(mut int&)> relay{};
  relay.forward(changed);
  return 0;
}
)");
  expect(frontend.canGenerateCode(),
         "unrelated scalar/class reference packs and readonly carriers of "
         "mutable references preserve ordinary forwarding");
  if (!frontend.canGenerateCode())
    return;
  std::size_t sharedStages = 0;
  std::size_t mutableStages = 0;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto *info = frontend.semantics.findFunction(function.declaration);
    if (!info || !info->declaration ||
        info->declaration->name().lexeme != "forward")
      continue;
    for (const auto &block : function.body.blocks)
      for (const auto &stage : block.instructions) {
        if (stage.kind != lang::MirInstructionKind::CallInput ||
            stage.info.type.kind != lang::SemanticType::Reference ||
            stage.operands.size() != 1)
          continue;
        const auto &operand = stage.operands.front();
        const auto *loan = operand.kind == lang::MirOperandKind::Loan
                               ? function.body.findLoan(operand.loan)
                               : nullptr;
        const auto *element =
            function.body.findPlace(loan ? loan->source : operand.place);
        const auto *type =
            element ? lang::mirConcretePackElementType(function.body, *element)
                    : nullptr;
        if (!type || type->kind != lang::SemanticType::Reference ||
            element->projections.size() != 1)
          continue;
        expect(type->arguments.size() == 1 &&
                   element->access == lang::AccessMode::ReadOnly,
               "reference forwarding retains an exact readonly pack carrier");
        if (stage.callInputKind == lang::HirCallInputKind::MutableBorrow) {
          ++mutableStages;
          expect(loan && loan->entry &&
                     loan->kind == lang::MirLoanKind::Parameter &&
                     loan->access == lang::AccessMode::Mutable &&
                     type->referenceAccess == lang::AccessMode::Mutable,
                 "a mutable pack referent requires its exact parameter loan");
          for (int mutation = 0; mutation != 2; ++mutation) {
            auto forged = frontend.mir;
            auto *body = lang::findMirBody(
                forged, {lang::MirBodyKind::Function, function.id});
            auto *changedStage = findInstruction(*body, stage.id);
            if (mutation == 0) {
              changedStage->operands.front().kind =
                  lang::MirOperandKind::BorrowWrite;
              changedStage->operands.front().place = element->id;
              changedStage->operands.front().loan = 0;
            } else if (loan) {
              body->loans[loan->id - 1].access = lang::AccessMode::ReadOnly;
            }
            expect(lang::rebuildMirValueUses(*body) &&
                       !lang::verifyMirProgram(forged).valid(),
                   "a readonly mutable-reference carrier cannot replace its "
                   "parameter loan with a forged place borrow or shared loan");
          }
          continue;
        }
        if (stage.callInputKind != lang::HirCallInputKind::ReadBorrow ||
            operand.kind != lang::MirOperandKind::BorrowRead)
          continue;
        ++sharedStages;
        for (int mutation = 0; mutation != 7; ++mutation) {
          auto forged = frontend.mir;
          auto *body = lang::findMirBody(
              forged, {lang::MirBodyKind::Function, function.id});
          auto &changed = body->places[element->id - 1];
          auto *changedStage = findInstruction(*body, stage.id);
          if (mutation == 0)
            changed.type.arguments.front() = lang::SemanticType::UInt16;
          if (mutation == 1)
            changed.access = lang::AccessMode::Mutable;
          if (mutation == 2)
            changed.projections.front().constantIndex = 1;
          if (mutation == 3) {
            for (const auto &place : body->places)
              if (place.root == lang::MirPlaceRootKind::Binding &&
                  place.projections.empty() &&
                  place.type == lang::SemanticType::Int32)
                changed.binding = place.binding;
            expect(changed.binding != element->binding,
                   "pack-owner mutation selects a distinct scalar binding");
          }
          if (mutation == 4)
            changed.projections.front().kind = lang::MirProjectionKind::Index;
          if (mutation == 5) {
            for (auto &place : body->places)
              if (place.root == lang::MirPlaceRootKind::Binding &&
                  place.binding == element->binding &&
                  place.projections.empty())
                place.type.arguments.front().arguments.front() =
                    lang::SemanticType::UInt16;
            changed.type.arguments.front() = lang::SemanticType::UInt16;
            expect(lang::mirConcretePackElementType(*body, changed) != nullptr,
                   "coherent pack retagging still cannot alter the selected "
                   "reference parameter's physical width");
          }
          if (mutation == 6) {
            changedStage->callInputKind = lang::HirCallInputKind::MutableBorrow;
            changedStage->info.type.referenceAccess = lang::AccessMode::Mutable;
            changedStage->operands.front().kind =
                lang::MirOperandKind::BorrowWrite;
            changedStage->operands.front().type = changedStage->info.type;
          }
          expect(lang::rebuildMirValueUses(*body) &&
                     !lang::verifyMirProgram(forged).valid(),
                 "reference-valued pack inputs reject wrong element types, "
                 "access, indices, owners, ordinary-index disguises and "
                 "coherent width or mutable-access substitutions");
        }
      }
  }
  expect(sharedStages == 2 && mutableStages == 1,
         "pack forwarding exercises two physical shared references and one "
         "mutable referent behind its readonly carrier");
}
} // namespace
} // namespace persistent_storage

namespace native_callback {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

void printDiagnostics(const lang::FrontendResult &result) {
  for (const lang::Diagnostic &diagnostic : result.diagnostics) {
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  }
}

bool hasCode(const lang::FrontendResult &result, std::string_view code) {
  return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                     [&](const lang::Diagnostic &diagnostic) {
                       return diagnostic.code == code;
                     });
}

// The shipped backend accepts the verified program; reports why it did not.
bool emitsNative(const lang::FrontendResult &frontend,
                 const lang::TargetInfo &target = lang::TargetInfo::host()) {
  std::string error;
  const bool emitted = gti_test::llvmEmits(
      frontend, lang::OptimizationLevel::O0, target, &error);
  if (!emitted)
    std::cerr << "native emission: " << error << '\n';
  return emitted;
}

lang::FrontendResult
analyze(std::string_view name, std::string source,
        std::optional<lang::ExecutionProfile> profile = std::nullopt) {
  lang::FrontendOptions options;
  if (profile) {
    options.target.executionProfile = *profile;
    options.target.runtimeCapabilities.threads = true;
  }
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend(std::move(options))
      .analyze(std::string(name), std::move(source),
               {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

void expectCallbackFailure(std::string_view name, std::string source) {
  const lang::FrontendResult result = analyze(name, std::move(source));
  expect(!result.canGenerateCode() && hasCode(result, "GTI-S2076"),
         std::string(name) +
             " should be rejected by the native callback semantic boundary");
}
void testNativeIndirectVerificationAndQueries() {
  const std::string source = R"(
using Combine = (int32_t, int32_t) -> int32_t;
extern "C" { Combine obtain(); }
int main() {
  unsafe {
    Combine callback = obtain();
    return callback(2, 3);
  }
}
)";
  const auto frontend = analyze("native-indirect-contract.gti", source);
  if (!frontend.canGenerateCode()) {
    printDiagnostics(frontend);
    expect(false, "native indirect contract fixture must complete lowering");
    return;
  }
  const lang::LanguageQueries queries;
  const auto callOffset = source.rfind("callback(2, 3)");
  const auto hover =
      queries.hover(frontend, frontend.sourceGraph.entryUnit(), callOffset);
  const auto signature = queries.signatureHelp(
      frontend, frontend.sourceGraph.entryUnit(), callOffset + 12);
  const auto definition = queries.definition(
      frontend, frontend.sourceGraph.entryUnit(), callOffset);
  expect(hover &&
             hover->signature == "unsafe int32_t callback(int32_t, int32_t)" &&
             signature && signature->activeParameter == 1 &&
             signature->parameterLabels.size() == 2 && definition &&
             definition->target.start == source.find("callback ="),
         "native call queries must retain the signature and underlying "
         "callback binding identity");
  std::size_t calls = 0;
  for (const auto &function : frontend.mir.functionInstances()) {
    for (const auto &block : function.body.blocks) {
      for (const auto &instruction : block.instructions) {
        if (!instruction.nativeCalleeType)
          continue;
        ++calls;
        expect(lang::isMirNativeIndirectCall(frontend.mir, function.body,
                                             instruction),
               "native call must satisfy the shared exact MIR contract");
        const auto effect = lang::effects(frontend.mir, instruction);
        expect(!effect.speculatable && !effect.removableWhenUnused &&
                   !effect.reorderable && effect.readsUnknownMemory &&
                   effect.writesUnknownMemory,
               "native address invocation must retain conservative foreign "
               "effects rather than a guessed GTI body summary");
        for (int mutation = 0; mutation < 10; ++mutation) {
          auto forged = frontend.mir;
          auto &functions =
              const_cast<std::vector<lang::MirFunctionInstance> &>(
                  forged.functionInstances());
          for (auto &changedFunction : functions) {
            if (changedFunction.id != function.id)
              continue;
            for (auto &changedBlock : changedFunction.body.blocks) {
              for (auto &changed : changedBlock.instructions) {
                if (changed.id != instruction.id)
                  continue;
                switch (mutation) {
                case 0:
                  changed.nativeCalleeType.reset();
                  break;
                case 1:
                  changed.unsafeOperation = lang::UnsafeOperationKind::None;
                  break;
                case 2:
                  changed.receiver.reset();
                  break;
                case 3:
                  changed.functionTarget = function.id;
                  break;
                case 4:
                  changed.parameterTypes[0] = lang::SemanticType::Int64;
                  break;
                case 5:
                  changed.info.type = lang::SemanticType::Int64;
                  break;
                case 6:
                  changed.receiver->type = lang::SemanticType::Int32;
                  break;
                case 7:
                  changed.callSite = 0;
                  break;
                case 8:
                  changed.definedFailure.propagation =
                      lang::FailurePropagationKind::Callable;
                  break;
                case 9:
                  changed.operands[0] = *changed.receiver;
                  break;
                }
              }
            }
          }
          expect(!lang::verifyMirProgram(forged).valid(),
                 "forged native invocation identity/signature/permission "
                 "must fail MIR verification");
        }
      }
    }
  }
  expect(calls == 1, "fixture must exercise one exact native indirect call");
  const auto lowered = gti_test::lowerOptimizedProgram(frontend);
  bool verifiedBodies = lang::verifyLoweredProgram(lowered).empty();
  for (const auto &function : frontend.mir.functionInstances())
    verifiedBodies =
        verifiedBodies &&
        (function.definitionKind != lang::MirDefinitionKind::Source ||
         function.body.blocks.empty() ||
         lowered.findBody({lang::MirBodyKind::Function, function.id}) !=
             nullptr);
  expect(verifiedBodies && emitsNative(frontend),
         "native invocation must be emitted through verified production MIR");

  const auto unsafeMissing = analyze("native-safe-call.gti", R"(
using Unary = (int32_t) -> int32_t;
int main() { Unary callback = nullptr; return callback(7); }
)");
  expect(!unsafeMissing.canGenerateCode() &&
             hasCode(unsafeMissing, "GTI-S2055"),
         "scalar-only indirect native calls still require lexical unsafe");
  const auto arity = analyze("native-arity.gti", R"(
using Unary = (int32_t) -> int32_t;
int main() { Unary callback = nullptr; unsafe { return callback(); } }
)");
  expect(!arity.canGenerateCode() && hasCode(arity, "GTI-S2005"),
         "native invocation arity is established before MIR");
  expectCallbackFailure("native-generic-arguments.gti", R"(
using Unary = (int32_t) -> int32_t;
int main() { Unary callback = nullptr; unsafe { return callback<int32_t>(7); } }
)");
}

} // namespace
} // namespace native_callback

namespace expected_transform {
namespace {
int failures = 0;

void expect(bool condition, std::string_view message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

// The shipped backend accepts the verified program and emits native code.
void expectNativeEmission(const lang::FrontendResult &frontend,
                          std::string_view message) {
  std::string error;
  const bool emitted = gti_test::llvmEmits(
      frontend, lang::OptimizationLevel::O0, lang::TargetInfo::host(), &error);
  expect(emitted, error.empty() ? std::string(message)
                                : std::string(message) + ": " + error);
}

lang::FrontendResult analyze(const std::string &source) {
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  return lang::Frontend().analyze("transform_error.gti", source,
                                  {library / "prelude.gti"}, {}, {library});
}

void testLambdaMappers() {
  const auto result = analyze(R"(
enum class Error { bad = 7 };
expected<int, Error> read(bool fail) {
  if (fail) { return unexpected(Error::bad); }
  return 42;
}
expected<int, int> mapped(bool fail) {
  return read(fail).transform_error(([](Error error) -> int { return error == Error::bad ? 7 : 0; }));
}
int main() {
  int offset = 3;
  auto mapper = [offset](Error error) -> int { return (error == Error::bad ? 7 : 0) + offset; };
  auto first = read(true).transform_error(mapper);
  auto second = read(false).transform_error([owned = std::move(offset)](Error error) -> int {
    return (error == Error::bad ? 7 : 0) + owned;
  });
  return first.error() + second.value() - 52;
}
)");
  if (!result.canGenerateCode()) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  }
  expect(result.canGenerateCode(),
         "literal and named capturing lambda mappers lower");
  if (!result.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(result.mir).valid(),
         "lambda mapper MIR verifies");
  expect(lang::verifyHirProgramPlans(result.semantics, result.hir).valid(),
         "eager lambda inputs retain the selected source order");
  // A lambda mapper is an ordinary argument of the source member, staged
  // before the call through its exact MIR call input.
  unsigned eagerPlans = 0;
  for (const auto &function : result.mir.functionInstances()) {
    for (const auto &block : function.body.blocks) {
      for (const auto &instruction : block.instructions) {
        const auto *target =
            instruction.kind == lang::MirInstructionKind::Call &&
                    instruction.functionTarget
                ? result.hir.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        const auto &mapperType = instruction.operands.empty()
                                     ? lang::SemanticType::Unknown
                                     : instruction.operands.front().type;
        if (!target || !target->source ||
            target->source->name().lexeme != "transform_error" ||
            instruction.operands.size() != 1 ||
            mapperType.kind != lang::SemanticType::Reference ||
            mapperType.arguments.size() != 1 ||
            mapperType.arguments.front().kind != lang::SemanticType::Lambda)
          continue;
        const lang::MirInstruction *stage = nullptr;
        for (const auto &candidateBlock : function.body.blocks)
          for (const auto &candidate : candidateBlock.instructions)
            if (candidate.kind == lang::MirInstructionKind::CallInput &&
                candidate.result &&
                *candidate.result == instruction.operands.front().value)
              stage = &candidate;
        if (!stage)
          continue;
        ++eagerPlans;
        for (unsigned mutation = 0; mutation < 2; ++mutation) {
          auto malformed = result.mir;
          auto *changed = const_cast<lang::MirFunctionInstance *>(
              malformed.findFunctionInstance(function.id));
          for (auto &changedBlock : changed->body.blocks)
            for (auto &candidate : changedBlock.instructions) {
              if (mutation == 0 && candidate.id == stage->id)
                candidate.callInputIndex = 1;
              if (mutation == 1 && candidate.id == instruction.id)
                candidate.operands.clear();
            }
          expect(!lang::verifyMirProgram(malformed).valid(),
                 "MIR rejects a misplaced or detached lambda mapper input");
        }
      }
    }
  }
  expect(eagerPlans == 3,
         "all three lambda mappings have verified eager plans");
  unsigned calls = 0;
  for (const auto &function : result.mir.functionInstances()) {
    for (const auto &block : function.body.blocks) {
      for (const auto &instruction : block.instructions) {
        if (!instruction.lambdaTarget ||
            instruction.kind != lang::MirInstructionKind::Call)
          continue;
        ++calls;
        for (unsigned mutation = 0; mutation < 4; ++mutation) {
          auto malformed = result.mir;
          auto *changed = const_cast<lang::MirFunctionInstance *>(
              malformed.findFunctionInstance(function.id));
          for (auto &changedBlock : changed->body.blocks)
            for (auto &candidate : changedBlock.instructions)
              if (candidate.id == instruction.id) {
                if (mutation == 0)
                  candidate.lambdaTarget = 999999;
                else if (mutation == 1)
                  candidate.receiver.reset();
                else if (mutation == 2)
                  candidate.parameterTypes = {lang::SemanticType::Bool};
                else
                  candidate.definedFailure.propagation =
                      lang::FailurePropagationKind::DirectCall;
              }
          expect(!lang::verifyMirProgram(malformed).valid(),
                 "lambda mapping rejects forged target, environment and "
                 "signature or callable failure propagation");
        }
      }
    }
  }
  expect(calls == 3, "all three mappers use exact lambda calls");
  expectNativeEmission(
      result, "lambda mapping emits through the production MIR backend");
}
} // namespace
} // namespace expected_transform

namespace ephemeral_carrier {
namespace {

const std::string declarations = R"gti(
struct Counter { mut int value = 4;  public: Counter() = default; };
class Service {
  mut Counter& counter;
public:
  Service(mut Counter& source) : counter(source) {}
  int read() { return this.counter.value; }
  void advance(int amount) mut { this.counter.value += amount; }
};
Service service(mut Counter& source) { return Service(source); }
class Group {
  Counter& input;
  mut Counter& left;
  mut Counter& right;
public:
  Group(Counter& source, mut Counter& a, mut Counter& b)
      : input(source), left(a), right(b) {}
  void advance(int amount) mut {
    this.left.value += amount;
    this.right.value += this.input.value;
  }
};
int amount(int divisor) { return 4 / divisor; }
mut Counter global_owner{};
class Trace {
  int divisor;
public:
  Trace(int value) : divisor(value) {}
  ~Trace() { int result = 1 / this.divisor; }
};
class FallibleService {
  mut Counter& counter;
  Trace lifetime;
public:
  FallibleService(mut Counter& source, int divisor)
      : counter(source), lifetime(Trace(1)) { int result = 1 / divisor; }
  int read() { return this.counter.value; }
};
int conditional(mut Counter& owner, bool take) {
  int result = take ? service(owner).read() : 0;
  return result;
}
expected<int, int> maybe_amount(bool fail) {
  if (fail) { return unexpected(7); }
  return 2;
}
expected<int, int> expected_call(mut Counter& owner, bool fail) {
  service(owner).advance(?maybe_amount(fail));
  return owner.value;
}
)gti";

lang::FrontendResult analyze(const std::string &body) {
  return lang::Frontend().analyze(
      "ephemeral-carrier-mir.gti",
      declarations + "\nint main() {\nmut Counter decoy{}; decoy.value = 1;\n" +
          body + "\n}\n",
      {standardLibraryPrelude()}, {}, {standardLibraryRoot()});
}

void checkConstructorRollbackMutations() {
  const auto frontend = analyze(
      "mut Counter owner{}; int result = FallibleService(owner, 0).read(); "
      "return result;");
  expect(frontend.canGenerateCode(),
         "constructor rollback mutation seed verifies");
  if (!frontend.canGenerateCode())
    return;
  // Only the identical code shows that a moved or missing end is harmless: the
  // lifetime check finds the last use itself.
  const auto harmless = [&](const lang::MirConstructorInstance &changed,
                            const lang::MirBody &body, const char *what) {
    auto forged = frontend.mir;
    *lang::findMirBody(forged, {lang::MirBodyKind::Constructor, changed.id}) =
        body;
    return gti_test::refusedOrWithoutEffect(frontend, forged, what);
  };
  bool checkedMissing = false;
  bool checkedEarly = false;
  bool checkedSuccess = false;
  for (const auto &constructor : frontend.mir.constructorInstances()) {
    const auto &body = constructor.body;
    for (const auto &loan : body.loans) {
      if (loan.kind != lang::MirLoanKind::Stored || !loan.escapes ||
          loan.storedField == 0)
        continue;
      for (const auto &block : body.blocks) {
        for (const auto &instruction : block.instructions) {
          if (instruction.kind != lang::MirInstructionKind::EndBorrow ||
              instruction.loan != loan.id)
            continue;
          auto missing = body;
          auto &instructions = missing.blocks[block.id - 1].instructions;
          std::erase_if(instructions, [&](const auto &value) {
            return value.id == instruction.id;
          });
          expect(harmless(constructor, missing, "missing end"),
                 "failed construction cannot export a stored dependency");
          checkedMissing = true;
          for (const auto &targetBlock : body.blocks) {
            if (targetBlock.activeFailure != 0) {
              const auto rollback = std::find_if(
                  targetBlock.instructions.begin(),
                  targetBlock.instructions.end(), [&](const auto &value) {
                    const auto *drop = value.lifecycle.size() == 1
                                           ? body.findDropObligation(
                                                 value.lifecycle.front().source)
                                           : nullptr;
                    return value.kind == lang::MirInstructionKind::Drop &&
                           drop != nullptr &&
                           drop->kind == lang::MirDropObligationKind::
                                             ConstructionRollback;
                  });
              if (rollback == targetBlock.instructions.end())
                continue;
              auto early = missing;
              auto &earlyInstructions =
                  early.blocks[targetBlock.id - 1].instructions;
              const auto position = std::find_if(
                  earlyInstructions.begin(), earlyInstructions.end(),
                  [&](const auto &value) { return value.id == rollback->id; });
              earlyInstructions.insert(position, instruction);
              expect(
                  harmless(constructor, early, "early end"),
                  "stored dependency survives every armed subobject rollback");
              checkedEarly = true;
            } else if (targetBlock.terminator.kind ==
                       lang::MirTerminatorKind::Return) {
              auto success = missing;
              success.blocks[targetBlock.id - 1].instructions.push_back(
                  instruction);
              expect(
                  harmless(constructor, success, "end at success"),
                  "successful constructor must export its stored dependency");
              checkedSuccess = true;
            }
          }
        }
      }
    }
  }
  expect(checkedMissing && checkedEarly && checkedSuccess,
         "constructor lifetime mutations cover failure, rollback, and "
         "publication");
}

void checkForbiddenResultMutation() {
  const auto frontend =
      lang::Frontend().analyze("ephemeral-carrier-result.gti", R"gti(
struct Owner { int value = 4;  public: Owner() = default; };
class View {
  Owner& owner;
public:
  View(Owner& source) : owner(source) {}
  int read() { return this.owner.value; }
  int* pointer() { return nullptr; }
};
int main() {
  Owner owner{};
  { View named{owner}; [[discard]] named.pointer(); }
  [[discard]] View(owner).read();
  return 0;
}
)gti");
  expect(frontend.canGenerateCode(),
         "named carrier raw-result mutation seed verifies");
  if (!frontend.canGenerateCode())
    return;
  const auto rawTarget = std::find_if(
      frontend.mir.functionInstances().begin(),
      frontend.mir.functionInstances().end(), [](const auto &function) {
        return function.owner &&
               function.returnType.kind == lang::SemanticType::RawPointer;
      });
  expect(rawTarget != frontend.mir.functionInstances().end(),
         "mutation seed retains a valid named-only raw-result target");
  if (rawTarget == frontend.mir.functionInstances().end())
    return;
  bool checked = false;
  for (const auto &function : frontend.mir.functionInstances()) {
    for (const auto &block : function.body.blocks) {
      for (const auto &call : block.instructions) {
        if (call.kind != lang::MirInstructionKind::Call || !call.receiver ||
            call.receiver->kind != lang::MirOperandKind::Value || !call.result)
          continue;
        const auto *value = function.body.findValue(call.receiver->value);
        if (value == nullptr)
          continue;
        const auto *stageBlock =
            function.body.findBlock(value->definitionBlock);
        const auto stage = std::find_if(
            stageBlock->instructions.begin(), stageBlock->instructions.end(),
            [&](const auto &instruction) {
              return instruction.id == value->definition &&
                     instruction.kind == lang::MirInstructionKind::CallInput &&
                     instruction.callInputRole ==
                         lang::MirCallInputRole::Receiver &&
                     instruction.callInputKind ==
                         lang::HirCallInputKind::ReadTemporaryBorrow &&
                     instruction.info.traits.containsBorrowedState;
            });
        if (stage == stageBlock->instructions.end())
          continue;
        auto malformed = frontend.mir;
        auto *instance = const_cast<lang::MirFunctionInstance *>(
            malformed.findFunctionInstance(function.id));
        auto &instructions = instance->body.blocks[block.id - 1].instructions;
        auto &changed = *std::find_if(
            instructions.begin(), instructions.end(),
            [&](const auto &instruction) { return instruction.id == call.id; });
        changed.functionTarget = rawTarget->id;
        changed.info.type = rawTarget->returnType;
        changed.info.traits = lang::semanticTraits(rawTarget->returnType);
        instance->body.values[*changed.result - 1].info = changed.info;
        expect(lang::verifyMirBody(instance->body).valid(),
               "forged raw-result call remains body-local well typed");
        const auto verification = lang::verifyMirProgram(malformed);
        expect(
            std::any_of(
                verification.errors.begin(), verification.errors.end(),
                [&](const auto &error) {
                  return error.owner == function.id &&
                         error.instruction == call.id &&
                         error.message.find(
                             "temporary receiver input does not match") !=
                             std::string::npos;
                }),
            "program verification rejects a raw result from an ephemeral "
            "borrowed receiver even when the exact target is otherwise valid");
        checked = true;
      }
    }
  }
  expect(checked, "raw-result mutation exercises one ephemeral receiver call");
}

void checkConditionalParentReborrowMutation() {
  const auto frontend =
      lang::Frontend().analyze("conditional-parent-reborrow.gti", R"gti(
struct Owner { mut int first = 4; mut int second = 7;  public: Owner() = default; };
class View {
  mut int& value;
public:
  View(mut int& source) : value(source) {}
  int read() { return this.value; }
};
int choose(mut Owner& owner, bool take) {
  int result = take ? View(owner.first).read() : 0;
  return result + owner.second;
}
int main() {
  mut Owner owner{};
  return choose(owner, true) - 11;
}
)gti");
  expect(frontend.canGenerateCode(),
         "conditional-parent mutation seed has independently verified MIR");
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return;
  }
  bool checked = false;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto &body = function.body;
    for (const auto &block : body.blocks) {
      if (block.activeFailure != 0)
        continue;
      for (const auto &drop : block.instructions) {
        if (drop.kind != lang::MirInstructionKind::Drop || !drop.destination ||
            drop.lifecycle.size() != 1 || !drop.lifecycle.front().conditional)
          continue;
        const auto *place = body.findPlace(*drop.destination);
        const auto carrier =
            place == nullptr
                ? lang::MirTemporaryCarrierDependency{}
                : lang::findMirTemporaryCarrierDependency(body, *place);
        const auto *parent =
            carrier ? body.findLoan(carrier.loan->parent) : nullptr;
        const auto *source =
            carrier ? body.findPlace(carrier.loan->source) : nullptr;
        if (parent == nullptr || !parent->entry ||
            parent->access != lang::AccessMode::Mutable || source == nullptr ||
            source->projections.empty() ||
            source->projections.back().kind != lang::MirProjectionKind::Field)
          continue;
        // Borrow a disjoint sibling field: the exact Active and Suspended
        // predecessor states both permit it. Only their conditional union at
        // the merge must reject the new executable authority.
        const auto sibling = std::find_if(
            body.places.begin(), body.places.end(), [&](const auto &candidate) {
              return candidate.root == source->root &&
                     candidate.binding == source->binding &&
                     candidate.symbol == source->symbol &&
                     candidate.loan == source->loan &&
                     candidate.type == source->type &&
                     candidate.projections.size() ==
                         source->projections.size() &&
                     candidate.projections.back().kind ==
                         lang::MirProjectionKind::Field &&
                     candidate.projections.back().field !=
                         source->projections.back().field &&
                     std::equal(source->projections.begin(),
                                source->projections.end() - 1,
                                candidate.projections.begin());
            });
        if (sibling == body.places.end())
          continue;
        auto malformed = body;
        const lang::MirLoanId child = malformed.loans.size() + 1;
        malformed.loans.push_back({.id = child,
                                   .parent = parent->id,
                                   .kind = lang::MirLoanKind::Local,
                                   .source = sibling->id,
                                   .access = lang::AccessMode::Mutable});
        lang::MirInstructionId next = 1;
        for (const auto &candidateBlock : body.blocks)
          for (const auto &instruction : candidateBlock.instructions)
            next = std::max(next, instruction.id + 1);
        const lang::MirInstruction borrow{
            .id = next,
            .kind = lang::MirInstructionKind::Borrow,
            .operands = {{.kind = lang::MirOperandKind::Loan,
                          .loan = parent->id,
                          .type = body.findPlace(parent->source)->type}},
            .loan = child};
        const lang::MirInstruction end{.id = next + 1,
                                       .kind =
                                           lang::MirInstructionKind::EndBorrow,
                                       .loan = child};
        auto &instructions = malformed.blocks[block.id - 1].instructions;
        const auto position = std::find_if(
            instructions.begin(), instructions.end(),
            [&](const auto &value) { return value.id == drop.id; });
        instructions.insert(position, {borrow, end});
        auto forged = frontend.mir;
        *lang::findMirBody(forged, {lang::MirBodyKind::Function, function.id}) =
            malformed;
        // Only the identical code shows that this is harmless: nothing uses the
        // new borrow.
        expect(gti_test::refusedOrWithoutEffect(frontend, forged, "reborrow"),
               "direct Borrow cannot turn a conditional parent into definite "
               "authority at the CFG merge");
        checked = true;
      }
    }
  }
  expect(checked,
         "conditional-parent mutation exercises a disjoint direct child borrow "
         "before conditional carrier retirement");
}

void checkInlineRangeProxyPhysicalLifetime() {
  const auto frontend = lang::Frontend().analyze(
      "inline-range-proxy-mir.gti", R"gti(
class End {
public:
  End() {}
};
class Projection {
  Buffer& source;
public:
  Projection(Buffer& source) : source(source) {}
  int& read() { return this.source.read(); }
};
class Cursor {
  mut Projection projection;
  mut int position = 0;
public:
  Cursor(Buffer& source) : projection(Projection(source)) {}
  Projection& operator*() { return this.projection; }
  void operator++() mut { this.position++; }
  bool operator!=(End end) { return this.position < 2; }
};
class MutableProjection<lifetime a> {
  mut Buffer&<a> source;
public:
  MutableProjection(mut Buffer&<a> source) : source(source) {}
  int& read() { return this.source.read(); }
  mut int& write() mut { return this.source.write(); }
};
class MutableCursor<lifetime a> {
  mut MutableProjection<a> projection;
  mut int position = 0;
public:
  MutableCursor(mut Buffer&<a> source)
      : projection(MutableProjection<a>(source)) {}
  MutableProjection<a>&<this> operator*() { return this.projection; }
  mut MutableProjection<a>&<this> operator*() mut { return this.projection; }
  void operator++() mut { this.position++; }
  bool operator!=(End end) { return this.position < 2; }
};
class Buffer {
  mut int number = 4;
public:
  Buffer() {}
  int& read() { return this.number; }
  mut int& write() mut { return this.number; }
  Cursor begin() { return Cursor(this); }
  MutableCursor<_> begin_mut() mut { return MutableCursor<_>(this); }
  End end() { int checked = this.number + 0; return End(); }
};
int inspect(Buffer& source) {
  mut int total = 0;
  for (auto& element : source) {
    for (auto& inner : source) { total += element.read(); }
  }
  return total;
}
int main() {
  mut Buffer buffer{};
  int original = inspect(buffer);
  for (mut auto& element : buffer) { element.write() += 1; }
  return original + buffer.read() - 22;
}
)gti",
      {standardLibraryPrelude()}, {}, {standardLibraryRoot()});
  expect(frontend.canGenerateCode(),
         "inline readonly/exclusive proxies retain ordinary owning ranges "
         "and borrowed helper parameters");
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return;
  }
  std::size_t checked = 0;
  std::size_t siblingCursorChecks = 0;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto &body = function.body;
    for (const auto &range : body.rangeIterations) {
      const auto *element = body.findLoan(range.elementLoan);
      const auto *cursor = element == nullptr
                               ? nullptr
                               : body.findLoan(element->storedDependency);
      expect(element != nullptr && cursor != nullptr &&
                 element->kind == lang::MirLoanKind::CallResult &&
                 element->source == range.iterator && element->parent == 0 &&
                 cursor->kind == lang::MirLoanKind::Stored &&
                 cursor->parent == range.rangeLoan,
             "proxy referent, physical cursor and traversal authority are "
             "separate checked identities");
      if (element == nullptr || cursor == nullptr)
        continue;
      ++checked;
      const auto reject = [&](const lang::MirProgram &malformed,
                              const std::string &reason) {
        // For the records of a loan, and for its end, only the identical code
        // shows that the change is harmless.
        expect(gti_test::refusedOrWithoutEffect(frontend, malformed, reason),
               reason);
      };
      for (int mutation = 0; mutation < 8; ++mutation) {
        auto malformed = frontend.mir;
        auto *instance = const_cast<lang::MirFunctionInstance *>(
            malformed.findFunctionInstance(function.id));
        auto &changed = instance->body;
        switch (mutation) {
        case 0:
          changed.loans[element->id - 1].storedDependency = 0;
          break;
        case 1:
          changed.loans[element->id - 1].source = range.rangeCarrier;
          break;
        case 2:
          changed.loans[cursor->id - 1].parent = 0;
          break;
        case 3:
          changed.loans[element->id - 1].escapes = true;
          break;
        case 4:
          changed.loans[cursor->id - 1].carriers.clear();
          break;
        case 5:
          changed.loans[element->id - 1].access =
              range.elementAccess == lang::AccessMode::ReadOnly
                  ? lang::AccessMode::Mutable
                  : lang::AccessMode::ReadOnly;
          break;
        case 6:
          changed.loans[element->id - 1].storedDependency = range.rangeLoan;
          break;
        case 7:
          changed.loans[cursor->id - 1].carriers.clear();
          changed.loans[element->id - 1].storedDependency = range.rangeLoan;
          break;
        }
        reject(malformed,
               "forged proxy range origins, authority and escape fail closed");
      }
      for (const auto &other : body.rangeIterations) {
        if (other.id == range.id || other.elementAccess != range.elementAccess)
          continue;
        const auto *otherElement = body.findLoan(other.elementLoan);
        const auto *otherCursor =
            otherElement == nullptr
                ? nullptr
                : body.findLoan(otherElement->storedDependency);
        if (otherCursor == nullptr)
          continue;
        auto wrongCursor = frontend.mir;
        auto *instance = const_cast<lang::MirFunctionInstance *>(
            wrongCursor.findFunctionInstance(function.id));
        instance->body.loans[element->id - 1].storedDependency =
            otherCursor->id;
        reject(wrongCursor,
               "a proxy cannot substitute another live same-type cursor shell");
        auto wrongProducer = frontend.mir;
        instance = const_cast<lang::MirFunctionInstance *>(
            wrongProducer.findFunctionInstance(function.id));
        instance->body.loans[element->id - 1].producedBy =
            otherElement->producedBy;
        reject(wrongProducer,
               "a proxy cannot substitute another same-type element producer");
        ++siblingCursorChecks;
      }
      bool earlyEndChecked = false;
      for (const auto &block : body.blocks) {
        const auto selected = std::find_if(
            block.instructions.begin(), block.instructions.end(),
            [&](const auto &instruction) {
              return instruction.kind == lang::MirInstructionKind::Call &&
                     instruction.loan == element->id;
            });
        if (selected == block.instructions.end())
          continue;
        auto malformed = frontend.mir;
        auto *instance = const_cast<lang::MirFunctionInstance *>(
            malformed.findFunctionInstance(function.id));
        auto &changed = instance->body;
        lang::MirInstructionId last = 0;
        for (const auto &candidate : changed.blocks)
          for (const auto &instruction : candidate.instructions)
            last = std::max(last, instruction.id);
        auto &instructions = changed.blocks[block.id - 1].instructions;
        instructions.insert(instructions.begin() +
                                (selected - block.instructions.begin()),
                            {.id = last + 1,
                             .kind = lang::MirInstructionKind::EndBorrow,
                             .loan = cursor->id});
        reject(malformed,
               "a physical cursor cannot retire before proxy publication");
        earlyEndChecked = true;
      }
      expect(earlyEndChecked,
             "proxy regression exercises premature physical cursor retirement");
      if (range.endpointParking) {
        const auto &parking = *range.endpointParking;
        expect(!parking.failureRestores.empty(),
               "fallible endpoint restores the parked cursor on its primary "
               "failure edge before shared cleanup");
        for (int mutation = 0; mutation < 12; ++mutation) {
          auto malformed = frontend.mir;
          auto *instance = const_cast<lang::MirFunctionInstance *>(
              malformed.findFunctionInstance(function.id));
          auto &changed = instance->body;
          auto &inventory =
              *changed.rangeIterations[range.id - 1].endpointParking;
          const auto instruction =
              [&](lang::MirInstructionId id) -> lang::MirInstruction & {
            for (auto &block : changed.blocks)
              for (auto &candidate : block.instructions)
                if (candidate.id == id)
                  return candidate;
            std::abort();
          };
          switch (mutation) {
          case 0:
            instruction(parking.park).kind =
                lang::MirInstructionKind::RestoreRangeCursor;
            break;
          case 1:
            instruction(parking.restore).kind =
                lang::MirInstructionKind::ParkRangeCursor;
            break;
          case 2:
            instruction(parking.park).loan = range.rangeLoan;
            break;
          case 3:
            inventory.cursor = range.rangeLoan;
            instruction(parking.park).loan = range.rangeLoan;
            instruction(parking.restore).loan = range.rangeLoan;
            for (auto id : parking.failureRestores)
              instruction(id).loan = range.rangeLoan;
            break;
          case 4:
            instruction(parking.park).hirValue = parking.endValue + 1;
            break;
          case 5:
            instruction(parking.restore).hirStatement = range.coreLoop;
            break;
          case 6:
            inventory.beginCall = parking.endCall;
            break;
          case 7:
            inventory.endReceiver = parking.beginCall;
            break;
          case 8:
            instruction(parking.endReceiver).callInputKind =
                lang::HirCallInputKind::MutableBorrow;
            instruction(parking.endReceiver).operands.front().kind =
                lang::MirOperandKind::BorrowWrite;
            break;
          case 9:
            instruction(parking.endCall).borrowOrigin =
                lang::BorrowOriginKind::Receiver;
            break;
          case 10:
            instruction(parking.park).rawMemoryAccess = true;
            break;
          case 11:
            inventory.restore = parking.park;
            break;
          }
          reject(malformed, "forged range parking authority, endpoint identity "
                            "and restoration fail closed");
        }
        for (auto failedRestore : parking.failureRestores) {
          auto malformed = frontend.mir;
          auto *instance = const_cast<lang::MirFunctionInstance *>(
              malformed.findFunctionInstance(function.id));
          for (auto &block : instance->body.blocks)
            for (auto &instruction : block.instructions)
              if (instruction.id == failedRestore)
                instruction.kind = lang::MirInstructionKind::EndBorrow;
          reject(malformed, "failed endpoint restores its cursor before any "
                            "cleanup or retirement");
          const lang::MirBlock *failurePrefix = nullptr;
          for (const auto &block : body.blocks)
            if (!block.instructions.empty() &&
                block.instructions.front().id == failedRestore)
              failurePrefix = &block;
          expect(failurePrefix != nullptr &&
                     failurePrefix->failureParameter != 0 &&
                     body.findFailureRecord(failurePrefix->failureParameter) !=
                         nullptr &&
                     body.findFailureRecord(failurePrefix->failureParameter)
                             ->kind == lang::MirFailureRecordKind::Producer,
                 "endpoint Restore stays in the exact primary failure "
                 "prefix, never a shareable continuation parameter");
          if (failurePrefix != nullptr &&
              failurePrefix->terminator.kind ==
                  lang::MirTerminatorKind::ContinueFailure) {
            const auto *suffix =
                body.findBlock(failurePrefix->terminator.target);
            expect(
                suffix != nullptr &&
                    std::none_of(
                        suffix->instructions.begin(),
                        suffix->instructions.end(),
                        [](const auto &step) {
                          return step.kind ==
                                 lang::MirInstructionKind::RestoreRangeCursor;
                        }),
                "shared cleanup suffix never replays a primary endpoint "
                "permission transition");
            auto delayed = frontend.mir;
            auto *changed = const_cast<lang::MirFunctionInstance *>(
                delayed.findFunctionInstance(function.id));
            auto &prefixBlock = changed->body.blocks[failurePrefix->id - 1];
            const auto restore = prefixBlock.instructions.front();
            prefixBlock.instructions.erase(prefixBlock.instructions.begin());
            auto &suffixBlock = changed->body.blocks[suffix->id - 1];
            suffixBlock.instructions.insert(suffixBlock.instructions.begin(),
                                            restore);
            reject(delayed, "endpoint Restore cannot be delayed across a "
                            "shared failure continuation");
          }
        }
        auto earlyCursorUse = frontend.mir;
        auto *instance = const_cast<lang::MirFunctionInstance *>(
            earlyCursorUse.findFunctionInstance(function.id));
        for (auto &block : instance->body.blocks) {
          const auto receiver =
              std::find_if(block.instructions.begin(), block.instructions.end(),
                           [&](const auto &instruction) {
                             return instruction.id == parking.endReceiver;
                           });
          if (receiver == block.instructions.end())
            continue;
          lang::MirInstructionId last = 0;
          for (const auto &candidate : instance->body.blocks)
            for (const auto &instruction : candidate.instructions)
              last = std::max(last, instruction.id);
          block.instructions.insert(
              receiver, {.id = last + 1,
                         .kind = lang::MirInstructionKind::EndBorrow,
                         .loan = parking.cursor});
          break;
        }
        reject(earlyCursorUse, "parked cursor cannot be used or destroyed "
                               "before the endpoint completes");
      }
    }
  }
  expect(
      checked == 3,
      "owning inline-proxy fixture exercises shared and exclusive range loans");
  expect(siblingCursorChecks == 2,
         "nested shared traversal exercises exact same-type cursor identities");
}

void checkInlineProxyCannotBecomeAbstractStoredRange() {
  const std::string source = R"gti(
class End { public: End() {} };
class Projection {
  Buffer& source;
public:
  Projection(Buffer& source) : source(source) {}
  int& read() { return this.source.read(); }
};
class Cursor {
  mut Projection projection;
  mut int position = 0;
public:
  Cursor(Buffer& source) : projection(Projection(source)) {}
  Projection& operator*() { return this.projection; }
  void operator++() mut { this.position++; }
  bool operator!=(End end) { return this.position < 2; }
};
class Buffer {
  mut int number = 4;
public:
  Buffer() {}
  int& read() { return this.number; }
  Cursor begin() { return Cursor(this); }
  End end() { return End(); }
};
expected<Buffer&, int> lookup(Buffer& source) { return source; }
int main() {
  Buffer buffer{};
  auto borrowed = lookup(buffer);
  auto& stable = borrowed.value();
  mut int total = 0;
  for (auto& element : stable) { total += element.read(); }
  return total - 8;
}
)gti";
  const auto frontend = lang::Frontend().analyze(
      "inline-proxy-stored-parent.gti", source, {standardLibraryPrelude()}, {},
      {standardLibraryRoot()});
  expect(frontend.canGenerateCode(),
         "an inline proxy over a borrowed carrier keeps a separate physical "
         "cursor despite its Stored parent");
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return;
  }
  std::size_t checked = 0;
  for (const auto &function : frontend.mir.functionInstances()) {
    for (const auto &range : function.body.rangeIterations) {
      const auto *element = function.body.findLoan(range.elementLoan);
      const auto *parent = function.body.findLoan(range.rangeLoan);
      const auto *cursor =
          element == nullptr
              ? nullptr
              : function.body.findLoan(element->storedDependency);
      const auto *iterator = function.body.findPlace(range.iterator);
      if (!element || !parent || !cursor || !iterator)
        continue;
      // expected<T&, E>::value() is a source accessor: the range borrows its
      // call result, which reborrows the carrier's Stored reference.
      const auto *carrier = function.body.findLoan(parent->parent);
      expect(
          parent->kind == lang::MirLoanKind::CallResult && carrier &&
              carrier->kind == lang::MirLoanKind::Stored &&
              cursor->id != parent->id &&
              cursor->kind == lang::MirLoanKind::Stored &&
              cursor->parent == parent->id,
          "physical inline proxy and abstract parent have distinct identities");
      for (int mutation = 0; mutation < 6; ++mutation) {
        auto malformed = frontend.mir;
        auto &body = const_cast<lang::MirFunctionInstance *>(
                         malformed.findFunctionInstance(function.id))
                         ->body;
        if (mutation <= 3) {
          body.loans[cursor->id - 1].carriers.clear();
          body.loans[element->id - 1].storedDependency = parent->id;
          if (mutation >= 1)
            body.loans[parent->id - 1].carriers.push_back(iterator->binding);
        }
        for (auto &block : body.blocks)
          for (auto &instruction : block.instructions)
            if (instruction.kind == lang::MirInstructionKind::Call &&
                instruction.loan == element->id) {
              expect(instruction.info.traits.containsBorrowedState,
                     "selected inline proxy has authoritative nominal borrowed "
                     "traits");
              if (mutation == 2 || mutation == 3 || mutation == 4)
                instruction.info.traits.containsBorrowedState = false;
              if (mutation == 3)
                body.rangeIterations[range.id - 1].elementAccessSource = 0;
              if (mutation == 5)
                instruction.functionTarget = function.id;
            }
        const auto result = lang::verifyMirProgram(malformed);
        expect(!result.valid(),
               "a physical cursor cannot be forged into abstract stored "
               "authority: " +
                   std::to_string(mutation));
        if (mutation == 2 || mutation == 3 || mutation == 4)
          expect(
              std::any_of(
                  result.errors.begin(), result.errors.end(),
                  [](const auto &error) {
                    return error.message ==
                           "reference iteration element has no exact nominal "
                           "traits and selected dereference declaration";
                  }),
              "the program catalog independently rejects falsified nominal "
              "proxy traits even when cursor authority is also rewired");
      }
      ++checked;
    }
  }
  expect(checked == 1,
         "Stored-parent proxy forgery fixture exercises one range");
  auto virtualSource = source;
  virtualSource.insert(virtualSource.find("Projection& operator*()"),
                       "virtual ");
  const auto virtualFrontend = lang::Frontend().analyze(
      "virtual-inline-proxy-stored-parent.gti", virtualSource,
      {standardLibraryPrelude()}, {}, {standardLibraryRoot()});
  expect(virtualFrontend.canGenerateCode(),
         "nominal element validation preserves virtual checked dereference");
  bool virtualProducer = false;
  for (const auto &function : virtualFrontend.mir.functionInstances())
    for (const auto &range : function.body.rangeIterations)
      for (const auto &block : function.body.blocks)
        for (const auto &instruction : block.instructions)
          virtualProducer |=
              instruction.kind == lang::MirInstructionKind::Call &&
              instruction.loan == range.elementLoan &&
              instruction.dispatch == lang::CallDispatch::Virtual;
  expect(virtualProducer,
         "virtual reference-yield fixture exercises the selected dynamic call");
}

} // namespace
} // namespace ephemeral_carrier

namespace consteval_completion {
namespace {

// Backend-neutral oracles: assertions about emitted programs are made on the
// verified MIR (and the shipped LLVM backend), never on generated C++ text.
[[maybe_unused]] const lang::MirFunctionInstance *
mirFunctionNamed(const lang::FrontendResult &frontend,
                 const lang::MirProgram &program,
                 std::string_view qualifiedName) {
  for (const lang::MirFunctionInstance &function :
       program.functionInstances()) {
    const lang::FunctionInfo *info =
        frontend.semantics.findFunction(function.declaration);
    if (info != nullptr && info->qualifiedName == qualifiedName) {
      return &function;
    }
  }
  return nullptr;
}

[[maybe_unused]] const lang::MirFunctionInstance *
mirFunctionNamed(const lang::FrontendResult &frontend,
                 std::string_view qualifiedName) {
  return mirFunctionNamed(frontend, frontend.mir, qualifiedName);
}

[[maybe_unused]] const lang::MirClassInstance *
mirClassNamed(const lang::FrontendResult &frontend,
              std::string_view qualifiedName) {
  for (const lang::MirClassInstance &instance : frontend.mir.classInstances()) {
    const lang::ClassTypeInfo *info =
        frontend.semantics.findClassType(instance.declaration);
    if (info != nullptr && info->qualifiedName == qualifiedName) {
      return &instance;
    }
  }
  return nullptr;
}

template <typename Predicate>
[[maybe_unused]] bool anyMirInstruction(const lang::MirBody &body,
                                        Predicate predicate) {
  for (const lang::MirBlock &block : body.blocks) {
    for (const lang::MirInstruction &instruction : block.instructions) {
      if (!instruction.tombstone && predicate(instruction)) {
        return true;
      }
    }
  }
  return false;
}

// Every executable body of `program`: functions, constructors, destructors,
// lambdas, class field initializers and the merged program module.
template <typename Visitor>
[[maybe_unused]] void forEachMirBody(const lang::MirProgram &program,
                                     Visitor visitor) {
  visitor(program.module());
  for (const auto &function : program.functionInstances())
    visitor(function.body);
  for (const auto &constructor : program.constructorInstances())
    visitor(constructor.body);
  for (const auto &destructor : program.destructorInstances())
    visitor(destructor.body);
  for (const auto &lambda : program.lambdaInstances())
    visitor(lambda.body);
  for (const auto &instance : program.classInstances()) {
    visitor(instance.fieldInitializers);
    visitor(instance.staticFieldInitializers);
  }
}

template <typename Predicate>
[[maybe_unused]] bool anyProgramInstruction(const lang::MirProgram &program,
                                            Predicate predicate) {
  bool found = false;
  forEachMirBody(program, [&](const lang::MirBody &body) {
    found = found || anyMirInstruction(body, predicate);
  });
  return found;
}

[[maybe_unused]] bool isMirIntegerLiteral(const lang::MirInstruction &item,
                                          std::uint64_t magnitude) {
  if (item.operation != lang::MirOperation::Literal || !item.literal)
    return false;
  const auto *value = std::get_if<std::uint64_t>(&*item.literal);
  return value != nullptr && *value == magnitude;
}

[[maybe_unused]] bool hasMirIntegerLiteral(const lang::MirBody &body,
                                           std::uint64_t magnitude) {
  return anyMirInstruction(body, [&](const lang::MirInstruction &item) {
    return isMirIntegerLiteral(item, magnitude);
  });
}

[[maybe_unused]] bool hasMirIntegerLiteral(const lang::MirProgram &program,
                                           std::uint64_t magnitude) {
  return anyProgramInstruction(program, [&](const lang::MirInstruction &item) {
    return isMirIntegerLiteral(item, magnitude);
  });
}

// Text reaching the program as a MIR string literal or a constant program
// storage initializer.
[[maybe_unused]] bool mirContainsText(const lang::MirProgram &program,
                                      std::string_view text) {
  const bool literal =
      anyProgramInstruction(program, [&](const lang::MirInstruction &item) {
        const auto *value =
            item.literal ? std::get_if<std::string>(&*item.literal) : nullptr;
        return value != nullptr && value->find(text) != std::string::npos;
      });
  const auto &steps = program.programInitializationPlan().steps;
  return literal ||
         std::any_of(steps.begin(), steps.end(), [&](const auto &step) {
           const auto *value = step.dataConstant
                                   ? lang::constantText(*step.dataConstant)
                                   : nullptr;
           return value != nullptr && value->find(text) != std::string::npos;
         });
}

// The defined-failure outcomes an instruction's checked operation can raise.
[[maybe_unused]] std::vector<lang::DefinedFailureOutcome>
mirFailureOutcomes(const lang::MirProgram &program,
                   const lang::MirInstruction &instruction) {
  std::vector<lang::DefinedFailureOutcome> outcomes;
  for (const lang::FailureSiteId site : instruction.localFailureSites) {
    for (const lang::FailureSiteDescriptor &descriptor :
         program.failureMetadata().sites()) {
      if (descriptor.id == site) {
        outcomes.insert(outcomes.end(), descriptor.outcomes.begin(),
                        descriptor.outcomes.end());
      }
    }
  }
  return outcomes;
}

// A Compute of `operation` whose checked evaluation can raise exactly the
// given defined failure (and, when `type` is not Unknown, in that domain).
[[maybe_unused]] bool hasCheckedMirOperation(
    const lang::MirProgram &program, const lang::MirBody &body,
    lang::MirOperation operation, lang::DefinedFailureCode code,
    lang::DefinedFailureDetail detail,
    const lang::SemanticType &type = lang::SemanticType::Unknown) {
  return anyMirInstruction(body, [&](const lang::MirInstruction &item) {
    if (item.operation != operation ||
        (type != lang::SemanticType::Unknown && item.info.type != type))
      return false;
    const auto outcomes = mirFailureOutcomes(program, item);
    return std::any_of(outcomes.begin(), outcomes.end(), [&](auto outcome) {
      return outcome.code == code && outcome.detail == detail;
    });
  });
}

[[maybe_unused]] bool hasCheckedMirOperation(
    const lang::MirProgram &program, lang::MirOperation operation,
    lang::DefinedFailureCode code, lang::DefinedFailureDetail detail,
    const lang::SemanticType &type = lang::SemanticType::Unknown) {
  bool found = false;
  forEachMirBody(program, [&](const lang::MirBody &body) {
    found = found || hasCheckedMirOperation(program, body, operation, code,
                                            detail, type);
  });
  return found;
}

// A Compute of `operation` with no checked failure: it lowers directly.
[[maybe_unused]] bool hasUncheckedMirOperation(const lang::MirBody &body,
                                               lang::MirOperation operation) {
  return anyMirInstruction(body, [&](const lang::MirInstruction &item) {
    return item.kind == lang::MirInstructionKind::Compute &&
           item.operation == operation && item.localFailureSites.empty();
  });
}

[[maybe_unused]] bool hasUncheckedMirOperation(const lang::MirProgram &program,
                                               lang::MirOperation operation) {
  bool found = false;
  forEachMirBody(program, [&](const lang::MirBody &body) {
    found = found || hasUncheckedMirOperation(body, operation);
  });
  return found;
}

[[maybe_unused]] bool
callsMirFunction(const lang::MirBody &body,
                 const lang::MirFunctionInstance *callee) {
  return callee != nullptr &&
         anyMirInstruction(body, [&](const lang::MirInstruction &item) {
           return item.kind == lang::MirInstructionKind::Call &&
                  item.functionTarget == callee->id;
         });
}

[[maybe_unused]] const lang::MirProgramInitializationStep *
mirStorageStep(const lang::FrontendResult &frontend,
               const lang::MirProgram &program,
               std::string_view qualifiedName) {
  for (const auto &step : program.programInitializationPlan().steps) {
    const lang::SymbolRecord *symbol =
        frontend.semantics.database().findSymbol(step.symbol);
    if (symbol != nullptr && symbol->qualifiedName == qualifiedName) {
      return &step;
    }
  }
  return nullptr;
}

[[maybe_unused]] const lang::MirProgramInitializationStep *
mirStorageStep(const lang::FrontendResult &frontend,
               std::string_view qualifiedName) {
  return mirStorageStep(frontend, frontend.mir, qualifiedName);
}

// The exact constant integer a program-storage step publishes as data.
[[maybe_unused]] bool
storesMirInteger(const lang::MirProgramInitializationStep *step, bool negative,
                 std::uint64_t magnitude) {
  const auto *value =
      step == nullptr || !step->dataConstant
          ? nullptr
          : std::get_if<lang::ConstantInteger>(&*step->dataConstant);
  return value != nullptr && value->negative == negative &&
         value->magnitude == magnitude;
}

// True when the shipped native backend accepts the program; reports why not.
[[maybe_unused]] bool
llvmAccepts(const lang::FrontendResult &frontend,
            lang::OptimizationLevel level = lang::OptimizationLevel::O0,
            const lang::TargetInfo &target = lang::TargetInfo::host()) {
  std::string error;
  const bool emitted = gti_test::llvmEmits(frontend, level, target, &error);
  if (!emitted) {
    std::cerr << "LLVM emission failed: " << error << '\n';
  }
  return emitted;
}

// A user-defined accumulator, so the limit and reuse rules are proven with
// ordinary source rather than a library type.
const std::string kCompileLimitsPrelude = R"(
struct Tally {
  uint64_t count;
  uint64_t sum;
  constexpr Tally(uint64_t c, uint64_t s) : count(c), sum(s) {}
};
constexpr Tally accumulate(uint64_t n, uint64_t seed) {
  mut uint64_t count = 0;
  mut uint64_t sum = seed;
  while (count < n) {
    count = count + 1;
    sum = sum + count;
  }
  return Tally(count, sum);
}
constexpr uint64_t spin(uint64_t n) { return accumulate(n, uint64_t(0)).count; }
)";

void testConstevalStatementCompletion() {
  const auto completed =
      lang::Frontend().analyze("consteval-statement-completion.gti", R"(
mut int global = 7;
constexpr int choose(bool read) { return read ? global : 2; }
consteval void validate(bool read) { int checked = choose(read); }
struct Port { int value; implicit consteval Port() : value(42) {} };
Port make() { return; }
int main() {
  mut int& held = global;
  validate(false);
  return held + make().value - 49;
}
)");
  if (!completed.canGenerateCode())
    for (const auto &diagnostic : completed.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(completed.canGenerateCode() &&
             lang::verifyHirProgramPlans(completed.semantics, completed.hir)
                 .valid() &&
             lang::verifyMirProgram(completed.mir).valid(),
         "standalone immediate void calls and implicit bare returns publish "
         "through verified HIR/MIR without runtime effects");
  if (completed.canGenerateCode()) {
    const auto rejectVoidMutation = [&](auto mutate) {
      auto changed = completed.hir;
      bool found = false;
      for (const auto &function : changed.functionInstances()) {
        if (function.body.immediateVoidCompletions.empty())
          continue;
        auto &body = const_cast<lang::HirBody &>(function.body);
        mutate(body);
        found = true;
        break;
      }
      expect(found && !lang::verifyHirProgramPlans(completed.semantics, changed)
                           .valid(),
             "void completion HIR must retain its exact statement proof");
    };
    rejectVoidMutation(
        [](lang::HirBody &body) { body.immediateVoidCompletions.clear(); });
    rejectVoidMutation([](lang::HirBody &body) {
      body.immediateVoidCompletions.push_back(
          body.immediateVoidCompletions.front());
    });
    rejectVoidMutation([](lang::HirBody &body) {
      body.immediateVoidCompletions.front().source = nullptr;
    });
    rejectVoidMutation([](lang::HirBody &body) {
      auto &entry = body.immediateVoidCompletions.front();
      for (auto &statement : body.statements)
        if (statement.source == entry.source) {
          statement.kind = lang::HirStatementKind::Return;
          break;
        }
    });
    const auto rejectReturnMutation = [&](auto mutate) {
      auto changed = completed.hir;
      bool found = false;
      for (const auto &function : changed.functionInstances()) {
        if (function.body.emptyReturnConstructions.empty())
          continue;
        auto &body = const_cast<lang::HirBody &>(function.body);
        mutate(body);
        found = true;
        break;
      }
      expect(found && !lang::verifyHirProgramPlans(completed.semantics, changed)
                           .valid(),
             "immediate bare return HIR must retain its exact constant proof");
    };
    rejectReturnMutation(
        [](lang::HirBody &body) { body.emptyReturnConstructions.clear(); });
    rejectReturnMutation([](lang::HirBody &body) {
      body.emptyReturnConstructions.front().source = nullptr;
    });
    rejectReturnMutation([](lang::HirBody &body) {
      auto *value = const_cast<lang::HirValue *>(
          body.findValue(body.emptyReturnConstructions.front().value));
      value->constant.reset();
    });
    rejectReturnMutation([](lang::HirBody &body) {
      auto *value = const_cast<lang::HirValue *>(
          body.findValue(body.emptyReturnConstructions.front().value));
      value->programConstantSubstitution = false;
    });
  }

  const auto generic =
      lang::Frontend().analyze("consteval-statement-generics.gti", R"(
struct Port<uint64_t N> {
  int value;
  implicit consteval Port() : value(int(N)) {}
};
Port<N> make<uint64_t N>() { return; }
consteval void validate(int n) { int checked = 100 / n; }
void call<uint64_t N>() { validate(int(N)); }
int main() { call<2>(); return make<42>().value - 42; }
)");
  expect(generic.canGenerateCode() &&
             lang::verifyMirProgram(generic.mir).valid(),
         "dependent void completion and implicit construction are checked "
         "for each concrete generic instance");

  const auto method =
      lang::Frontend().analyze("consteval-statement-method.gti", R"(
struct Validator {
  int limit;
  constexpr Validator(int value) : limit(value) {}
  consteval void check(int value) {
    int proof = 100 / (value == this.limit ? 1 : 0);
  }
};
int main() { Validator(5).check(5); return 0; }
)");
  expect(method.canGenerateCode() && lang::verifyMirProgram(method.mir).valid(),
         "immediate void methods use their exact constant receiver in the "
         "statement completion profile");

  for (const std::string source :
       {"consteval void check(int n){int x=100/n;} int main(){check(0);"
        "return 0;}",
        "consteval void check(int n){int x=100/n;} int main(){int n=2;"
        "check(n);return 0;}",
        "consteval void check(){} int main(){(check());return 0;}",
        "consteval void recurse(int n){recurse(n+1);} int main(){"
        "recurse(0);return 0;}",
        "struct Port{int value;implicit consteval Port():value(1/0){}};"
        "Port make(){return;} int main(){return make().value;}",
        "mut int global=7; struct Port{int value;implicit consteval "
        "Port(int x=global):value(x){}}; Port make(){return;} "
        "int main(){return make().value;}",
        "struct Owner{int value;implicit consteval Owner():value(1){} "
        "~Owner(){}}; Owner make(){return;} int main(){return 0;}",
        "struct Port<uint64_t N>{int value;implicit consteval Port():"
        "value(100/int(N)) {}}; Port<N> make<uint64_t N>(){return;} "
        "int main(){return make<0>().value;}",
        "consteval void check(int n){int x=100/n;} "
        "void call<uint64_t N>(){check(int(N));} "
        "int main(){call<0>();return 0;}"}) {
    const auto rejected =
        lang::Frontend().analyze("consteval-statement-invalid.gti", source);
    expect(!rejected.canGenerateCode() &&
               hasDiagnosticCode(rejected.diagnostics, "GTI-S2057") &&
               std::none_of(rejected.diagnostics.begin(),
                            rejected.diagnostics.end(),
                            [](const auto &diagnostic) {
                              return diagnostic.code.starts_with("GTI-B");
                            }),
           "invalid immediate statement or bare return rejects in semantics: " +
               source);
  }
}

} // namespace
} // namespace consteval_completion

GTI_UNIT_TEST(managed_thread_verifier_mutations) {
  managed_thread::testVerifierMutations();
  return managed_thread::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(atomic_wrapping_contracts) {
  atomic::testWrappingOperations();
  return atomic::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(mutex_verifier_mutations) {
  mutex::testVerifierMutations();
  return mutex::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(persistent_reference_pack_inputs) {
  persistent_storage::referenceValuedPackInputs();
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(persistent_transfer_forgery) {
  persistent_storage::persistentTransferIsIndependentlyRejected();
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(persistent_fold_hir_proof) {
  persistent_storage::foldHirProof();
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(native_indirect_call_contracts) {
  native_callback::testNativeIndirectVerificationAndQueries();
  return native_callback::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(expected_lambda_mapper_contracts) {
  expected_transform::testLambdaMappers();
  return expected_transform::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(ephemeral_carrier_check_forbidden_result_mutation) {
  ephemeral_carrier::checkForbiddenResultMutation();
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(
    ephemeral_carrier_check_inline_proxy_cannot_become_abstract_stored_range) {
  ephemeral_carrier::checkInlineProxyCannotBecomeAbstractStoredRange();
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(ephemeral_carrier_check_inline_range_proxy_physical_lifetime) {
  ephemeral_carrier::checkInlineRangeProxyPhysicalLifetime();
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(ephemeral_carrier_check_conditional_parent_reborrow_mutation) {
  ephemeral_carrier::checkConditionalParentReborrowMutation();
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(ephemeral_carrier_check_constructor_rollback_mutations) {
  ephemeral_carrier::checkConstructorRollbackMutations();
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(consteval_statement_completion_plans) {
  consteval_completion::testConstevalStatementCompletion();
  return ::failures == 0 ? 0 : 1;
}

// A consumed carrier's secondary stored owner cannot escape a singleton
// return contract merely because the primary owner is the declared supplier.
GTI_UNIT_TEST(singleton_return_supplier_forgery) {
  const auto frontend = analyzeEmissionFixture(R"(
class Two<lifetime o> {
  int&<o> first;
  int&<o> second;
public:
  Two(int&<o> a, int&<o> b) : first(a), second(b) {}
  int&<o> pick(bool choose) && {
    if (choose) { return this.first; }
    return this.second;
  }
};
int&<o> relay<lifetime o>(int&<o> a, int&<o> b) {
  return Two(a, b).pick(false);
}
int main() { return 0; }
)");
  if (!frontend.canGenerateCode())
    return 1;
  bool exercised = false;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto *info = frontend.semantics.findFunction(function.declaration);
    if (!info || !info->declaration ||
        info->declaration->name().lexeme != "relay")
      continue;
    expect(function.returnBorrowParameters.size() == 2,
           "valid relay permits both caller-owned suppliers");
    auto forged = frontend.mir;
    auto *changed = const_cast<lang::MirFunctionInstance *>(
        forged.findFunctionInstance(function.id));
    changed->returnBorrowParameters.clear();
    changed->returnBorrowParameter = 0;
    // The optional complete claim is absent in the legacy contract. Keeping
    // the old two-supplier claim would make the forged declaration internally
    // inconsistent and test a different verifier obligation.
    changed->completeReturnBorrow.reset();
    // Preserve executable constructor, call and return dependencies. Only the
    // enclosing contract is narrowed; its secondary owner must be rejected.
    // Only the identical code shows that these are harmless. That the body
    // returns what its signature allows is for the lifetime check, which does
    // not read these records.
    expect(gti_test::refusedOrWithoutEffect(frontend, forged, "one owner"),
           "singleton returned contract independently checks secondary owners");
    // A syntactically well-formed complete claim is not evidence when
    // executable reconstruction cannot normalize its undeclared supplier.
    // Keep a coherent singleton claim and require the same body-owned proof.
    changed->completeReturnBorrow = function.completeReturnBorrow;
    expect(changed->completeReturnBorrow.has_value(),
           "valid relay exposes its complete caller-relative contract");
    if (changed->completeReturnBorrow) {
      std::erase_if(changed->completeReturnBorrow->dependencies,
                    [](const auto &dependency) {
                      return dependency.origin ==
                                 lang::BorrowOriginKind::Argument &&
                             dependency.parameter != 0;
                    });
      expect(gti_test::refusedOrWithoutEffect(frontend, forged, "claim"),
             "an unproved complete claim cannot waive secondary-owner checks");
    }
    changed->explicitReturnBorrowOrigin = false;
    changed->completeReturnBorrow.reset();
    expect(gti_test::refusedOrWithoutEffect(frontend, forged, "inferred"),
           "an inferred singleton contract still checks every observed owner");
    exercised = true;
  }
  expect(exercised, "forgery exercises the concrete relay body");
  return ::failures == 0 ? 0 : 1;
}

// Read-only references to mutable globals cannot acquire static supplier proof.
GTI_UNIT_TEST(static_return_supplier_storage_forgery) {
  const auto frontend = analyzeEmissionFixture(R"(
class Two<lifetime o> {
  int&<o> first;
  int&<o> second;
public:
  Two(int&<o> a, int&<o> b) : first(a), second(b) {}
  int&<o> pick(bool choose) && {
    if (choose) { return this.first; }
    return this.second;
  }
};
int global = 7;
int&<o> relay<lifetime o>(int&<o> keep) {
  return Two(keep, global).pick(false);
}
int main() { return 0; }
)");
  if (!frontend.canGenerateCode())
    return 1;
  auto forged = frontend.mir;
  auto &module = const_cast<lang::MirBody &>(forged.module());
  bool changed = false;
  for (const auto &step : forged.programInitializationPlan().steps) {
    if (step.storageKind != lang::ProgramStorageKind::NamespaceGlobal ||
        step.storagePlace == 0)
      continue;
    auto *place =
        const_cast<lang::MirPlace *>(module.findPlace(step.storagePlace));
    if (!place || place->type != lang::SemanticType::Int32)
      continue;
    place->access = lang::AccessMode::Mutable;
    changed = true;
  }
  expect(changed, "forgery changes the actual global storage permission");
  // Only the identical code shows that this is harmless.
  expect(
      gti_test::refusedOrWithoutEffect(frontend, forged, "global"),
      "read-only supplier views do not prove mutable globals live statically");
  return ::failures == 0 ? 0 : 1;
}

// Observed field selection comes from the executed address, not a retained loan
// claim.
GTI_UNIT_TEST(projected_return_address_forgery) {
  const auto frontend = analyzeEmissionFixture(R"(
struct Cell { int value; Cell(int v) : value(v) {} };
struct Pair<lifetime a, lifetime b> {
  Cell&<a> first;
  Cell&<b> second;
  Pair(Cell&<a> x, Cell&<b> y) : first(x), second(y) {}
};
class Carrier<lifetime a, lifetime b> {
  Pair<a,b> pair;
  Pair<b,a> swapped;
public:
  Carrier(Cell&<a> x, Cell&<b> y)
      : pair(Pair<a,b>(x,y)), swapped(Pair<b,a>(y,x)) {}
  int&<a> get() && {
    auto& unused = this.pair.second.value;
    return this.pair.first.value;
  }
};
int&<a> relay<lifetime a, lifetime b>(Cell&<a> x, Cell&<b> y) {
  return Carrier(x,y).get();
}
int main() { Cell x{1}; Cell y{2}; return relay(x,y); }
)");
  if (!frontend.canGenerateCode())
    return 1;
  bool exercised = false;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto *info = frontend.semantics.findFunction(function.declaration);
    if (!info || !info->declaration ||
        info->declaration->name().lexeme != "get")
      continue;
    expect(function.completeReturnBorrow.has_value(),
           "nested receiver has a complete signature contract");
    if (!function.completeReturnBorrow)
      continue;
    std::set<std::vector<std::string>> paths;
    for (const auto &dependency : function.completeReturnBorrow->dependencies) {
      expect(dependency.origin == lang::BorrowOriginKind::Receiver &&
                 dependency.sourceConditions.empty(),
             "nested getter has unconditional receiver suppliers");
      std::vector<std::string> names;
      for (const auto id : dependency.sourceFields) {
        const auto *field = frontend.semantics.database().findSymbol(id);
        expect(field != nullptr, "every nested supplier field has an identity");
        names.push_back(field ? field->name : "<missing>");
      }
      paths.insert(std::move(names));
    }
    expect(function.completeReturnBorrow->dependencies.size() == 2 &&
               paths ==
                   std::set<std::vector<std::string>>{{"pair", "first"},
                                                      {"swapped", "second"}},
           "nested receiver suppliers preserve each substituted region");
    for (const auto &block : function.body.blocks) {
      if (!block.terminator.returnLoan)
        continue;
      auto forged = frontend.mir;
      auto *body =
          lang::findMirBody(forged, {lang::MirBodyKind::Function, function.id});
      for (auto &candidateBlock : body->blocks)
        for (auto &instruction : candidateBlock.instructions) {
          if (instruction.kind != lang::MirInstructionKind::Borrow ||
              instruction.loan != block.terminator.returnLoan ||
              instruction.operands.size() != 1)
            continue;
          auto &operand = instruction.operands.front();
          const auto *original = body->findPlace(operand.place);
          if (!original)
            continue;
          for (const auto &other : body->places) {
            if (other.id == original->id ||
                other.root != lang::MirPlaceRootKind::This ||
                other.type != original->type ||
                other.projections.size() != original->projections.size() ||
                other.projections == original->projections)
              continue;
            operand.place = other.id;
            exercised = true;
            break;
          }
        }
      expect(
          lang::rebuildMirValueUses(*body) &&
              gti_test::refusedOrWithoutEffect(frontend, forged, "projected"),
          "a different executed referent cannot inherit the selected "
          "field's owner proof");
    }
  }
  expect(exercised, "forgery selects another typed projected referent");
  return ::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(receiver_return_supplier_omission) {
  const auto frontend = analyzeEmissionFixture(R"(
struct Cell { int value; Cell(int v) : value(v) {} };
class Carrier<lifetime a, lifetime b> {
  Cell&<a> first;
  Cell&<b> second;
public:
  Carrier(Cell&<a> x, Cell&<b> y) : first(x), second(y) {}
  int&<a> get(int&<a> fallback) && {
    auto& unused = this.second.value;
    return fallback;
  }
};
int main() { Cell x{1}; Cell y{2}; return Carrier(x,y).get(x.value) - 1; }
)");
  if (!frontend.canGenerateCode())
    return 1;
  bool exercised = false;
  for (const auto &function : frontend.mir.functionInstances()) {
    const auto *info = frontend.semantics.findFunction(function.declaration);
    if (!info || !info->declaration ||
        info->declaration->name().lexeme != "get")
      continue;
    for (const auto &block : function.body.blocks) {
      if (!block.terminator.returnLoan)
        continue;
      auto forged = frontend.mir;
      auto *changed = const_cast<lang::MirFunctionInstance *>(
          forged.findFunctionInstance(function.id));
      const auto omitted = [&](const auto &row) {
        return row.origin == lang::BorrowOriginKind::Receiver;
      };
      expect(changed && changed->completeReturnBorrow,
             "receiver union has a complete contract");
      if (!changed || !changed->completeReturnBorrow)
        continue;
      std::erase_if(changed->completeReturnBorrow->dependencies, omitted);
      expect(changed->completeReturnBorrow->dependencies.size() == 1 &&
                 changed->completeReturnBorrow->dependencies.front().origin ==
                     lang::BorrowOriginKind::Argument,
             "removing receiver suppliers leaves its argument supplier");
      expect(lang::verifyMirProgram(forged).valid(),
             "the untouched return independently proves the narrowed argument "
             "contract");
      auto *body =
          lang::findMirBody(forged, {lang::MirBodyKind::Function, function.id});
      for (auto &candidateBlock : body->blocks)
        for (auto &instruction : candidateBlock.instructions) {
          if (instruction.kind != lang::MirInstructionKind::Borrow ||
              instruction.loan != block.terminator.returnLoan ||
              instruction.operands.size() != 1)
            continue;
          auto &operand = instruction.operands.front();
          const auto *original = body->findPlace(operand.place);
          if (!original)
            continue;
          for (const auto &other : body->places) {
            if (other.id == original->id ||
                other.root != lang::MirPlaceRootKind::This ||
                other.type != original->type ||
                other.projections == original->projections)
              continue;
            std::vector<std::string> fields;
            for (const auto &projection : other.projections)
              if (projection.kind == lang::MirProjectionKind::Field) {
                const auto *field =
                    frontend.semantics.database().findSymbol(projection.field);
                fields.push_back(field ? field->name : "<missing>");
              }
            if (fields != std::vector<std::string>{"second", "value"})
              continue;
            operand.place = other.id;
            exercised = true;
            break;
          }
        }
      expect(lang::rebuildMirValueUses(*body),
             "forged operands preserve SSA use records");
      expect(gti_test::refusedOrWithoutEffect(frontend, forged, "referent"),
             "a different executed referent cannot inherit the selected "
             "field's owner proof");
    }
  }
  expect(exercised, "forgery selects another typed projected referent");
  return ::failures == 0 ? 0 : 1;
}

// Draft RFC 0015, async slice 1: an async body's MIR before frame lowering.
// `await` lowers to the await_suspend report, a branch, a Suspend edge into
// the resume block, and await_resume there; the verifier owns where Suspend
// and the frame's waker may appear, and that no normal path destroys a task
// that may still be owned.
namespace async_suspend {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view source = R"(
import std.async;
struct Reply {
  int32_t code;
};
async Reply answer() {
  Reply reply{.code = 42};
  return reply;
}
async int32_t forward(std::task<Reply> pending) {
  Reply reply = await pending;
  return reply.code + 1;
}
int main() { return 0; }
)";

lang::FrontendResult analyze(lang::FrontendOptions options = {}) {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend(std::move(options))
      .analyze("/tmp/gti-async-suspend/main.gti", std::string(source),
               {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

// The async body that awaits, and its suspending block.
struct Await {
  lang::MirBody *body = nullptr;
  lang::MirBlock *suspend = nullptr;
};

Await findAwait(lang::MirProgram &program) {
  for (const auto address : lang::enumerateMirBodyAddresses(program)) {
    auto *body = lang::findMirBody(program, address);
    if (body == nullptr || !body->async)
      continue;
    for (auto &block : body->blocks)
      if (block.terminator.kind == lang::MirTerminatorKind::Suspend)
        return {body, &block};
  }
  return {};
}

lang::MirInstruction *findWaker(lang::MirBody &body) {
  for (auto &block : body.blocks)
    for (auto &instruction : block.instructions)
      if (instruction.kind == lang::MirInstructionKind::AsyncCurrentWaker)
        return &instruction;
  return nullptr;
}

void verifiedSuspendForm() {
  const lang::FrontendResult frontend = analyze();
  expect(frontend.canGenerateCode(), "async fixture reaches verified MIR");
  if (!frontend.canGenerateCode())
    return;
  lang::MirProgram program = frontend.mir;
  const Await await = findAwait(program);
  expect(await.body != nullptr && findWaker(*await.body) != nullptr,
         "an await lowers to a Suspend edge and the frame's waker");
  if (await.body == nullptr)
    return;
  const std::string printed = lang::MirPrinter().print(*await.body);
  expect(printed.find(" async=1 ") != std::string::npos &&
             printed.find("async-current-waker") != std::string::npos,
         "the printed async body names itself and its waker");
  expect(lang::verifyMirProgram(program).valid(),
         "the unmodified async program verifies");

  lang::MirProgram synchronous = frontend.mir;
  if (auto found = findAwait(synchronous); found.body != nullptr)
    found.body->async = false;
  expect(!lang::verifyMirProgram(synchronous).valid(),
         "MIR rejects Suspend and the waker in a body that is not async");

  lang::MirProgram failing = frontend.mir;
  if (auto found = findAwait(failing);
      found.suspend != nullptr && !found.body->failureRecords.empty())
    found.suspend->activeFailure = found.body->failureRecords.front().id;
  else
    expect(false, "the async fixture has a failure record to forge with");
  expect(!lang::verifyMirProgram(failing).valid(),
         "MIR rejects a suspension inside failure cleanup");

  lang::MirProgram detached = frontend.mir;
  if (auto found = findAwait(detached); found.suspend != nullptr)
    for (auto &block : found.body->blocks)
      if (block.terminator.kind == lang::MirTerminatorKind::Branch &&
          block.terminator.target == found.suspend->id)
        block.terminator.hirValue += 1;
  expect(!lang::verifyMirProgram(detached).valid(),
         "MIR rejects a suspension that does not follow its await's report");

  lang::MirProgram retyped = frontend.mir;
  if (auto found = findAwait(retyped); found.body != nullptr)
    if (auto *waker = findWaker(*found.body))
      waker->info.type = lang::SemanticType::Int32;
  expect(!lang::verifyMirProgram(retyped).valid(),
         "MIR rejects a frame waker without the waker capability");

  // A task parameter that await_resume no longer consumes is still owned
  // where the body destroys it.
  lang::MirProgram kept = frontend.mir;
  bool forged = false;
  for (const auto address : lang::enumerateMirBodyAddresses(kept)) {
    auto *body = lang::findMirBody(kept, address);
    if (body == nullptr || !body->async)
      continue;
    for (const auto &obligation : body->dropObligations)
      if (obligation.initiallyActive)
        for (auto &block : body->blocks)
          for (auto &instruction : block.instructions)
            for (auto &operand : instruction.operands)
              if (operand.kind == lang::MirOperandKind::Move &&
                  operand.place == obligation.place) {
                operand.kind = lang::MirOperandKind::Copy;
                forged = true;
              }
    if (forged) {
      expect(lang::firstMirLiveTaskDrop(kept, *body, address).has_value(),
             "the task audit finds the still-owned task parameter");
      // The answers kept for one body serve the next: a repeated audit with
      // the same table finds the same task, whatever was asked before.
      lang::MirTaskOwners owners(kept);
      expect(!owners(lang::SemanticType::Int32) &&
                 !owners(lang::SemanticType::Int32),
             "a plain value owns no task");
      for (int repeat = 0; repeat < 2; ++repeat)
        expect(lang::firstMirLiveTaskDrop(kept, *body, address, owners)
                   .has_value(),
               "kept task ownership answers find the same task");
      break;
    }
  }
  expect(forged && !lang::verifyMirProgram(kept).valid(),
         "MIR rejects a normal-path drop of a task that may still be owned");
}

// An artifact that would carry an async body but has no run queue (the
// program does not import std.async) stops at the code-generation boundary
// with a diagnostic, not an internal error: optimization lowers the frame,
// and no backend ever receives a frame without a completion target.
void artifactStopsAtCodeGeneration() {
  // Without std.async a unit cannot await, but it can still declare async
  // functions.
  constexpr std::string_view unqueued = R"(
struct Reply {
  int32_t code;
};
async Reply answer() {
  Reply reply{.code = 42};
  return reply;
}
int main() { return 0; }
)";
  gti_test::TemporaryDirectory temporary("gti-async-artifact");
  const std::filesystem::path entry = temporary.root() / "main.gti";
  std::ofstream(entry) << unqueued;
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  const lang::driver::CompilationRequest request(
      entry, lang::standardLibraryLayout(standardLibrary),
      lang::TargetInfo::host(), lang::OptimizationLevel::O0,
      lang::CppStandard::Cpp23);
  const lang::driver::CompilationResult result =
      lang::driver::compileToMir(request.withApplicationBodies());
  const bool stopped = std::any_of(
      result.diagnostics.begin(), result.diagnostics.end(),
      [](const lang::Diagnostic &diagnostic) {
        return diagnostic.code == "GTI-S2131" &&
               diagnostic.message.find("import std.async") != std::string::npos;
      });
  expect(stopped && !result.succeeded() && !result.artifact,
         "an async body without a run queue stops the artifact with "
         "GTI-S2131");
  expect(result.mirErrors.empty() &&
             std::none_of(result.diagnostics.begin(), result.diagnostics.end(),
                          [](const lang::Diagnostic &diagnostic) {
                            return diagnostic.code.starts_with("GTI-B");
                          }),
         "stopping an async artifact is not an internal error");
}

} // namespace
} // namespace async_suspend

GTI_UNIT_TEST(async_suspend_verifier_mutations) {
  async_suspend::verifiedSuspendForm();
  async_suspend::artifactStopsAtCodeGeneration();
  return async_suspend::failures == 0 ? 0 : 1;
}

// Draft RFC 0015, slice 3f: a `?` exit from an async function cancels and
// waits for every task its bindings definitely own. HIR gives the
// propagation generated await_cancel calls and source-less awaits, each its
// own full expression; MIR lowers them on the residual path with the
// ordinary await lowering, so the exit suspends like any await and the frame
// transform keeps those suspensions as ordinary states.
namespace async_exit_waits {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view source = R"(
import std.async;
struct Reply {
  int32_t code;
};
async Reply answer() {
  await std::async::yield_now();
  Reply reply{.code = 42};
  return reply;
}
expected<int32_t, int32_t> check(int32_t value) {
  if (value > 0) return value;
  return unexpected(value);
}
async expected<int32_t, int32_t> exits(int32_t input) {
  std::task<Reply> first = answer();
  std::task<Reply> second = answer();
  int32_t value = ?check(input);
  Reply later = await second;
  Reply earlier = await first;
  return value + later.code + earlier.code;
}
int main() { return 0; }
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-exit-waits/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

// The `exits` instance: its HIR body, its MIR address, its propagation's
// generated waits (cancels then awaits) and the bindings they name.
struct ExitWaits {
  const lang::HirBody *body = nullptr;
  lang::MirBodyAddress address;
  std::vector<lang::HirValueId> waits;
  lang::HirBindingId first = 0;
  lang::HirBindingId second = 0;
};

ExitWaits findExitWaits(const lang::FrontendResult &frontend) {
  ExitWaits found;
  for (const auto &instance : frontend.hir.functionInstances()) {
    if (!instance.async)
      continue;
    for (const auto &value : instance.body.values)
      if (value.propagation && !value.propagation->exitWaits.empty()) {
        found.body = &instance.body;
        found.address = {.kind = lang::MirBodyKind::Function,
                         .owner = instance.id};
        found.waits = value.propagation->exitWaits;
      }
    if (found.body != nullptr) {
      for (const auto &binding : instance.body.bindings)
        if (binding.variable != nullptr) {
          if (binding.variable->name().lexeme == "first")
            found.first = binding.id;
          if (binding.variable->name().lexeme == "second")
            found.second = binding.id;
        }
      break;
    }
  }
  return found;
}

// The block whose Suspend terminator belongs to HIR await `await`.
lang::MirBlock *suspendOf(lang::MirBody &body, lang::HirValueId await) {
  for (auto &block : body.blocks)
    if (block.terminator.kind == lang::MirTerminatorKind::Suspend &&
        block.terminator.hirValue == await)
      return &block;
  return nullptr;
}

// The binding whose place the await's operand moves.
lang::HirBindingId movedBinding(const lang::MirBody &body,
                                const lang::HirBody &hir,
                                lang::HirValueId await) {
  const lang::HirValue *value = hir.findValue(await);
  if (value == nullptr || !value->await)
    return 0;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions)
      if (instruction.hirValue == value->await->operand)
        for (const auto &operand : instruction.operands)
          if (operand.kind == lang::MirOperandKind::Move)
            if (const auto *place = body.findPlace(operand.place))
              return place->binding;
  return 0;
}

void generatedShape(const lang::FrontendResult &frontend) {
  const ExitWaits exit = findExitWaits(frontend);
  expect(exit.body != nullptr && exit.waits.size() == 4,
         "the `?` exit has two cancels and two awaits");
  if (exit.body == nullptr || exit.waits.size() != 4)
    return;
  for (std::size_t index = 0; index < exit.waits.size(); ++index) {
    const lang::HirValue *wait = exit.body->findValue(exit.waits[index]);
    expect(wait != nullptr && wait->source == nullptr &&
               wait->kind == (index < 2 ? lang::HirValueKind::Call
                                        : lang::HirValueKind::Await),
           "cancels come first, then awaits, all without a source");
  }
  lang::MirProgram program = frontend.mir;
  lang::MirBody *body = lang::findMirBody(program, exit.address);
  expect(body != nullptr && body->async, "the exit body is async MIR");
  if (body == nullptr)
    return;
  const lang::MirBlock *later = suspendOf(*body, exit.waits[2]);
  const lang::MirBlock *earlier = suspendOf(*body, exit.waits[3]);
  expect(later != nullptr && earlier != nullptr && later->id < earlier->id &&
             later->activeFailure == 0 && earlier->activeFailure == 0,
         "each generated await suspends on the normal residual path");
  expect(movedBinding(*body, *exit.body, exit.waits[2]) == exit.second &&
             movedBinding(*body, *exit.body, exit.waits[3]) == exit.first &&
             exit.first != 0 && exit.second != 0,
         "the waits run in reverse declaration order");
  expect(lang::verifyMirProgram(program).valid(),
         "the unmodified exit program verifies");
  expect(!lang::firstMirLiveTaskDrop(program, *body, exit.address),
         "no task is still owned where the exit leaves its scopes");

  // Frame lowering keeps the exit's suspensions as ordinary states: two on
  // the residual path and two for the written awaits.
  const lang::OptimizedProgram optimized = lang::OptimizationPipeline().run(
      lang::OptimizationRequest{.hir = frontend.hir,
                                .mir = frontend.mir,
                                .level = lang::OptimizationLevel::O0,
                                .target = lang::TargetInfo::host(),
                                .nativeProof = frontend.nativeRegionProof()});
  expect(optimized.valid(), "the exit program lowers and verifies");
  bool lowered = false;
  for (const auto &function : optimized.mir.functionInstances())
    if (function.async && function.id == exit.address.owner) {
      lowered = true;
      expect(function.async->frame.states.size() == 4,
             "the lowered frame has one state per suspension, the exit's "
             "included");
    }
  expect(lowered, "the exit function has a lowered frame");
}

void forgedExitWaits(const lang::FrontendResult &frontend) {
  const ExitWaits exit = findExitWaits(frontend);
  if (exit.body == nullptr || exit.waits.size() != 4)
    return;
  const lang::HirValue *await = exit.body->findValue(exit.waits[2]);
  {
    // The generated await no longer moves its task: the scope exit after it
    // destroys a task that is still owned.
    lang::MirProgram program = frontend.mir;
    lang::MirBody *body = lang::findMirBody(program, exit.address);
    bool forged = false;
    if (body != nullptr && await != nullptr && await->await)
      for (auto &block : body->blocks)
        for (auto &instruction : block.instructions)
          if (instruction.hirValue == await->await->operand)
            for (auto &operand : instruction.operands)
              if (operand.kind == lang::MirOperandKind::Move) {
                operand.kind = lang::MirOperandKind::Copy;
                forged = true;
              }
    expect(forged && body != nullptr &&
               lang::firstMirLiveTaskDrop(program, *body, exit.address)
                   .has_value(),
           "the task audit finds the task an exit wait left owned");
    expect(forged && !lang::verifyMirProgram(program).valid(),
           "MIR rejects an exit that destroys a task it did not wait for");
  }
  {
    // A generated wait moved into failure cleanup, which cannot suspend.
    lang::MirProgram program = frontend.mir;
    lang::MirBody *body = lang::findMirBody(program, exit.address);
    lang::MirBlock *suspend =
        body == nullptr ? nullptr : suspendOf(*body, exit.waits[2]);
    if (suspend != nullptr && !body->failureRecords.empty())
      suspend->activeFailure = body->failureRecords.front().id;
    else
      expect(false, "the exit fixture has a failure record to forge with");
    expect(!lang::verifyMirProgram(program).valid(),
           "MIR rejects an exit wait that suspends inside failure cleanup");
  }
}

} // namespace
} // namespace async_exit_waits

GTI_UNIT_TEST(async_propagation_exit_waits) {
  const lang::FrontendResult frontend = async_exit_waits::analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  async_exit_waits::expect(frontend.canGenerateCode(),
                           "the exit-wait fixture reaches verified MIR");
  if (!frontend.canGenerateCode())
    return 1;
  async_exit_waits::generatedShape(frontend);
  async_exit_waits::forgedExitWaits(frontend);
  return async_exit_waits::failures == 0 ? 0 : 1;
}

// Draft RFC 0015, async slice 1c: frame lowering. The optimizer lowers every
// async body at every level into its frame's resume body; the result is
// verified MIR, and optimization coherence replays the lowering on source
// MIR. Each forgery below corrupts one fact of a lowered frame.
namespace lang {
struct MirProgramTestAccess {
  static std::vector<MirFunctionInstance> &functions(MirProgram &program) {
    return program.functions;
  }
  static std::vector<MirClassInstance> &classes(MirProgram &program) {
    return program.classes;
  }
  static std::vector<MirLambdaInstance> &lambdas(MirProgram &program) {
    return program.lambdas;
  }
};
} // namespace lang

namespace async_frames {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

// Locals, a parameter, a reference to a frame local, a call argument staged
// before an await, a loop around an await, `?await`, a task parameter, a
// function that never suspends, and loans open across an await: a borrowed
// fresh call argument and a reserved subscript store.
constexpr std::string_view source = R"(
import std.async;
struct Reply {
  int32_t code;
};
async Reply answer() {
  Reply reply{.code = 42};
  return reply;
}
async void notify() {}
async int32_t forward(std::task<Reply> pending) {
  Reply reply = await pending;
  return reply.code + 1;
}
int32_t combine(int32_t left, Reply right) { return left + right.code; }
async int32_t several(int32_t base) {
  mut int32_t first = base + 1;
  Reply reply = await answer();
  mut int32_t& alias = first;
  await notify();
  alias = alias + reply.code;
  mut int32_t total = combine(first, await answer());
  for (mut int32_t index = 0; index < 2; index++) {
    int32_t step = await forward(answer());
    total = total + step + base;
  }
  return total;
}
async expected<int32_t, int32_t> fallible(int32_t input) {
  if (input > 0) {
    return input;
  }
  return unexpected(input);
}
async expected<int32_t, int32_t> propagate(int32_t input) {
  int32_t value = ?await fallible(input);
  return value + 1;
}
struct Cell {
  mut int32_t value;
  mut int32_t& operator[](int32_t index) mut { return this.value; }
};
Reply make() {
  Reply reply{.code = 1};
  return reply;
}
int32_t inspect(Reply& left, int32_t right) { return left.code + right; }
async int32_t borrows() {
  mut Cell cell{.value = 0};
  cell[0] = await forward(answer());
  return inspect(make(), await forward(answer())) + cell.value;
}
async int32_t countdown(int32_t value) {
  if (value == 0) {
    return 0;
  }
  return await countdown(value - 1) + 1;
}
int main() { return 0; }
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-frames/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

void printErrors(const lang::MirVerificationResult &result) {
  for (const auto &error : result.errors)
    std::cerr << "  error: body " << static_cast<int>(error.bodyKind) << '/'
              << error.owner << " bb" << error.block << " i"
              << error.instruction << ": " << error.message << '\n';
}

lang::OptimizedProgram optimize(const lang::FrontendResult &frontend,
                                lang::OptimizationLevel level) {
  return lang::OptimizationPipeline().run(
      lang::OptimizationRequest{.hir = frontend.hir,
                                .mir = frontend.mir,
                                .level = level,
                                .target = lang::TargetInfo::host(),
                                .nativeProof = frontend.nativeRegionProof()});
}

void loweredAtEveryLevel(const lang::FrontendResult &frontend) {
  for (const auto level :
       {lang::OptimizationLevel::O0, lang::OptimizationLevel::O1,
        lang::OptimizationLevel::O2, lang::OptimizationLevel::O3}) {
    const lang::OptimizedProgram optimized = optimize(frontend, level);
    printErrors(optimized.report.outputVerification);
    expect(optimized.valid(), "the optimizer lowers and verifies async frames "
                              "at level " +
                                  std::to_string(static_cast<int>(level)));
    std::size_t lowered = 0;
    std::size_t records = 0;
    for (const auto &function : optimized.mir.functionInstances()) {
      if (!function.body.async)
        continue;
      expect(function.async.has_value() && function.body.asyncResume,
             "every async body is lowered");
      for (const auto &block : function.body.blocks)
        expect(block.terminator.kind != lang::MirTerminatorKind::Suspend &&
                   block.terminator.kind !=
                       lang::MirTerminatorKind::PropagateFailure,
               "a resume body neither suspends unlowered nor propagates");
      ++lowered;
    }
    for (const auto &record : optimized.report.transformations)
      records += record.kind == lang::MirTransformKind::AsyncFrame;
    expect(lowered == 8 && records == lowered,
           "each async function has one frame-lowering record");
    const auto verified = lang::verifyMirProgram(optimized.mir);
    printErrors(verified);
    expect(verified.valid(), "the lowered program verifies on its own");
  }
}

// A lowered program, and the async function to forge in it: the first one
// that suspends and whose frame holds a slot of `kind`.
struct Forgery {
  lang::OptimizedProgram optimized;
  lang::MirFunctionInstance *function = nullptr;
};

Forgery forgeable(const lang::FrontendResult &frontend,
                  lang::MirAsyncSlotKind kind) {
  Forgery forgery{.optimized = optimize(frontend, lang::OptimizationLevel::O0)};
  for (auto &function :
       lang::MirProgramTestAccess::functions(forgery.optimized.mir))
    if (function.async && !function.async->frame.states.empty() &&
        std::any_of(function.async->frame.slots.begin(),
                    function.async->frame.slots.end(),
                    [&](const lang::MirAsyncSlot &slot) {
                      return slot.kind == kind;
                    })) {
      forgery.function = &function;
      break;
    }
  expect(forgery.function != nullptr,
         "the fixture has a suspending frame to forge");
  return forgery;
}

// The forged program fails verification, with an error naming `expected`.
void rejected(const lang::MirProgram &program, std::string_view expected,
              const std::string &message) {
  const auto result = lang::verifyMirProgram(program);
  const bool named =
      std::any_of(result.errors.begin(), result.errors.end(),
                  [&](const lang::MirVerificationError &error) {
                    return error.message.find(expected) != std::string::npos;
                  });
  if (!named)
    printErrors(result);
  expect(!result.valid() && named, message);
}

// Every state's await has one source location, for a failure report.
void forgedAwaitLocations(const lang::FrontendResult &frontend) {
  const auto forge = [&](std::string_view what, auto change) {
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Parameter);
    if (forgery.function == nullptr)
      return;
    auto &locations = forgery.function->body.awaitLocations;
    expect(!locations.empty(), "the forged frame locates its awaits");
    change(locations);
    rejected(forgery.optimized.mir, "no source location of its await",
             "MIR rejects " + std::string(what));
  };
  using Locations = std::vector<lang::MirAwaitLocation>;
  forge("a state without a location", [](Locations &rows) { rows.clear(); });
  forge("a location without a line",
        [](Locations &rows) { rows.front().line = 0; });
  forge("a location in an unknown source",
        [](Locations &rows) { rows.front().sourceUnit = 1u << 20; });
  forge("two locations of one await",
        [](Locations &rows) { rows.push_back(rows.front()); });
}

// Residency (RFC 0015 question 6): forged slot tables that leave a root
// live across a suspension out of the frame, or that put two slots live at
// once into one storage.
void forgedResidency(const lang::FrontendResult &frontend) {
  {
    // A root whose storage is live across a suspension becomes a stack slot:
    // its slot leaves the table and its places lose their frame slot.
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Place);
    bool forged = false;
    if (forgery.function != nullptr) {
      auto &slots = forgery.function->async->frame.slots;
      const auto root = std::find_if(
          slots.begin(), slots.end(), [](const lang::MirAsyncSlot &slot) {
            return slot.kind == lang::MirAsyncSlotKind::Place;
          });
      const auto index = static_cast<std::uint32_t>(root - slots.begin());
      slots.erase(root);
      for (auto &place : forgery.function->body.places)
        if (place.frameSlot && *place.frameSlot == index)
          place.frameSlot.reset();
        else if (place.frameSlot && *place.frameSlot > index)
          --*place.frameSlot;
      forged = true;
    }
    expect(forged, "the forged frame has a resident root");
    rejected(forgery.optimized.mir, "which is live across a suspension",
             "MIR rejects a root live across a suspension left on the stack");
  }
  {
    // Two slots whose storage is live at once share one storage: the first
    // slot that opened a storage of its own joins the storage before it.
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Place);
    bool forged = false;
    if (forgery.function != nullptr) {
      auto &slots = forgery.function->async->frame.slots;
      const std::size_t parameters =
          forgery.function->async->ramp.parameterSlots.size();
      if (slots.size() > parameters + 1) {
        const std::uint32_t first = slots[parameters].storage;
        for (std::size_t index = parameters + 1; index < slots.size(); ++index)
          if (slots[index].storage > first) {
            slots[index].storage = first;
            forged = true;
            break;
          }
      }
    }
    expect(forged, "the forged frame has two storages");
    rejected(forgery.optimized.mir, "share storage while both may be live",
             "MIR rejects two simultaneously live slots in one storage");
  }
  {
    // A local shares a parameter's storage, which the ramp writes before
    // the body runs.
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Parameter);
    bool forged = false;
    if (forgery.function != nullptr) {
      auto &slots = forgery.function->async->frame.slots;
      const std::size_t parameters =
          forgery.function->async->ramp.parameterSlots.size();
      if (parameters > 0 && slots.size() > parameters) {
        slots[parameters].storage = slots[0].storage;
        forged = true;
      }
    }
    expect(forged, "the forged frame has a parameter and a local slot");
    rejected(forgery.optimized.mir, "share storage while both may be live",
             "MIR rejects a local sharing a parameter's storage");
  }
  {
    // Storage the derivation shares is split: the table no longer matches
    // the one the body re-derives.
    Forgery forgery{.optimized =
                        optimize(frontend, lang::OptimizationLevel::O0)};
    bool forged = false;
    for (auto &function :
         lang::MirProgramTestAccess::functions(forgery.optimized.mir)) {
      if (!function.async || forged)
        continue;
      auto &slots = function.async->frame.slots;
      std::uint32_t storages = 0;
      for (const auto &slot : slots)
        storages = std::max(storages, slot.storage + 1);
      std::set<std::uint32_t> seen;
      for (auto &slot : slots)
        if (!seen.insert(slot.storage).second) {
          slot.storage = storages;
          forgery.function = &function;
          forged = true;
          break;
        }
    }
    expect(forged, "the fixture shares a frame storage");
    rejected(forgery.optimized.mir, "is not in its storage",
             "MIR rejects a slot moved out of its derived storage");
  }
}

// Child-frame placement (RFC 0015 question 6, slice 6 phase 1b): the frame
// of a directly awaited call lives in its caller's frame. A forged table
// that inlines a task the body moves, a call that closes a recursion cycle,
// a frame in a synchronous caller, or that heap-allocates a frame the rule
// places inline, is rejected.
void forgedPlacement(const lang::FrontendResult &frontend) {
  // The function whose calls include one placed as `placement`, and that
  // call.
  struct Placed {
    lang::OptimizedProgram optimized;
    lang::MirFunctionInstance *function = nullptr;
    lang::MirAsyncCall *call = nullptr;
  };
  const auto placed = [&](lang::MirAsyncPlacement placement) {
    Placed found{.optimized = optimize(frontend, lang::OptimizationLevel::O0)};
    for (auto &function :
         lang::MirProgramTestAccess::functions(found.optimized.mir)) {
      if (!function.async || found.call != nullptr)
        continue;
      for (auto &call : function.async->frame.calls)
        if (call.placement == placement && found.call == nullptr) {
          found.function = &function;
          found.call = &call;
        }
    }
    expect(found.call != nullptr, "the fixture places a call as forged");
    return found;
  };
  // Inlines `call`: a child-frame slot of its own storage, after every slot.
  const auto inlineCall = [](lang::MirFunctionInstance &function,
                             lang::MirAsyncCall &call) {
    auto &slots = function.async->frame.slots;
    std::uint32_t storages = 0;
    for (const auto &slot : slots)
      storages = std::max(storages, slot.storage + 1);
    lang::MirValueId result = 0;
    lang::SemanticType type = lang::SemanticType::Unknown;
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.id == call.instruction && instruction.result) {
          result = *instruction.result;
          type = instruction.info.type;
        }
    call.placement = lang::MirAsyncPlacement::Inline;
    call.slot = static_cast<std::uint32_t>(slots.size());
    slots.push_back({.kind = lang::MirAsyncSlotKind::ChildFrame,
                     .value = result,
                     .callee = call.callee,
                     .instruction = call.instruction,
                     .type = type,
                     .storage = storages});
  };
  {
    // `forward(answer())` moves answer's task into forward's frame.
    Placed forgery = placed(lang::MirAsyncPlacement::Moved);
    if (forgery.call != nullptr)
      inlineCall(*forgery.function, *forgery.call);
    rejected(forgery.optimized.mir,
             "inline, but the rule places it on the heap: its task leaves",
             "MIR rejects an inline frame for a moved task");
  }
  {
    // `await countdown(value - 1)` inside countdown.
    Placed forgery = placed(lang::MirAsyncPlacement::Recursive);
    if (forgery.call != nullptr)
      inlineCall(*forgery.function, *forgery.call);
    rejected(forgery.optimized.mir,
             "inline, but the rule places it on the heap: it closes a cycle",
             "MIR rejects an inline frame on a recursion cycle");
  }
  {
    // A call the rule places inline allocates its frame instead.
    Placed forgery = placed(lang::MirAsyncPlacement::Inline);
    if (forgery.call != nullptr) {
      auto &slots = forgery.function->async->frame.slots;
      slots.erase(slots.begin() + forgery.call->slot);
      forgery.call->placement = lang::MirAsyncPlacement::Moved;
      forgery.call->slot = 0;
    }
    rejected(forgery.optimized.mir, "but the rule places it inline",
             "MIR rejects a heap frame the rule places inline");
  }
  {
    // A synchronous caller cannot hold a child frame: give `main` the frame
    // record, inline call included, of an async caller.
    Placed forgery = placed(lang::MirAsyncPlacement::Inline);
    bool forged = false;
    if (forgery.call != nullptr)
      for (auto &function :
           lang::MirProgramTestAccess::functions(forgery.optimized.mir))
        if (!function.body.async && !function.async &&
            function.entryKind != lang::ProgramEntryKind::None && !forged) {
          function.async = forgery.function->async;
          forged = true;
        }
    expect(forged, "the fixture has a synchronous entry to forge");
    rejected(forgery.optimized.mir, "does not describe its resume body",
             "MIR rejects a child frame in a synchronous caller");
  }
}

void forgedFrames(const lang::FrontendResult &frontend) {
  {
    // A value live across a suspension loses its frame slot.
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Value);
    if (forgery.function != nullptr) {
      auto &slots = forgery.function->async->frame.slots;
      slots.erase(std::find_if(
          slots.begin(), slots.end(), [](const lang::MirAsyncSlot &slot) {
            return slot.kind == lang::MirAsyncSlotKind::Value;
          }));
      rejected(forgery.optimized.mir, "frame slot",
               "MIR rejects a frame that does not spill a crossing value");
    }
  }
  {
    // A place of a frame-resident root is stored outside the frame.
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Place);
    bool dropped = false;
    if (forgery.function != nullptr)
      for (auto &place : forgery.function->body.places)
        if (place.frameSlot && !dropped) {
          place.frameSlot.reset();
          dropped = true;
        }
    expect(dropped, "the forged frame has a slotted place");
    rejected(forgery.optimized.mir, "frame slot",
             "MIR rejects a live place dropped from its frame slot");
  }
  {
    // A suspension stores another state than the one its resume block has.
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Place);
    bool forged = false;
    if (forgery.function != nullptr)
      for (auto &block : forgery.function->body.blocks)
        if (block.terminator.kind == lang::MirTerminatorKind::SuspendReturn &&
            !forged) {
          auto &store = block.instructions.back();
          store.operands.front().literal = lang::Literal{std::uint64_t{0}};
          forged = true;
        }
    expect(forged, "the forged frame has a suspension");
    rejected(forgery.optimized.mir, "state",
             "MIR rejects a suspension that stores the wrong state");
  }
  {
    // A suspension is left unlowered in the resume body.
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Place);
    bool forged = false;
    if (forgery.function != nullptr)
      for (auto &block : forgery.function->body.blocks)
        if (block.terminator.kind == lang::MirTerminatorKind::SuspendReturn &&
            !forged) {
          block.instructions.pop_back();
          block.terminator.kind = lang::MirTerminatorKind::Suspend;
          forged = true;
        }
    rejected(forgery.optimized.mir, "uspen",
             "MIR rejects a Suspend left in a resume body");
  }
  {
    // The ramp does not move each parameter into its own slot.
    Forgery forgery = forgeable(frontend, lang::MirAsyncSlotKind::Parameter);
    if (forgery.function != nullptr)
      forgery.function->async->ramp.parameterSlots.clear();
    rejected(forgery.optimized.mir, "ramp",
             "MIR rejects a ramp that drops a parameter");
  }
}

void forgedReplay(const lang::FrontendResult &frontend) {
  const lang::OptimizedProgram optimized =
      optimize(frontend, lang::OptimizationLevel::O0);
  expect(lang::verifyMirOptimizationCoherence(optimized.sourceMir(),
                                              optimized.mir,
                                              optimized.report.transformations)
             .valid(),
         "frame lowering replays from source MIR");

  // A frame-lowering record the source does not replay to.
  std::vector<lang::MirTransformRecord> records =
      optimized.report.transformations;
  const auto frame = std::find_if(
      records.begin(), records.end(), [](const lang::MirTransformRecord &r) {
        return r.kind == lang::MirTransformKind::AsyncFrame;
      });
  if (frame != records.end())
    frame->relatedBlocks.push_back(frame->block);
  const auto missing = lang::verifyMirOptimizationCoherence(
      optimized.sourceMir(), optimized.mir, records);
  expect(!missing.valid() &&
             std::any_of(missing.errors.begin(), missing.errors.end(),
                         [](const lang::MirVerificationError &error) {
                           return error.message.find("do not replay") !=
                                  std::string::npos;
                         }),
         "coherence rejects a frame record that does not replay");

  // A lowered frame that differs from the one the source replays to: its
  // slots are reordered.
  lang::MirProgram reordered = optimized.mir;
  bool forged = false;
  for (auto &function : lang::MirProgramTestAccess::functions(reordered))
    if (function.async && function.async->frame.slots.size() > 1 && !forged) {
      std::swap(function.async->frame.slots.front(),
                function.async->frame.slots.back());
      forged = true;
    }
  expect(forged && !lang::verifyMirOptimizationCoherence(
                        optimized.sourceMir(), reordered,
                        optimized.report.transformations)
                        .valid(),
         "coherence rejects a lowered frame the source does not replay to");
}

} // namespace
} // namespace async_frames

// Draft RFC 0015, async slices 1e and 3d: the completion hook. Every async
// function names std.async's `gti_internal::async_completed` by its
// declaration identity in that standard unit, never by a name a program
// could also declare; every frame calls it when its body returns. The frame
// header's fields are read and written only through plain accessors, each
// bound to its own prelude declaration.
namespace async_completion {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view queued = R"(
import std.async;
async int32_t answer() { return 42; }
async int32_t outer() { return await answer(); }
int main() { return std::async::run(outer()) == 42 ? 0 : 1; }
)";

// The same spelling, declared by the program, which does not import
// std.async: its async functions are not bound to it.
constexpr std::string_view spoofed = R"(
namespace gti_internal {
  void async_completed(gti_internal::async_waker frame) {}
}
async int32_t answer() { return 42; }
int main() { return 0; }
)";

lang::FrontendResult analyze(std::string_view source) {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-completion/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

bool names(const lang::MirVerificationResult &result,
           std::string_view expected) {
  return std::any_of(result.errors.begin(), result.errors.end(),
                     [&](const lang::MirVerificationError &error) {
                       return error.message.find(expected) != std::string::npos;
                     });
}

void boundByIdentity() {
  lang::FrontendResult frontend = analyze(queued);
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the run-queue fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  std::optional<lang::HirFunctionInstanceId> target;
  std::size_t async = 0;
  for (const auto &function : frontend.mir.functionInstances()) {
    if (!function.body.async)
      continue;
    ++async;
    expect(function.asyncCompletionTarget.has_value() &&
               (!target || *target == *function.asyncCompletionTarget),
           "every async function names the one completion hook");
    if (function.asyncCompletionTarget)
      target = function.asyncCompletionTarget;
  }
  expect(async == 2 && target.has_value(),
         "the fixture's two async functions are bound");
  const auto verified = lang::verifyMirProgram(frontend.mir);
  expect(verified.valid(), "the bound program verifies");
  if (!target)
    return;
  const lang::MirFunctionInstance *hook =
      frontend.mir.findFunctionInstance(*target);
  expect(hook != nullptr && hook->parameterTypes.size() == 1 &&
             hook->returnType == lang::SemanticType::Void && !hook->body.async,
         "the hook takes the completed frame and returns void");

  // A forged target: the async function itself, then functions of other
  // signatures: the entry (no parameters, int32_t) and a one-parameter void
  // function that does not take a waker.
  auto &functions = lang::MirProgramTestAccess::functions(frontend.mir);
  lang::MirFunctionInstance *forged = nullptr;
  std::optional<lang::HirFunctionInstanceId> entry;
  std::optional<lang::HirFunctionInstanceId> nonWaker;
  for (auto &function : functions) {
    if (function.body.async && forged == nullptr)
      forged = &function;
    if (function.entryKind != lang::ProgramEntryKind::None)
      entry = function.id;
    if (!nonWaker && hook != nullptr && !function.body.async &&
        function.returnType == lang::SemanticType::Void &&
        function.parameterTypes.size() == 1 &&
        function.parameterTypes.front() != hook->parameterTypes.front())
      nonWaker = function.id;
  }
  const auto rejects =
      [&](std::optional<lang::HirFunctionInstanceId> replacement,
          const std::string &message) {
        const auto saved = forged->asyncCompletionTarget;
        forged->asyncCompletionTarget = replacement;
        expect(names(lang::verifyMirProgram(frontend.mir), "completion target"),
               message);
        forged->asyncCompletionTarget = saved;
      };
  rejects(forged->id, "MIR rejects an async function completing into itself");
  expect(entry.has_value(), "the fixture has an entry function");
  if (entry)
    rejects(*entry, "MIR rejects a completion target of another signature");
  expect(nonWaker.has_value(), "the fixture has a one-parameter void function "
                               "that takes no waker");
  if (nonWaker)
    rejects(*nonWaker, "MIR rejects a completion hook that takes no waker");
}

lang::OptimizedProgram lowered(const lang::FrontendResult &frontend) {
  return lang::OptimizationPipeline().run(
      lang::OptimizationRequest{.hir = frontend.hir,
                                .mir = frontend.mir,
                                .level = lang::OptimizationLevel::O0,
                                .target = lang::TargetInfo::host(),
                                .nativeProof = frontend.nativeRegionProof()});
}

// After frame lowering every Return of a resume body calls the hook
// (AsyncComplete) and the frame record names the instance's own target.
void completionAfterLowering() {
  const lang::FrontendResult frontend = analyze(queued);
  if (!frontend.canGenerateCode())
    return;
  const lang::OptimizedProgram optimized = lowered(frontend);
  expect(optimized.valid() && lang::verifyMirProgram(optimized.mir).valid(),
         "the lowered run-queue fixture verifies");
  const auto forge = [&](auto &&edit, std::string_view expected,
                         const std::string &message) {
    lang::MirProgram program = optimized.mir;
    bool edited = false;
    for (auto &function : lang::MirProgramTestAccess::functions(program))
      if (!edited && function.async)
        edited = edit(function);
    expect(edited, "the forgery found its target: " + message);
    const auto result = lang::verifyMirProgram(program);
    expect(!result.valid() && names(result, expected), message);
  };
  forge(
      [](lang::MirFunctionInstance &function) {
        function.async->completionTarget.reset();
        return true;
      },
      "frame", "MIR rejects a frame record that lost its completion hook");
  forge(
      [&](lang::MirFunctionInstance &function) {
        // Another function of the hook's exact signature would satisfy a
        // shape check; the record must still name the instance's target.
        function.async->completionTarget = function.id;
        return true;
      },
      "completion hook",
      "MIR rejects a frame record naming another completion target");
  forge(
      [](lang::MirFunctionInstance &function) {
        for (auto &block : function.body.blocks)
          for (auto &instruction : block.instructions)
            if (instruction.kind == lang::MirInstructionKind::AsyncComplete) {
              instruction.functionTarget.reset();
              return true;
            }
        return false;
      },
      "frame", "MIR rejects a completion that calls no hook");
  forge(
      [](lang::MirFunctionInstance &function) {
        for (auto &block : function.body.blocks)
          if (!block.instructions.empty() &&
              block.instructions.back().kind ==
                  lang::MirInstructionKind::AsyncComplete) {
            block.instructions.pop_back();
            return true;
          }
        return false;
      },
      "completes the frame",
      "MIR rejects a resume body that returns without completing");
}

// Each header accessor keeps the shape of the field it names: its handle, the
// field's type in and out, and no failure. An accessor rewritten into the
// operation of a field of another shape is rejected. (Which of two fields of
// one shape an accessor names is bound by its prelude declaration, as for
// every intrinsic.)
void accessorsKeepTheirFieldShape() {
  const lang::FrontendResult frontend = analyze(queued);
  if (!frontend.canGenerateCode())
    return;
  using lang::IntrinsicKind;
  const std::pair<IntrinsicKind, IntrinsicKind> swaps[] = {
      {IntrinsicKind::AsyncWakerWaiter, IntrinsicKind::AsyncWakerFlags},
      {IntrinsicKind::AsyncWakerSetPark, IntrinsicKind::AsyncWakerSetWaitToken},
      {IntrinsicKind::AsyncWakerSetWaiter, IntrinsicKind::AsyncWakerWaiter},
      {IntrinsicKind::AsyncTaskFrame, IntrinsicKind::AsyncWakerWait},
      {IntrinsicKind::AsyncWakerDone, IntrinsicKind::AsyncWakerPark},
      {IntrinsicKind::AsyncWakerPark, IntrinsicKind::AsyncWakerGroup},
  };
  for (const auto &[from, to] : swaps) {
    lang::MirProgram program = frontend.mir;
    bool swapped = false;
    for (const auto address : lang::enumerateMirBodyAddresses(program)) {
      auto *body = lang::findMirBody(program, address);
      if (body == nullptr || swapped)
        continue;
      for (auto &block : body->blocks)
        for (auto &instruction : block.instructions)
          if (!swapped && instruction.kind == lang::MirInstructionKind::Call &&
              instruction.intrinsic == from) {
            instruction.intrinsic = to;
            swapped = true;
          }
    }
    const std::string name =
        "header accessor " + std::to_string(static_cast<int>(from));
    expect(swapped, "std.async uses " + name);
    expect(
        names(lang::verifyMirProgram(program), "async frame header operation"),
        "MIR rejects " + name + " rewritten into another field's shape");
  }
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified accessors verify");
}

void spoofedNameIsNotBound() {
  const lang::FrontendResult frontend = analyze(spoofed);
  if (!frontend.canGenerateCode()) {
    // The program may not declare in gti_internal at all; either way it
    // cannot become the completion hook.
    expect(!frontend.diagnostics.empty(),
           "a rejected spoof says why it was rejected");
    return;
  }
  for (const auto &function : frontend.mir.functionInstances())
    expect(!function.asyncCompletionTarget.has_value(),
           "a program's own gti_internal::async_completed is not the hook");
}

} // namespace
} // namespace async_completion

GTI_UNIT_TEST(async_completion_binding) {
  async_completion::boundByIdentity();
  async_completion::completionAfterLowering();
  async_completion::accessorsKeepTheirFieldShape();
  async_completion::spoofedNameIsNotBound();
  return async_completion::failures == 0 ? 0 : 1;
}

// Draft RFC 0015, async slice 1f: task loans. An async instance's result
// contract is synthesized from its parameters, never inferred from the body:
// it names exactly the reference and borrowed-state parameters, or the
// `static` origin when there are none. The task-consumption audit also sees a
// task that an aggregate owns, and an aggregate emptied by moving out the one
// field that owns its task.
namespace async_loans {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view source = R"(
import std.async;
struct Buffer {
  mut int32_t size;
};
class Pending {
public:
  mut std::task<int32_t> task;
  Pending(std::task<int32_t> task) : task(std::move(task)) {}
};
async int32_t answer() { return 1; }
async int32_t fill(mut Buffer& buffer, Buffer& seen, int32_t extra) {
  buffer.size += seen.size + extra;
  return buffer.size;
}
async int32_t caller() {
  mut Buffer buffer{.size = 1};
  Buffer seen{.size = 2};
  mut Pending pending{fill(buffer, seen, 3)};
  auto task = std::move(pending.task);
  int32_t got = await task;
  int32_t more = await answer();
  return got + more;
}
int main() { return 0; }
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-loans/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

// The async instance with `arity` parameters (fill has three; answer and
// caller none, and only caller suspends).
lang::MirFunctionInstance *asyncInstance(lang::MirProgram &program,
                                         std::size_t arity, bool suspends) {
  for (auto &function : lang::MirProgramTestAccess::functions(program)) {
    if (!function.body.async || function.parameterTypes.size() != arity)
      continue;
    const bool hasSuspend = std::any_of(
        function.body.blocks.begin(), function.body.blocks.end(),
        [](const lang::MirBlock &block) {
          return block.terminator.kind == lang::MirTerminatorKind::Suspend;
        });
    if (hasSuspend == suspends)
      return &function;
  }
  return nullptr;
}

void synthesizedContracts() {
  const lang::FrontendResult frontend = analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the task loan fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified task loan program verifies");

  {
    lang::MirProgram program = frontend.mir;
    const auto *fill = asyncInstance(program, 3, false);
    const auto *answer = asyncInstance(program, 0, false);
    expect(fill != nullptr &&
               fill->returnBorrowOrigin == lang::BorrowOriginKind::Argument &&
               fill->explicitReturnBorrowOrigin &&
               fill->returnBorrowAccess == lang::AccessMode::Mutable &&
               fill->returnBorrowParameter == 0 &&
               fill->returnBorrowParameters == std::vector<std::size_t>{0, 1} &&
               !fill->completeReturnBorrow,
           "fill's task holds its two reference parameters, the mutable "
           "one first");
    expect(answer != nullptr &&
               answer->returnBorrowOrigin == lang::BorrowOriginKind::Global,
           "a task without borrowing parameters is implicitly static");
  }

  const auto forged = [&](const char *message, auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    mutate(program);
    expect(!lang::verifyMirProgram(program).valid(), message);
  };
  forged("MIR rejects a task contract that drops a borrowing parameter",
         [](lang::MirProgram &program) {
           if (auto *fill = asyncInstance(program, 3, false)) {
             fill->returnBorrowParameters.clear();
             fill->returnBorrowParameter = 0;
           }
         });
  forged("MIR rejects a task contract that names a by-value parameter",
         [](lang::MirProgram &program) {
           if (auto *fill = asyncInstance(program, 3, false))
             fill->returnBorrowParameters = {0, 1, 2};
         });
  forged("MIR rejects a borrowing task contract that borrows nothing",
         [](lang::MirProgram &program) {
           if (auto *fill = asyncInstance(program, 3, false)) {
             fill->returnBorrowOrigin = lang::BorrowOriginKind::None;
             fill->returnBorrowParameters.clear();
           }
         });
  forged("MIR rejects a task contract inferred rather than declared",
         [](lang::MirProgram &program) {
           if (auto *fill = asyncInstance(program, 3, false))
             fill->explicitReturnBorrowOrigin = false;
         });
  forged("MIR rejects a dependency-free task that is not static",
         [](lang::MirProgram &program) {
           if (auto *answer = asyncInstance(program, 0, false))
             answer->returnBorrowOrigin = lang::BorrowOriginKind::None;
         });
}

// Keeping the task in the aggregate's field leaves the aggregate owning a
// task that may still run where its scope ends.
void aggregateOwnedTask() {
  const lang::FrontendResult frontend = analyze();
  if (!frontend.canGenerateCode())
    return;
  lang::MirProgram program = frontend.mir;
  std::vector<lang::SemanticType> taskTypes;
  for (const auto &instance : program.classInstances())
    if (instance.compilerCapability ==
        lang::CompilerCapabilityTypeKind::AsyncTask)
      taskTypes.push_back(instance.type);
  auto *caller = asyncInstance(program, 0, true);
  bool forgedMove = false;
  if (caller != nullptr)
    for (auto &block : caller->body.blocks)
      for (auto &instruction : block.instructions)
        for (auto &operand : instruction.operands) {
          const lang::MirPlace *place = caller->body.findPlace(operand.place);
          if (operand.kind == lang::MirOperandKind::Move && place &&
              place->projections.size() == 1 &&
              std::find(taskTypes.begin(), taskTypes.end(), place->type) !=
                  taskTypes.end()) {
            operand.kind = lang::MirOperandKind::Copy;
            forgedMove = true;
          }
        }
  expect(forgedMove, "the fixture moves the task out of its aggregate");
  if (!forgedMove)
    return;
  const lang::MirBodyAddress address{.kind = lang::MirBodyKind::Function,
                                     .owner = caller->id};
  const auto finding =
      lang::firstMirLiveTaskDrop(program, caller->body, address);
  expect(finding.has_value(),
         "the task audit finds the aggregate that still owns its task");
  expect(!lang::verifyMirProgram(program).valid(),
         "MIR rejects destroying an aggregate that may still own a task");
}

} // namespace
} // namespace async_loans

GTI_UNIT_TEST(async_task_loans) {
  async_loans::synthesizedContracts();
  async_loans::aggregateOwnedTask();
  return async_loans::failures == 0 ? 0 : 1;
}

// Async slice 3a: a call with two by-value task parameters composes one
// result loan from both tasks. The primary supplier holds the call's declared
// access (a task type grants exclusive access, so a shared task is relayed
// exclusively, never more weakly); every other supplier keeps its own
// argument's access, including a second shared lender of the primary's own
// place.
namespace async_suppliers {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view source = R"(
import std.async;
struct Buffer {
  mut int32_t size;
};
async int32_t peek(Buffer& buffer) { return buffer.size; }
async int32_t bump(mut Buffer& buffer) {
  buffer.size += 1;
  return buffer.size;
}
async int32_t both(std::task<int32_t> first, std::task<int32_t> second) {
  int32_t a = await first;
  int32_t b = await second;
  return a + b;
}
async int32_t mixed() {
  mut Buffer x{.size = 1};
  Buffer y{.size = 2};
  return await both(bump(x), peek(y));
}
async int32_t upgraded() {
  mut Buffer x{.size = 1};
  Buffer y{.size = 2};
  return await both(peek(y), bump(x));
}
async int32_t shared() {
  Buffer z{.size = 3};
  return await both(peek(z), peek(z));
}
int main() { return 0; }
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-suppliers/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

enum class Shape { Mixed, Upgraded, Shared };

// The composed call of `both` in the caller of the given shape: its result
// loan has one additional dependency, mutable for `upgraded`, shared on
// another place for `mixed`, and shared on the primary's place for `shared`.
struct Composed {
  lang::MirInstruction *call = nullptr;
  lang::MirLoan *loan = nullptr;
};

Composed findComposed(lang::MirProgram &program, Shape shape) {
  for (auto &function : lang::MirProgramTestAccess::functions(program)) {
    if (!function.body.async)
      continue;
    for (auto &block : function.body.blocks)
      for (auto &instruction : block.instructions) {
        if (instruction.kind != lang::MirInstructionKind::Call ||
            instruction.borrowArguments.size() != 2 || !instruction.loan)
          continue;
        lang::MirLoan *loan = nullptr;
        for (auto &candidate : function.body.loans)
          if (candidate.id == *instruction.loan)
            loan = &candidate;
        if (loan == nullptr || loan->additionalDependencies.size() != 1)
          continue;
        const auto &extra = loan->additionalDependencies.front();
        const bool samePlace = extra.source == loan->source;
        const bool matches =
            shape == Shape::Shared
                ? samePlace && extra.access == lang::AccessMode::ReadOnly
            : shape == Shape::Mixed
                ? !samePlace && extra.access == lang::AccessMode::ReadOnly
                : !samePlace && extra.access == lang::AccessMode::Mutable;
        if (matches)
          return {&instruction, loan};
      }
  }
  return {};
}

void composedSuppliers() {
  const lang::FrontendResult frontend = analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the two-task fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified two-task program verifies");
  {
    lang::MirProgram program = frontend.mir;
    for (const auto shape : {Shape::Mixed, Shape::Upgraded, Shape::Shared}) {
      const auto found = findComposed(program, shape);
      expect(found.loan != nullptr &&
                 found.loan->access == lang::AccessMode::Mutable,
             "each composed task call holds its primary supplier at the "
             "call's exclusive access and its other supplier at its own");
    }
  }
  const auto forged = [&](const char *message, Shape shape, auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    const auto found = findComposed(program, shape);
    expect(found.loan != nullptr, message);
    if (found.loan == nullptr)
      return;
    mutate(found);
    // Only the identical code shows that some of these are harmless: nothing
    // reads the record of the loan that they change.
    expect(gti_test::refusedOrWithoutEffect(frontend, program, message),
           message);
  };
  forged("MIR rejects an exclusive task supplier relayed as shared",
         Shape::Upgraded, [](const Composed &found) {
           found.loan->additionalDependencies.front().access =
               lang::AccessMode::ReadOnly;
         });
  forged("MIR rejects a shared secondary supplier relayed as exclusive",
         Shape::Mixed, [](const Composed &found) {
           found.loan->additionalDependencies.front().access =
               lang::AccessMode::Mutable;
         });
  forged("MIR rejects a composed loan that drops a second lender of the "
         "primary's place",
         Shape::Shared, [](const Composed &found) {
           found.loan->additionalDependencies.clear();
         });
  forged("MIR rejects an exclusive primary supplier relayed as shared",
         Shape::Mixed, [](const Composed &found) {
           found.call->borrowAccess = lang::AccessMode::ReadOnly;
           found.loan->access = lang::AccessMode::ReadOnly;
         });
}

} // namespace
} // namespace async_suppliers

GTI_UNIT_TEST(async_task_suppliers) {
  async_suppliers::composedSuppliers();
  return async_suppliers::failures == 0 ? 0 : 1;
}

// A consuming (`&&`) member owns its receiver like a by-value parameter: the
// task audit holds the member to the tasks its receiver's fields own, and a
// non-consuming call on a moved receiver destroys the task it still owns.
namespace async_consuming_receiver {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view source = R"(
import std.async;
async int32_t compute(int32_t value) {
  await std::async::yield_now();
  return value * 2;
}
class Tracked {
  int32_t id;
public:
  Tracked(int32_t id) : id(id) {}
  Tracked(Tracked&& other) = default;
  ~Tracked() {}
};
class Job {
public:
  mut std::task<int32_t> work;
  Job(std::task<int32_t> work) : work(std::move(work)) {}
  int32_t finish() && { return std::async::run(std::move(this.work)); }
};
class Labeled {
public:
  Tracked tag;
  mut std::task<int32_t> work;
  Labeled(std::task<int32_t> work) : tag(Tracked(1)), work(std::move(work)) {}
  int32_t finish() && { return std::async::run(std::move(this.work)); }
};
int main() {
  Job job{compute(1)};
  Labeled labeled{compute(2)};
  return std::move(job).finish() + std::move(labeled).finish() == 6 ? 0 : 1;
}
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-consuming-receiver/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

// The consuming member whose receiver class has `fields` fields, one of
// them a task (Job has one, Labeled two).
lang::MirFunctionInstance *consumingMember(lang::MirProgram &program,
                                           std::size_t fields) {
  const auto isTask = [&](const lang::SemanticType &type) {
    for (const auto &instance : program.classInstances())
      if (instance.type == type &&
          instance.compilerCapability ==
              lang::CompilerCapabilityTypeKind::AsyncTask)
        return true;
    return false;
  };
  for (auto &function : lang::MirProgramTestAccess::functions(program))
    if (function.receiverMutability == lang::ReceiverMutability::Consuming &&
        function.owner)
      if (const auto *owner = program.findClassInstance(*function.owner);
          owner != nullptr && owner->declaredFields.size() == fields &&
          std::any_of(owner->declaredFields.begin(),
                      owner->declaredFields.end(),
                      [&](const auto &field) { return isTask(field.type); }))
        return &function;
  return nullptr;
}

lang::MirFunctionInstance *entry(lang::MirProgram &program) {
  for (auto &function : lang::MirProgramTestAccess::functions(program))
    if (function.entryKind != lang::ProgramEntryKind::None)
      return &function;
  return nullptr;
}

std::optional<lang::MirBorrowAuditFinding>
finding(const lang::MirProgram &program,
        const lang::MirFunctionInstance &function) {
  return lang::firstMirLiveTaskDrop(
      program, function.body,
      {.kind = lang::MirBodyKind::Function, .owner = function.id});
}

void consumingReceivers() {
  const lang::FrontendResult frontend = analyze();
  expect(frontend.canGenerateCode(), "the consuming-receiver fixture checks");
  if (!frontend.canGenerateCode())
    return;
  {
    lang::MirProgram program = frontend.mir;
    for (const std::size_t fields : {1u, 2u}) {
      auto *member = consumingMember(program, fields);
      expect(member != nullptr && !finding(program, *member),
             "a consuming member that moves its task out is accepted");
    }
    auto *main = entry(program);
    expect(main != nullptr && !finding(program, *main),
           "consuming calls end the caller's receiver obligations");
  }
  for (const std::size_t fields : {1u, 2u}) {
    // Turn the member's move out of `this.work` into a copy: the receiver
    // still owns the task where the member returns.
    lang::MirProgram program = frontend.mir;
    auto *member = consumingMember(program, fields);
    bool forged = false;
    if (member != nullptr)
      for (auto &block : member->body.blocks)
        for (auto &instruction : block.instructions)
          for (auto &operand : instruction.operands)
            if (const auto *place = member->body.findPlace(operand.place);
                operand.kind == lang::MirOperandKind::Move &&
                place != nullptr &&
                place->root == lang::MirPlaceRootKind::This &&
                place->projections.size() == 1) {
              operand.kind = lang::MirOperandKind::Copy;
              forged = true;
            }
    expect(forged, "the consuming member moves its task field");
    if (!forged)
      continue;
    const auto found = finding(program, *member);
    expect(found.has_value() && found->taskReceiverClass.has_value(),
           "the task audit finds the receiver still owning its task");
    expect(!lang::verifyMirProgram(program).valid(),
           "MIR rejects a consuming member that returns owning a task");
  }
  for (const std::size_t fields : {1u, 2u}) {
    // Make the caller's call read-only: the receiver it moved is destroyed
    // when the call ends (a transferred receiver for Job, the caller's
    // aliased temporary for Labeled, whose field has active cleanup).
    lang::MirProgram program = frontend.mir;
    auto *member = consumingMember(program, fields);
    auto *main = entry(program);
    bool forged = false;
    if (member != nullptr && main != nullptr) {
      member->receiverMutability = lang::ReceiverMutability::ReadOnly;
      for (auto &block : main->body.blocks)
        for (auto &instruction : block.instructions)
          if (instruction.kind == lang::MirInstructionKind::Call &&
              instruction.functionTarget == member->id) {
            instruction.callableInvocation =
                lang::CallableInvocationCapability::Read;
            forged = true;
          }
    }
    expect(forged, "the entry calls the consuming member");
    if (forged)
      expect(finding(program, *main).has_value(),
             "the task audit finds the destroyed moved receiver");
  }
}

} // namespace
} // namespace async_consuming_receiver

GTI_UNIT_TEST(async_consuming_receiver_tasks) {
  async_consuming_receiver::consumingReceivers();
  return async_consuming_receiver::failures == 0 ? 0 : 1;
}

// Async slice 3f: a task keeps its reference arguments themselves, so a
// reference to a borrow carrier lends the carrier's own storage at the
// reference's access, beside the carrier's external referent it relays at
// the call's access. The program verifier reconstructs both.
namespace async_carrier_references {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view source = R"(
import std.async;
struct Buffer {
  mut int32_t size;
};
class Peek {
public:
  Buffer& buffer;
  Peek(Buffer& buffer) : buffer(buffer) {}
};
async int32_t look(Peek& peek) { return peek.buffer.size; }
async int32_t held() {
  Buffer buffer{.size = 1};
  Peek peek = Peek(buffer);
  return await look(peek);
}
int main() { return 0; }
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-carrier-references/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

// The call of `look`: its task loan relays the buffer and holds the `Peek`
// shell as one shared additional dependency.
struct Shell {
  lang::MirLoan *loan = nullptr;
  lang::MirLoanDependency *shell = nullptr;
};

Shell findShell(lang::MirProgram &program) {
  for (auto &function : lang::MirProgramTestAccess::functions(program)) {
    if (!function.body.async)
      continue;
    for (auto &block : function.body.blocks)
      for (auto &instruction : block.instructions) {
        if (instruction.kind != lang::MirInstructionKind::Call ||
            !instruction.loan)
          continue;
        for (auto &loan : function.body.loans) {
          if (loan.id != *instruction.loan ||
              loan.kind != lang::MirLoanKind::Stored)
            continue;
          for (auto &dependency : loan.additionalDependencies) {
            const auto *place = function.body.findPlace(dependency.source);
            if (place != nullptr &&
                place->root == lang::MirPlaceRootKind::Binding &&
                place->projections.empty() &&
                place->type.kind == lang::SemanticType::Class &&
                dependency.source != loan.source)
              return {&loan, &dependency};
          }
        }
      }
  }
  return {};
}

void carrierShells() {
  const lang::FrontendResult frontend = analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(),
         "the carrier-reference fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified carrier-reference program verifies");
  {
    lang::MirProgram program = frontend.mir;
    const auto found = findShell(program);
    expect(found.shell != nullptr &&
               found.shell->access == lang::AccessMode::ReadOnly &&
               found.loan->access == lang::AccessMode::ReadOnly,
           "the task holds the carrier shell and its referent shared");
  }
  const auto forged = [&](const char *message, auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    const auto found = findShell(program);
    expect(found.shell != nullptr, message);
    if (found.shell == nullptr)
      return;
    mutate(found);
    // Only the identical code shows that some of these are harmless: nothing
    // reads the record of the loan that they change.
    expect(gti_test::refusedOrWithoutEffect(frontend, program, message),
           message);
  };
  forged("MIR rejects a task loan that drops the carrier shell it references",
         [](const Shell &found) {
           const lang::MirLoanDependency dropped = *found.shell;
           std::erase(found.loan->additionalDependencies, dropped);
         });
  forged("MIR rejects a shared carrier shell held as exclusive",
         [](const Shell &found) {
           found.shell->access = lang::AccessMode::Mutable;
         });
}

} // namespace
} // namespace async_carrier_references

GTI_UNIT_TEST(async_task_carrier_references) {
  async_carrier_references::carrierShells();
  return async_carrier_references::failures == 0 ? 0 : 1;
}

// Async slice 3f: an async function returning a class while a local's
// destructor may fail keeps the result in its return slot until cleanup
// succeeds. Its ReturnResult transfer is the last instruction before the
// frame completes, and AsyncComplete stays immediately before the return.
namespace async_return_slot {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view source = R"(
import std.async;
class Tracked {
  int32_t id;
public:
  Tracked(int32_t id) : id(id) {}
  ~Tracked() { std::println(this.id); }
};
async Tracked make(int32_t id) {
  Tracked result{id};
  Tracked local{id + 100};
  await std::async::yield_now();
  return result;
}
int main() { return 0; }
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-return-slot/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

void returnSlot() {
  const lang::FrontendResult frontend = analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the return-slot fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  for (const auto level :
       {lang::OptimizationLevel::O0, lang::OptimizationLevel::O3}) {
    lang::OptimizedProgram optimized = lang::OptimizationPipeline().run(
        lang::OptimizationRequest{.hir = frontend.hir,
                                  .mir = frontend.mir,
                                  .level = level,
                                  .target = lang::TargetInfo::host(),
                                  .nativeProof = frontend.nativeRegionProof()});
    for (const auto &error : optimized.report.outputVerification.errors)
      std::cerr << "  error: " << error.message << '\n';
    expect(optimized.valid(), "the lowered return-slot frame verifies");
    if (!optimized.valid())
      continue;
    // Swap the completion ahead of the result's transfer out of its slot.
    bool swapped = false;
    for (auto &function :
         lang::MirProgramTestAccess::functions(optimized.mir)) {
      if (!function.body.asyncResume)
        continue;
      for (auto &block : function.body.blocks) {
        auto &instructions = block.instructions;
        if (block.terminator.kind != lang::MirTerminatorKind::Return ||
            instructions.size() < 2 ||
            instructions.back().kind !=
                lang::MirInstructionKind::AsyncComplete ||
            instructions[instructions.size() - 2].kind !=
                lang::MirInstructionKind::Lifecycle)
          continue;
        std::swap(instructions.back(), instructions[instructions.size() - 2]);
        swapped = true;
      }
    }
    expect(swapped, "the frame transfers its result just before completion");
    expect(!lang::verifyMirProgram(optimized.mir).valid(),
           "MIR rejects a frame completed before its result leaves the "
           "return slot");
  }
}

} // namespace
} // namespace async_return_slot

GTI_UNIT_TEST(async_return_slot_completion) {
  async_return_slot::returnSlot();
  return async_return_slot::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(async_frame_lowering) {
  const lang::FrontendResult frontend = async_frames::analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  async_frames::expect(frontend.canGenerateCode(),
                       "the async frame fixture reaches verified MIR");
  if (!frontend.canGenerateCode())
    return 1;
  async_frames::loweredAtEveryLevel(frontend);
  async_frames::forgedFrames(frontend);
  async_frames::forgedAwaitLocations(frontend);
  async_frames::forgedResidency(frontend);
  async_frames::forgedPlacement(frontend);
  async_frames::forgedReplay(frontend);
  return async_frames::failures == 0 ? 0 : 1;
}

// Async slice 3g: task groups. MIR re-checks the semantic no-borrow rule of
// an [[unborrowed(...)]] parameter from loan liveness, and the group token is
// a must-finish capability whose obligation only `async_group_release` ends.
namespace async_task_groups {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

bool names(const lang::MirVerificationResult &result,
           std::string_view expected) {
  return std::any_of(result.errors.begin(), result.errors.end(),
                     [&](const lang::MirVerificationError &error) {
                       return error.message.find(expected) != std::string::npos;
                     });
}

// `sink` receives a task that borrows `box`; `sink_free` (two parameters)
// receives one that borrows nothing. Neither declares [[unborrowed]]: the
// forgeries below add the contract to show what MIR alone accepts.
constexpr std::string_view source = R"(
import std.async;
struct Box {
  int32_t value;
};
async int32_t look(Box& box) { return box.value; }
async int32_t owned(int32_t value) { return value; }
int32_t sink(std::task<int32_t> task) { return std::async::run(std::move(task)); }
int32_t sink_free(std::task<int32_t> task, int32_t extra) {
  return std::async::run(std::move(task)) + extra;
}
async int32_t grouped() {
  mut std::async::task_group<int32_t> group{};
  std::task<int32_t> local = owned(1);
  group.spawn(std::move(local));
  group.spawn(owned(2));
  await std::move(group);
  return 0;
}
int main() {
  Box box{.value = 3};
  int32_t borrowed = sink(look(box));
  int32_t free = sink_free(owned(2), 1);
  return borrowed + free + std::async::run(grouped());
}
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-task-groups/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

// The synchronous function with `arity` parameters whose first parameter is
// a task: `sink` (1) or `sink_free` (2).
lang::MirFunctionInstance *sinkWithArity(lang::MirProgram &program,
                                         std::size_t arity) {
  std::vector<lang::SemanticType> taskTypes;
  for (const auto &instance : program.classInstances())
    if (instance.compilerCapability ==
        lang::CompilerCapabilityTypeKind::AsyncTask)
      taskTypes.push_back(instance.type);
  for (auto &function : lang::MirProgramTestAccess::functions(program))
    if (!function.body.async && !function.owner &&
        function.parameterTypes.size() == arity &&
        function.returnType == lang::SemanticType::Int32 &&
        std::find(taskTypes.begin(), taskTypes.end(),
                  function.parameterTypes.front()) != taskTypes.end())
      return &function;
  return nullptr;
}

void unborrowedRecheck() {
  const lang::FrontendResult frontend = analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the task group fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified task group program verifies");

  // The spawn instance carries its declaration's contract into MIR.
  std::size_t spawns = 0;
  for (const auto &function : frontend.mir.functionInstances())
    if (function.unborrowedParameters == std::vector<std::size_t>{0})
      ++spawns;
  expect(spawns == 1, "task_group<int32_t>::spawn keeps [[unborrowed(task)]]");

  {
    lang::MirProgram program = frontend.mir;
    auto *sink = sinkWithArity(program, 1);
    expect(sink != nullptr, "the fixture has sink");
    if (sink != nullptr) {
      sink->unborrowedParameters = {0};
      const auto result = lang::verifyMirProgram(program);
      expect(!result.valid() &&
                 names(result, "an unborrowed argument carries a loan"),
             "MIR rejects a borrowing task passed to an unborrowed parameter");
      bool found = false;
      for (const auto address : lang::enumerateMirBodyAddresses(program))
        if (const auto *body = lang::findMirBody(program, address))
          found = found || lang::firstMirBorrowedUnborrowedArgument(
                               program, *body, address)
                               .has_value();
      expect(found, "the re-check names the borrowing call");
    }
  }
  {
    lang::MirProgram program = frontend.mir;
    auto *sinkFree = sinkWithArity(program, 2);
    expect(sinkFree != nullptr, "the fixture has sink_free");
    if (sinkFree != nullptr) {
      sinkFree->unborrowedParameters = {0};
      expect(lang::verifyMirProgram(program).valid(),
             "MIR accepts a task that borrows nothing for an unborrowed "
             "parameter");
    }
  }
}

// The token's obligation ends only by moving it into async_group_release.
// A forged copy leaves the moved-from field owning a live group.
void groupTokenMustFinish() {
  const lang::FrontendResult frontend = analyze();
  if (!frontend.canGenerateCode())
    return;
  std::vector<lang::SemanticType> tokenTypes;
  for (const auto &instance : frontend.mir.classInstances())
    if (instance.compilerCapability ==
        lang::CompilerCapabilityTypeKind::AsyncTaskGroup)
      tokenTypes.push_back(instance.type);
  expect(tokenTypes.size() == 1, "the group token is one capability class");

  {
    lang::MirProgram program = frontend.mir;
    bool forged = false;
    for (const auto address : lang::enumerateMirBodyAddresses(program)) {
      auto *body = lang::findMirBody(program, address);
      if (body == nullptr)
        continue;
      // The release's operand is the value of a move out of the token's
      // place; turn that move into a copy.
      std::vector<lang::MirValueId> released;
      for (const auto &block : body->blocks)
        for (const auto &instruction : block.instructions)
          if (instruction.kind == lang::MirInstructionKind::Call &&
              instruction.intrinsic == lang::IntrinsicKind::AsyncGroupRelease)
            for (const auto &operand : instruction.operands)
              if (operand.kind == lang::MirOperandKind::Value)
                released.push_back(operand.value);
      for (const lang::MirValueId value : released)
        if (const lang::MirValue *definition = body->findValue(value))
          for (auto &block : body->blocks)
            for (auto &instruction : block.instructions)
              if (instruction.id == definition->definition &&
                  block.id == definition->definitionBlock)
                for (auto &operand : instruction.operands)
                  if (operand.kind == lang::MirOperandKind::Move) {
                    operand.kind = lang::MirOperandKind::Copy;
                    forged = true;
                  }
    }
    expect(forged, "std.async releases a group token by move");
    expect(!lang::verifyMirProgram(program).valid(),
           "MIR rejects a group token copied into its release");
    // The task audit sees why: the token's owner still holds a live group
    // where it is destroyed.
    bool live = false;
    for (const auto address : lang::enumerateMirBodyAddresses(program))
      if (const auto *body = lang::findMirBody(program, address))
        live = live ||
               lang::firstMirLiveTaskDrop(program, *body, address).has_value();
    expect(live, "the task audit finds the group token still owned");
  }
  {
    // Without the capability, the token is no longer a frame handle.
    lang::MirProgram program = frontend.mir;
    bool forged = false;
    for (auto &instance : lang::MirProgramTestAccess::classes(program))
      if (instance.compilerCapability ==
          lang::CompilerCapabilityTypeKind::AsyncTaskGroup) {
        instance.compilerCapability = lang::CompilerCapabilityTypeKind::None;
        forged = true;
      }
    expect(forged, "the fixture instantiates the group token");
    expect(
        names(lang::verifyMirProgram(program), "async frame header operation"),
        "MIR rejects group operations on a token without its capability");
  }
}

} // namespace
} // namespace async_task_groups

GTI_UNIT_TEST(async_task_groups) {
  async_task_groups::unborrowedRecheck();
  async_task_groups::groupTokenMustFinish();
  return async_task_groups::failures == 0 ? 0 : 1;
}

// Async slice 4: an async member's task holds its receiver, at the
// receiver's access, and every borrowing parameter, each at its own access;
// a static async member's contract is a free function's.
namespace async_member_loans {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

constexpr std::string_view source = R"(
import std.async;
struct Buffer {
  mut int32_t size;
};
class Counter {
  mut int32_t value = 0;
public:
  Counter() {}
  async int32_t bump(int32_t by) mut {
    this.value += by;
    return this.value;
  }
  async int32_t read() { return this.value; }
  static async int32_t twice(int32_t x) { return x * 2; }
  async int32_t fill(mut Buffer& target, Buffer& source) mut {
    target.size += source.size + this.value;
    this.value += 1;
    return target.size;
  }
  async int32_t look(int32_t bias, Buffer& source) {
    return source.size + this.value + bias;
  }
};
async int32_t caller() {
  mut Counter counter{};
  int32_t a = await counter.bump(1);
  int32_t b = await counter.read();
  return a + b + await Counter::twice(b);
}
async int32_t borrowing() {
  mut Counter counter{};
  mut Buffer target{.size = 1};
  Buffer source{.size = 2};
  int32_t a = await counter.fill(target, source);
  return a + await counter.look(3, source);
}
int main() { return 0; }
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-member-loans/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

// The async member of the fixture with `arity` parameters and the given
// receiver kind.
lang::MirFunctionInstance *member(lang::MirProgram &program, std::size_t arity,
                                  bool staticMember,
                                  lang::ReceiverMutability receiver) {
  for (auto &function : lang::MirProgramTestAccess::functions(program))
    if (function.body.async && function.owner &&
        function.staticMember == staticMember &&
        function.parameterTypes.size() == arity &&
        (staticMember || function.receiverMutability == receiver))
      return &function;
  return nullptr;
}

void receiverContracts() {
  const lang::FrontendResult frontend = analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the async member fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified async member program verifies");
  {
    lang::MirProgram program = frontend.mir;
    const auto *bump =
        member(program, 1, false, lang::ReceiverMutability::Mutable);
    const auto *read =
        member(program, 0, false, lang::ReceiverMutability::ReadOnly);
    const auto *twice =
        member(program, 1, true, lang::ReceiverMutability::ReadOnly);
    expect(bump != nullptr && bump->explicitReturnBorrowOrigin &&
               bump->returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
               bump->returnBorrowAccess == lang::AccessMode::Mutable,
           "a mutable member's task holds its receiver mutably");
    expect(read != nullptr &&
               read->returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
               read->returnBorrowAccess == lang::AccessMode::ReadOnly,
           "a read-only member's task reads its receiver");
    expect(twice != nullptr &&
               twice->returnBorrowOrigin == lang::BorrowOriginKind::Global,
           "a static member's task without borrowing parameters is static");
  }
  const auto forged = [&](const char *message, auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    mutate(program);
    // Only the identical code shows that some of these are harmless: nothing
    // reads the record of the loan that they change.
    expect(gti_test::refusedOrWithoutEffect(frontend, program, message),
           message);
  };
  forged("MIR rejects a member task that does not hold its receiver",
         [](lang::MirProgram &program) {
           if (auto *bump =
                   member(program, 1, false, lang::ReceiverMutability::Mutable))
             bump->returnBorrowOrigin = lang::BorrowOriginKind::Global;
         });
  forged("MIR rejects a mutable member task that only reads its receiver",
         [](lang::MirProgram &program) {
           if (auto *bump =
                   member(program, 1, false, lang::ReceiverMutability::Mutable))
             bump->returnBorrowAccess = lang::AccessMode::ReadOnly;
         });
  forged("MIR rejects a member task that also names a non-borrowing "
         "parameter",
         [](lang::MirProgram &program) {
           if (auto *bump =
                   member(program, 1, false, lang::ReceiverMutability::Mutable))
             bump->returnBorrowParameters = {0};
         });
  forged("MIR rejects a member task contract inferred rather than declared",
         [](lang::MirProgram &program) {
           if (auto *read = member(program, 0, false,
                                   lang::ReceiverMutability::ReadOnly))
             read->explicitReturnBorrowOrigin = false;
         });
}

// The call of `fill` in `borrowing`: its task loan holds the receiver and
// both buffers.
struct FillCall {
  lang::MirInstruction *call = nullptr;
  lang::MirLoan *loan = nullptr;
};

FillCall findFillCall(lang::MirProgram &program) {
  for (auto &function : lang::MirProgramTestAccess::functions(program)) {
    if (!function.body.async)
      continue;
    for (auto &block : function.body.blocks)
      for (auto &instruction : block.instructions) {
        if (instruction.kind != lang::MirInstructionKind::Call ||
            instruction.borrowOrigin != lang::BorrowOriginKind::Receiver ||
            instruction.borrowArguments.size() != 2 || !instruction.loan)
          continue;
        for (auto &candidate : function.body.loans)
          if (candidate.id == *instruction.loan)
            return {&instruction, &candidate};
      }
  }
  return {};
}

void receiverAndArgumentContracts() {
  const lang::FrontendResult frontend = analyze();
  if (!frontend.canGenerateCode())
    return;
  {
    lang::MirProgram program = frontend.mir;
    const auto *fill =
        member(program, 2, false, lang::ReceiverMutability::Mutable);
    const auto *look =
        member(program, 2, false, lang::ReceiverMutability::ReadOnly);
    expect(fill != nullptr &&
               fill->returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
               fill->returnBorrowAccess == lang::AccessMode::Mutable &&
               fill->returnBorrowParameters == std::vector<std::size_t>{0, 1},
           "a mutable member's task holds its receiver and both borrowing "
           "parameters");
    expect(look != nullptr &&
               look->returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
               look->returnBorrowAccess == lang::AccessMode::ReadOnly &&
               look->returnBorrowParameters == std::vector<std::size_t>{1},
           "a read-only member's task holds its receiver and only its "
           "borrowing parameter");
    const auto found = findFillCall(program);
    expect(found.loan != nullptr &&
               found.loan->access == lang::AccessMode::Mutable &&
               found.loan->additionalDependencies.size() == 2,
           "the member task call holds its receiver exclusively and each "
           "argument as a further supplier");
  }
  const auto forged = [&](const char *message, auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    mutate(program);
    // Only the identical code shows that some of these are harmless: nothing
    // reads the record of the loan that they change.
    expect(gti_test::refusedOrWithoutEffect(frontend, program, message),
           message);
  };
  forged("MIR rejects a member task that drops its receiver for its "
         "arguments",
         [](lang::MirProgram &program) {
           if (auto *fill =
                   member(program, 2, false, lang::ReceiverMutability::Mutable))
             fill->returnBorrowOrigin = lang::BorrowOriginKind::Argument;
         });
  forged("MIR rejects a member task that drops a borrowing argument",
         [](lang::MirProgram &program) {
           if (auto *fill =
                   member(program, 2, false, lang::ReceiverMutability::Mutable))
             fill->returnBorrowParameters = {0};
         });
  forged("MIR rejects a member task that drops every borrowing argument",
         [](lang::MirProgram &program) {
           if (auto *look = member(program, 2, false,
                                   lang::ReceiverMutability::ReadOnly))
             look->returnBorrowParameters.clear();
         });
  forged("MIR rejects a member task that names a non-borrowing argument",
         [](lang::MirProgram &program) {
           if (auto *look = member(program, 2, false,
                                   lang::ReceiverMutability::ReadOnly))
             look->returnBorrowParameters = {0, 1};
         });
  forged("MIR rejects a mutable member task with borrowing arguments that "
         "only reads its receiver",
         [](lang::MirProgram &program) {
           if (auto *fill =
                   member(program, 2, false, lang::ReceiverMutability::Mutable))
             fill->returnBorrowAccess = lang::AccessMode::ReadOnly;
         });
  forged("MIR rejects a member task call loan that drops an argument",
         [](lang::MirProgram &program) {
           const auto found = findFillCall(program);
           if (found.loan != nullptr)
             found.loan->additionalDependencies.pop_back();
         });
  forged("MIR rejects a member task call loan that weakens a mutable "
         "argument",
         [](lang::MirProgram &program) {
           const auto found = findFillCall(program);
           if (found.loan != nullptr)
             for (auto &dependency : found.loan->additionalDependencies)
               dependency.access = lang::AccessMode::ReadOnly;
         });
  forged("MIR rejects a member task call loan that drops its receiver",
         [](lang::MirProgram &program) {
           const auto found = findFillCall(program);
           if (found.loan == nullptr ||
               found.loan->additionalDependencies.empty())
             return;
           const auto next = found.loan->additionalDependencies.front();
           found.loan->additionalDependencies.erase(
               found.loan->additionalDependencies.begin());
           found.loan->source = next.source;
           found.loan->parent = next.parent;
           found.loan->designatedFields = next.designatedFields;
         });
}

} // namespace
} // namespace async_member_loans

GTI_UNIT_TEST(async_member_task_loans) {
  async_member_loans::receiverContracts();
  async_member_loans::receiverAndArgumentContracts();
  return async_member_loans::failures == 0 ? 0 : 1;
}

// A synchronous function's task contract names the inputs its body ties the
// task to; MIR checks the returned task's loans against it.
namespace task_relay_loans {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

// One relay per arity, which is how the forgeries find them.
constexpr std::string_view source = R"(
import std.async;
async int32_t done(int32_t n) { return n; }
async int32_t look(int32_t& n) {
  await std::async::yield_now();
  return n;
}
async int32_t grow(int32_t& by, mut int32_t& n) {
  await std::async::yield_now();
  n += by;
  return n;
}
class Counter {
  mut int32_t value = 1;
public:
  Counter() = default;
  std::task<int32_t> start(int32_t a, int32_t b, int32_t c, int32_t d,
                           int32_t e) {
    return done(this.value + a + b + c + d + e);
  }
  std::task<int32_t> read(int32_t a, int32_t b, int32_t c, int32_t d,
                          int32_t e, int32_t f) {
    return look(this.value);
  }
};
std::task<int32_t> second(int32_t& a, int32_t& b, int32_t c, int32_t d,
                          int32_t e, int32_t f, int32_t g) {
  return look(b);
}
std::task<int32_t> both(int32_t& a, mut int32_t& b, int32_t c, int32_t d,
                        int32_t e, int32_t f, int32_t g, int32_t h) {
  return grow(a, b);
}
async int32_t caller() {
  mut Counter counter{};
  mut int32_t n = 1;
  int32_t m = 2;
  auto started = counter.start(1, 2, 3, 4, 5);
  auto reading = counter.read(1, 2, 3, 4, 5, 6);
  int32_t first = await started + await reading;
  auto looking = second(n, m, 3, 4, 5, 6, 7);
  int32_t next = await looking;
  auto growing = both(m, n, 3, 4, 5, 6, 7, 8);
  return first + next + await growing;
}
int main() { return 0; }
)";

lang::MirFunctionInstance *relay(lang::MirProgram &program, std::size_t arity) {
  for (auto &candidate : lang::MirProgramTestAccess::functions(program))
    if (candidate.explicitReturnBorrowOrigin &&
        candidate.returnType.kind == lang::SemanticType::Class &&
        candidate.parameterTypes.size() == arity)
      return &candidate;
  return nullptr;
}

void contracts() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  const lang::FrontendResult frontend = lang::Frontend().analyze(
      "/tmp/gti-task-relay-loans/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the task relay fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified task relay program verifies");
  {
    lang::MirProgram program = frontend.mir;
    const auto *start = relay(program, 5);
    const auto *read = relay(program, 6);
    const auto *second = relay(program, 7);
    const auto *both = relay(program, 8);
    expect(start != nullptr &&
               start->returnBorrowOrigin == lang::BorrowOriginKind::Global,
           "a task given only copies borrows no input");
    expect(read != nullptr &&
               read->returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
               read->returnBorrowAccess == lang::AccessMode::ReadOnly,
           "a task of the object's field reads the object");
    expect(second != nullptr &&
               second->returnBorrowOrigin == lang::BorrowOriginKind::Argument &&
               second->returnBorrowParameter == 1 &&
               second->returnBorrowParameters.empty(),
           "a task borrows only the parameter its body ties it to");
    expect(both != nullptr && both->returnBorrowParameters.size() == 2 &&
               both->returnBorrowAccess == lang::AccessMode::Mutable,
           "a task borrows each parameter its body ties it to");
  }
  const auto forged = [&](const char *message, std::size_t arity,
                          auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    auto *found = relay(program, arity);
    expect(found != nullptr, "the fixture has what the forgery changes");
    if (found == nullptr)
      return;
    mutate(*found);
    // Only the identical code shows that some of these are harmless: nothing
    // reads the record of the loan that they change.
    expect(gti_test::refusedOrWithoutEffect(frontend, program, message),
           message);
  };
  forged("MIR rejects a relayed task that does not hold its object", 6,
         [](auto &found) {
           found.returnBorrowOrigin = lang::BorrowOriginKind::Global;
         });
  forged("MIR rejects a relayed task at another receiver access", 6,
         [](auto &found) {
           found.returnBorrowAccess = lang::AccessMode::Mutable;
         });
  forged("MIR rejects a relayed task that does not hold its parameter", 7,
         [](auto &found) {
           found.returnBorrowOrigin = lang::BorrowOriginKind::Global;
           found.returnBorrowParameter = 0;
         });
  forged("MIR rejects a relayed task tied to another parameter", 7,
         [](auto &found) { found.returnBorrowParameter = 0; });
  forged("MIR rejects a relayed task tied to a parameter that lends nothing", 7,
         [](auto &found) { found.returnBorrowParameter = 2; });
  forged("MIR rejects a relayed task tied to a missing parameter", 7,
         [](auto &found) { found.returnBorrowParameter = 70; });
  forged("MIR rejects a relayed task that drops a parameter", 8,
         [](auto &found) {
           found.returnBorrowParameters.clear();
           found.returnBorrowParameter = 1;
         });
  forged("MIR rejects a relayed task that only reads what it writes", 8,
         [](auto &found) {
           found.returnBorrowAccess = lang::AccessMode::ReadOnly;
         });
  forged("MIR rejects a free function whose task holds a receiver", 8,
         [](auto &found) {
           found.returnBorrowOrigin = lang::BorrowOriginKind::Receiver;
           found.returnBorrowParameter = 0;
         });
  // The call of a relay makes the task's loan. Without it, a program in which
  // anything names that loan is refused.
  for (const std::size_t arity :
       {std::size_t{6}, std::size_t{7}, std::size_t{8}}) {
    lang::MirProgram program = frontend.mir;
    const auto *callee = relay(program, arity);
    lang::MirInstruction *call = nullptr;
    lang::MirBody *caller = nullptr;
    if (callee != nullptr)
      for (auto &function : lang::MirProgramTestAccess::functions(program))
        for (auto &block : function.body.blocks)
          for (auto &instruction : block.instructions)
            if (instruction.kind == lang::MirInstructionKind::Call &&
                instruction.functionTarget == callee->id && instruction.loan) {
              call = &instruction;
              caller = &function.body;
            }
    expect(call != nullptr, "a relay's call publishes a task loan");
    if (call == nullptr)
      continue;
    expect(gti_test::unmadeTaskLoanIsSafe(program, *caller, *call),
           "MIR rejects a relay's call without the loan that others name");
  }
}

// A virtual member's task holds its object and every borrowing parameter,
// since the override is not known; so does a call operator's.
constexpr std::string_view dispatchedSource = R"(
import std.async;
async int32_t look(int32_t& n) {
  await std::async::yield_now();
  return n;
}
async int32_t join(std::task<int32_t> task) { return await task; }
interface Step {
  std::task<int32_t> run(int32_t& a, int32_t b, int32_t c);
};
class Look : public Step {
public:
  Look() = default;
  std::task<int32_t> run(int32_t& a, int32_t b, int32_t c) override {
    return look(a);
  }
};
class Index {
  int32_t value = 1;
public:
  Index() = default;
  std::task<int32_t> operator()(int32_t a, int32_t b, int32_t c, int32_t d) {
    return look(this.value);
  }
};
async int32_t caller(Step& step) {
  int32_t n = 1;
  auto task = step.run(n, 2, 3);
  return await task;
}
async int32_t called() {
  Index index{};
  return await join(index(1, 2, 3, 4));
}
async int main() {
  Look look{};
  return await caller(look) + await called();
}
)";

void dispatched() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  const lang::FrontendResult frontend = lang::Frontend().analyze(
      "/tmp/gti-dispatched-task-loans/main.gti", std::string(dispatchedSource),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the dispatched task fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified dispatched task program verifies");
  // The interface's member and its override have three parameters; the call
  // operator has four.
  const auto members = [](lang::MirProgram &program, std::size_t arity) {
    std::vector<lang::MirFunctionInstance *> found;
    for (auto &candidate : lang::MirProgramTestAccess::functions(program))
      if (candidate.owner && candidate.parameterTypes.size() == arity &&
          candidate.returnType.kind == lang::SemanticType::Class &&
          candidate.explicitReturnBorrowOrigin)
        found.push_back(&candidate);
    return found;
  };
  {
    lang::MirProgram program = frontend.mir;
    const auto run = members(program, 3);
    expect(run.size() == 2, "both dispatched members have a task contract");
    for (const auto *member : run)
      expect(member->returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
                 member->returnBorrowParameters == std::vector<std::size_t>{0},
             "a dispatched task holds its object and borrowing parameter");
    expect(members(program, 4).size() == 1,
           "the call operator has a task contract");
  }
  const auto forged = [&](const char *message, std::size_t arity,
                          bool overrides, bool roots, auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    bool changed = false;
    for (auto *member : members(program, arity))
      if (member->overrideMethod ? overrides : roots) {
        mutate(*member);
        changed = true;
      }
    expect(changed, "the fixture has what the forgery changes");
    // Only the identical code shows that some of these are harmless: nothing
    // reads the record of the loan that they change.
    expect(gti_test::refusedOrWithoutEffect(frontend, program, message),
           message);
  };
  const auto dropParameter = [](auto &member) {
    member.returnBorrowParameters.clear();
  };
  const auto dropAll = [](auto &member) {
    member.returnBorrowParameters.clear();
    member.returnBorrowOrigin = lang::BorrowOriginKind::Global;
  };
  forged("MIR rejects an override whose task drops a parameter", 3, true, false,
         dropParameter);
  forged("MIR rejects a virtual member whose task drops a parameter", 3, false,
         true, dropParameter);
  forged("MIR rejects an override hierarchy whose task drops a parameter", 3,
         true, true, dropParameter);
  forged("MIR rejects an override hierarchy whose task holds nothing", 3, true,
         true, dropAll);
  forged("MIR rejects an override whose task holds its object exclusively", 3,
         true, false, [](auto &member) {
           member.returnBorrowAccess = lang::AccessMode::Mutable;
         });
  forged("MIR rejects a call operator whose task holds nothing", 4, false, true,
         dropAll);
  forged("MIR rejects a call operator whose task writes its object", 4, false,
         true, [](auto &member) {
           member.returnBorrowAccess = lang::AccessMode::Mutable;
         });
  // Only a call that keeps its callable supplies a task to another call.
  {
    lang::MirProgram program = frontend.mir;
    const auto callees = members(program, 4);
    lang::MirInstruction *call = nullptr;
    if (!callees.empty())
      for (auto &function : lang::MirProgramTestAccess::functions(program))
        for (auto &block : function.body.blocks)
          for (auto &instruction : block.instructions)
            if (instruction.functionTarget == callees.front()->id)
              call = &instruction;
    expect(call != nullptr && call->callableInvocation ==
                                  lang::CallableInvocationCapability::Read,
           "the call operator's call reads its object");
    if (call != nullptr) {
      call->callableInvocation = lang::CallableInvocationCapability::Once;
      expect(gti_test::refusedOrWithoutEffect(frontend, program, "call"),
             "MIR rejects a consuming call that supplies a kept task");
    }
  }
}

// A by-value text parameter's text is the caller's, so a relayed task may hold
// it. A task that only reads an object which a call returned for writing holds
// that object for reading.
constexpr std::string_view textSource = R"(
import std.async;
async int32_t length(std::string_view text) {
  await std::async::yield_now();
  return int32_t(text.size());
}
std::task<int32_t> given(std::string_view a, std::string_view b, int32_t c) {
  return length(a);
}
class Counter {
  int32_t value = 1;
public:
  Counter() = default;
  async int32_t add(int32_t& n) {
    await std::async::yield_now();
    return this.value + n;
  }
};
class Slot {
  mut Counter counter{};
public:
  Slot() = default;
  mut Counter& at() mut { return this.counter; }
};
async int32_t caller(std::string_view text) {
  mut Slot slot{};
  int32_t n = 1;
  auto measured = given(text, text, 3);
  int32_t first = await measured;
  auto adding = slot.at().add(n);
  return first + await adding;
}
int main() { return 0; }
)";

void text() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  const lang::FrontendResult frontend = lang::Frontend().analyze(
      "/tmp/gti-text-task-loans/main.gti", std::string(textSource),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the text task fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified text task program verifies");
  const auto forged = [&](const char *message, auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    expect(mutate(program), "the fixture has what the forgery changes");
    // Only the identical code shows that some of these are harmless: nothing
    // reads the record of the loan that they change.
    expect(gti_test::refusedOrWithoutEffect(frontend, program, message),
           message);
  };
  // The loan of the one call in `given`, which takes `a`.
  const auto given = [](lang::MirProgram &program, bool second) {
    auto *found = relay(program, 3);
    if (found == nullptr)
      return false;
    lang::MirPlaceId other = 0;
    for (const auto &place : found->body.places)
      if (place.root == lang::MirPlaceRootKind::Binding &&
          place.projections.empty() &&
          place.binding == found->parameterBindings[second ? 1 : 2])
        other = place.id;
    bool changed = false;
    for (auto &loan : found->body.loans)
      if (!loan.entry && loan.producedBy != 0 && other != 0) {
        loan.source = other;
        changed = true;
      }
    return changed;
  };
  forged("MIR rejects a relayed task that does not hold its text",
         [](auto &program) {
           auto *found = relay(program, 3);
           if (found == nullptr)
             return false;
           found->returnBorrowOrigin = lang::BorrowOriginKind::Global;
           return true;
         });
  forged("MIR rejects a relayed task tied to another text", [](auto &program) {
    auto *found = relay(program, 3);
    if (found == nullptr)
      return false;
    found->returnBorrowParameter = 1;
    return true;
  });
  forged("MIR rejects a relayed task whose loan names another text",
         [&](auto &program) { return given(program, true); });
  forged("MIR rejects a relayed task whose loan names a copy",
         [&](auto &program) { return given(program, false); });
  // The task's loan of the counter is a child of the reference `at` returned.
  const auto adding = [](lang::MirProgram &program) {
    lang::MirLoan *found = nullptr;
    for (auto &function : lang::MirProgramTestAccess::functions(program))
      for (auto &loan : function.body.loans)
        if (loan.kind == lang::MirLoanKind::Stored && loan.parent != 0 &&
            !loan.additionalDependencies.empty())
          found = &loan;
    return found;
  };
  forged("MIR rejects a task that does not keep the reference it came through",
         [&](auto &program) {
           auto *loan = adding(program);
           if (loan == nullptr)
             return false;
           loan->parent = 0;
           return true;
         });
  forged("MIR rejects a task of a returned reference that drops its argument",
         [&](auto &program) {
           auto *loan = adding(program);
           if (loan == nullptr)
             return false;
           loan->additionalDependencies.clear();
           return true;
         });
}

} // namespace
} // namespace task_relay_loans

GTI_UNIT_TEST(task_relay_loans) {
  task_relay_loans::contracts();
  return task_relay_loans::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(task_relay_dispatched_loans) {
  task_relay_loans::dispatched();
  return task_relay_loans::failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(task_relay_text_loans) {
  task_relay_loans::text();
  return task_relay_loans::failures == 0 ? 0 : 1;
}

// Async slice 6c: an async lambda's task holds its closure, at the access the
// body needs, and every borrowing parameter, as an async member's does.
namespace async_lambda_loans {
namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

// One lambda per arity, which is how the forgeries find them: a read-only one,
// a mutating one, and one that borrows and is given a reference.
constexpr std::string_view source = R"(
import std.async;
struct Buffer {
  mut int32_t size;
};
async int32_t read(int32_t n) {
  auto f = async [n]() -> int32_t {
    await std::async::yield_now();
    return n;
  };
  auto pending = f();
  return await pending;
}
async int32_t count() {
  mut int32_t total = 0;
  mut auto f = async [mut &total](int32_t by) -> int32_t {
    await std::async::yield_now();
    total += by;
    return total;
  };
  auto pending = f(2);
  return await pending;
}
async int32_t view(Buffer held, Buffer given) {
  auto f = async [&held](Buffer& other, int32_t bias) -> int32_t {
    await std::async::yield_now();
    return held.size + other.size + bias;
  };
  auto pending = f(given, 1);
  return await pending;
}
int main() { return 0; }
)";

lang::FrontendResult analyze() {
  const std::filesystem::path standardLibrary = std::filesystem::path(__FILE__)
                                                    .parent_path()
                                                    .parent_path()
                                                    .parent_path() /
                                                "stdlib";
  return lang::Frontend().analyze(
      "/tmp/gti-async-lambda-loans/main.gti", std::string(source),
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
}

lang::MirLambdaInstance *lambda(lang::MirProgram &program, std::size_t arity) {
  for (auto &candidate : lang::MirProgramTestAccess::lambdas(program))
    if (candidate.body.async && candidate.parameterTypes.size() == arity)
      return &candidate;
  return nullptr;
}

struct TaskCall {
  lang::MirInstruction *call = nullptr;
  lang::MirLoan *loan = nullptr;
};

// The call of the fixture's lambda with `arity` parameters.
TaskCall taskCall(lang::MirProgram &program, std::size_t arity) {
  const auto *callee = lambda(program, arity);
  for (auto &function : lang::MirProgramTestAccess::functions(program))
    for (auto &block : function.body.blocks)
      for (auto &instruction : block.instructions) {
        if (callee == nullptr ||
            instruction.kind != lang::MirInstructionKind::Call ||
            instruction.lambdaTarget != callee->id || !instruction.loan)
          continue;
        for (auto &candidate : function.body.loans)
          if (candidate.id == *instruction.loan)
            return {&instruction, &candidate};
      }
  return {};
}

void contracts() {
  const lang::FrontendResult frontend = analyze();
  for (const auto &diagnostic : frontend.diagnostics)
    std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(), "the async lambda fixture reaches MIR");
  if (!frontend.canGenerateCode())
    return;
  expect(lang::verifyMirProgram(frontend.mir).valid(),
         "the unmodified async lambda program verifies");
  {
    lang::MirProgram program = frontend.mir;
    const auto *read = lambda(program, 0);
    const auto *count = lambda(program, 1);
    const auto *view = lambda(program, 2);
    expect(read != nullptr &&
               read->returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
               read->returnBorrowAccess == lang::AccessMode::ReadOnly &&
               read->returnBorrowParameters.empty(),
           "a read-only lambda's task reads its closure");
    expect(count != nullptr &&
               count->returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
               count->returnBorrowAccess == lang::AccessMode::Mutable,
           "a mutating lambda's task holds its closure exclusively");
    expect(view != nullptr &&
               view->returnBorrowParameters == std::vector<std::size_t>{0},
           "a lambda's task holds its borrowing parameter");
    expect(taskCall(program, 0).loan != nullptr &&
               taskCall(program, 1).loan != nullptr &&
               taskCall(program, 2).loan != nullptr,
           "each lambda call publishes a task loan");
  }
  const auto forged = [&](const char *message, auto &&mutate) {
    lang::MirProgram program = frontend.mir;
    expect(mutate(program), "the fixture has what the forgery changes");
    // Only the identical code shows that some of these are harmless: nothing
    // reads the record of the loan that they change.
    expect(gti_test::refusedOrWithoutEffect(frontend, program, message),
           message);
  };
  const auto contract = [&](const char *message, std::size_t arity,
                            auto &&mutate) {
    forged(message, [&](lang::MirProgram &program) {
      auto *found = lambda(program, arity);
      if (found != nullptr)
        mutate(*found);
      return found != nullptr;
    });
  };
  const auto call = [&](const char *message, std::size_t arity, auto &&mutate) {
    forged(message, [&](lang::MirProgram &program) {
      const auto found = taskCall(program, arity);
      if (found.loan != nullptr)
        mutate(found);
      return found.loan != nullptr;
    });
  };
  contract("MIR rejects a lambda task that does not hold its closure", 0,
           [](auto &found) {
             found.returnBorrowOrigin = lang::BorrowOriginKind::Global;
           });
  contract("MIR rejects a mutating lambda task that only reads its closure", 1,
           [](auto &found) {
             found.returnBorrowAccess = lang::AccessMode::ReadOnly;
           });
  contract("MIR rejects a lambda task that drops a borrowing parameter", 2,
           [](auto &found) { found.returnBorrowParameters.clear(); });
  contract("MIR rejects a lambda task that names a non-borrowing parameter", 2,
           [](auto &found) { found.returnBorrowParameters = {0, 1}; });
  contract("MIR rejects an async lambda with another completion hook", 0,
           [](auto &found) { found.asyncCompletionTarget = 1; });
  contract("MIR rejects an async lambda whose body is not async", 0,
           [](auto &found) { found.body.async = false; });
  contract("MIR rejects an async lambda whose call does not return a task", 0,
           [](auto &found) { found.returnType = found.body.returnType; });
  for (const std::size_t arity :
       {std::size_t{0}, std::size_t{1}, std::size_t{2}}) {
    lang::MirProgram program = frontend.mir;
    const auto found = taskCall(program, arity);
    lang::MirBody *caller = nullptr;
    for (auto &function : lang::MirProgramTestAccess::functions(program))
      for (auto &block : function.body.blocks)
        for (const auto &instruction : block.instructions)
          if (&instruction == found.call)
            caller = &function.body;
    expect(caller != nullptr, "a function calls the lambda");
    if (caller == nullptr)
      continue;
    expect(gti_test::unmadeTaskLoanIsSafe(program, *caller, *found.call),
           "MIR rejects a lambda task call without the loan that others name");
  }
  call("MIR rejects a lambda task call that names no origin", 0,
       [](const TaskCall &found) {
         found.call->borrowOrigin = lang::BorrowOriginKind::None;
       });
  call("MIR rejects a mutating lambda task loan that only reads", 1,
       [](const TaskCall &found) {
         found.loan->access = lang::AccessMode::ReadOnly;
         for (auto &dependency : found.loan->additionalDependencies)
           dependency.access = lang::AccessMode::ReadOnly;
       });
  call("MIR rejects a lambda task loan that drops its other inputs", 2,
       [](const TaskCall &found) {
         found.loan->additionalDependencies.clear();
       });
  // Each input of the borrowing lambda's task in turn: the closure itself and
  // the reference argument.
  lang::MirProgram counted = frontend.mir;
  const auto counts = taskCall(counted, 2);
  const std::size_t inputs =
      counts.loan == nullptr ? 0 : counts.loan->additionalDependencies.size();
  expect(inputs >= 2, "the borrowing lambda's task has further inputs");
  for (std::size_t index = 0; index < inputs; ++index)
    call("MIR rejects a lambda task loan that drops one input", 2,
         [&](const TaskCall &found) {
           auto &dependencies = found.loan->additionalDependencies;
           dependencies.erase(dependencies.begin() +
                              static_cast<std::ptrdiff_t>(index));
         });
}

// The optimizer lowers async lambdas into frames as it does functions; the
// verifier checks their frame records too.
void frames() {
  const lang::FrontendResult frontend = analyze();
  if (!frontend.canGenerateCode())
    return;
  const auto forged = [&](const char *message, auto &&mutate) {
    auto optimized = lang::OptimizationPipeline().run(
        lang::OptimizationRequest{.hir = frontend.hir,
                                  .mir = frontend.mir,
                                  .level = lang::OptimizationLevel::O0,
                                  .target = lang::TargetInfo::host(),
                                  .nativeProof = frontend.nativeRegionProof()});
    expect(optimized.valid() && lang::verifyMirProgram(optimized.mir).valid(),
           "async lambdas lower to verified frames");
    auto *found = lambda(optimized.mir, 0);
    if (found == nullptr)
      for (auto &candidate : lang::MirProgramTestAccess::lambdas(optimized.mir))
        if (candidate.async && candidate.parameterTypes.empty())
          found = &candidate;
    expect(found != nullptr && found->async, "an async lambda has a frame");
    if (found == nullptr || !found->async)
      return;
    mutate(*found);
    expect(!lang::verifyMirProgram(optimized.mir).valid(), message);
  };
  forged("MIR rejects an async lambda that lost its frame",
         [](auto &found) { found.async.reset(); });
  forged("MIR rejects an async lambda's frame without its slots",
         [](auto &found) { found.async->frame.slots.clear(); });
  forged("MIR rejects an async lambda's frame without its states",
         [](auto &found) { found.async->frame.states.clear(); });
}

} // namespace
} // namespace async_lambda_loans

GTI_UNIT_TEST(async_lambda_task_loans) {
  async_lambda_loans::contracts();
  async_lambda_loans::frames();
  return async_lambda_loans::failures == 0 ? 0 : 1;
}
