#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "gti/native_header.h"
#include "gti/optimizer.h"
#include "native_check_test_support.h"

#include "llvm_backend_test_support.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

int failures = 0;

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}

// The shipped native backend lowers and compiles the verified program.
bool emitsNatively(const lang::FrontendResult &frontend) {
  std::string error;
  const bool emitted = gti_test::llvmEmits(
      frontend, lang::OptimizationLevel::O0, lang::TargetInfo::host(), &error);
  if (!emitted)
    std::cerr << "LLVM emission: " << error << '\n';
  return emitted;
}

const lang::MirInstruction *definition(const lang::MirBody &body,
                                       const lang::MirOperand &operand) {
  const auto *value = operand.kind == lang::MirOperandKind::Value
                          ? body.findValue(operand.value)
                          : nullptr;
  for (const auto &block : body.blocks)
    for (const auto &instruction : block.instructions)
      if (value != nullptr && instruction.id == value->definition)
        return &instruction;
  return nullptr;
}

bool hasCode(const lang::FrontendResult &result, std::string_view code) {
  return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                     [&](const lang::Diagnostic &diagnostic) {
                       return diagnostic.code == code;
                     });
}

void testCAndCppHeaderSurface() {
  const lang::FrontendResult frontend =
      lang::Frontend().analyze("native-header.gti", R"(
using NativeInt = int32_t;

[[c_opaque]] struct RootHandle;
[[c_abi]] union RootPayload { mut uint64_t number; mut double real; };

[[c_abi]]
struct RootRecord {
  mut NativeInt value;
  mut uint8_t bytes[4];
};

namespace graphics {
[[c_opaque]] struct Context;

[[c_abi]]
struct Pair {
  mut RootRecord root;
  mut const uint8_t* bytes;
  mut Context* context;
};

extern "C" {
  [[link_name("cpp_context_create")]] Context* context_create();
  void cpp_context_destroy(Context* context);
  Pair cpp_pair_scale(Pair value, float scale);
}

}

extern "C" {
  RootHandle* c_root_open(int32_t initial);
  void c_root_close(RootHandle* handle);
  RootRecord c_root_roundtrip(RootRecord value);
  int32_t c_no_arguments();
}

int main() { return 0; }
)");
  expect(frontend.canGenerateCode() && frontend.diagnostics.empty(),
         "the native-header fixture should complete frontend analysis");
  if (!frontend.canGenerateCode()) {
    return;
  }

  const lang::LoweredProgram lowered = gti_test::lowerProgram(
      frontend, frontend.mir, frontend.mir, lang::TargetInfo::host());
  lang::NativeHeaderBackend headerBackend;
  const lang::BackendArtifact first = headerBackend.generate(lowered);
  const lang::BackendArtifact second = headerBackend.generate(lowered);
  const std::string &header = first.contents;

  expect(first.extension == ".h" &&
             first.kind == lang::BackendArtifactKind::Source &&
             first.contents == second.contents,
         "native-header generation should be a deterministic source artifact");
  expect(
      header.find("#ifdef __cplusplus") != std::string::npos &&
          header.find("namespace graphics {") != std::string::npos &&
          header.find("struct RootHandle;") != std::string::npos &&
          header.find("struct Context;") != std::string::npos &&
          header.find("struct Pair {") != std::string::npos &&
          header.find("std::uint8_t bytes[4];") != std::string::npos &&
          header.find("uint8_t bytes[4];") != std::string::npos &&
          header.find("::graphics::Context* cpp_context_create(") !=
              std::string::npos &&
          header.find("::graphics::Context* context_create(") ==
              std::string::npos &&
          header.find("::graphics::Pair cpp_pair_scale(") !=
              std::string::npos &&
          header.find("extern \"C\"") != std::string::npos &&
          header.find("using ::__gti_program::graphics::cpp_context_create") ==
              std::string::npos,
      "the C++ branch should preserve source namespaces, exact record "
      "identity, selected C link names, directly declared public C linkage, "
      "and portable definition lookup");
  expect(header.find("typedef union RootPayload RootPayload;") !=
                 std::string::npos &&
             header.find("union RootPayload {") != std::string::npos &&
             header.find("typedef struct RootRecord RootRecord;") !=
                 std::string::npos &&
             header.find("typedef struct RootHandle RootHandle;") !=
                 std::string::npos &&
             header.find("graphics::Context (opaque handle)") !=
                 std::string::npos &&
             header.find("/* graphics::Pair */") != std::string::npos &&
             header.find("c_root_roundtrip(RootRecord value)") !=
                 std::string::npos &&
             header.find("c_no_arguments(void)") != std::string::npos &&
             header.find("_Static_assert(offsetof(") != std::string::npos,
         "the C branch should expose readable root records, deterministic "
         "namespaced records, strict empty parameter lists, and layout "
         "assertions");

  expect(emitsNatively(frontend),
         "the native backend compiles the exported C surface");
}

void testCStringBoundarySurface() {
  const std::filesystem::path standardLibrary =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  const lang::FrontendResult frontend = lang::Frontend().analyze(
      "native-c-string.gti", R"(
extern "C" {
  c_string native_name();
  int32_t native_name_length(c_string value);
  void native_replace_name(c_string* value);
}

int main() {
  mut c_string value = nullptr;
  value = native_name();
  if (value == nullptr || native_name_length("gti") != 3) {
    return 1;
  }
  unsafe { native_replace_name(&value); }
  return value == nullptr ? 2 : 0;
}
)",
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
  expect(frontend.canGenerateCode() && frontend.diagnostics.empty(),
         "c_string should cross extern C by value and through one mutable "
         "out-pointer");
  if (!frontend.canGenerateCode()) {
    for (const lang::Diagnostic &diagnostic : frontend.diagnostics) {
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    }
    return;
  }

  const lang::LoweredProgram lowered = gti_test::lowerProgram(
      frontend, frontend.mir, frontend.mir, lang::TargetInfo::host());
  const std::string header =
      lang::NativeHeaderBackend().generate(lowered).contents;
  expect(header.find("const char* native_name(void)") != std::string::npos &&
             header.find("native_name_length(const char* value)") !=
                 std::string::npos &&
             header.find("native_replace_name(const char** value)") !=
                 std::string::npos,
         "native headers should spell c_string as const char* in both value "
         "and out-pointer positions");
  // native_name_length("gti") stages the static string-view literal as the
  // c_string call input; the literal's static storage is NUL-terminated.
  std::size_t literalInputs = 0;
  for (const auto &function : frontend.mir.functionInstances())
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != lang::MirInstructionKind::CallInput ||
            instruction.info.type != lang::SemanticType::CString ||
            instruction.operands.size() != 1 ||
            instruction.operands.front().type != lang::SemanticType::StringView)
          continue;
        const auto *source =
            definition(function.body, instruction.operands.front());
        literalInputs +=
            source != nullptr &&
                    source->kind == lang::MirInstructionKind::Compute &&
                    source->operation == lang::MirOperation::Literal
                ? 1
                : 0;
      }
  expect(gti_test::verifyMirProgram(frontend).valid() && literalInputs == 1,
         "verified MIR should materialize a string-view literal as a "
         "NUL-terminated c_string call input");
  expect(emitsNatively(frontend),
         "the native backend compiles c_string boundary calls");
}

void testCStringBoundaryRejectsUnprovedUses() {
  const std::filesystem::path standardLibrary =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  const auto analyze = [&](std::string_view name, std::string source) {
    return lang::Frontend().analyze(
        std::filesystem::path(name), std::move(source),
        {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
  };

  const lang::FrontendResult field = analyze("c-string-field.gti", R"(
[[c_abi]] struct InvalidRecord { mut c_string value; };
int main() { return 0; }
)");
  expect(!field.canGenerateCode() && hasCode(field, "GTI-S2064"),
         "c_string should remain a boundary pointer contract rather than an "
         "admitted native-record field scalar");

  const lang::FrontendResult indexed = analyze("c-string-index.gti", R"(
extern "C" { c_string native_name(); }
int main() {
  c_string value = native_name();
  return int32_t(value[0]);
}
)");
  expect(!indexed.canGenerateCode(),
         "nullable c_string values should not expose unchecked indexing");

  const lang::FrontendResult retainedLiteral =
      analyze("c-string-retained-literal.gti", R"(
int main() {
  c_string value = "not a call boundary";
  return value == nullptr ? 1 : 0;
}
)");
  expect(!retainedLiteral.canGenerateCode() &&
             hasCode(retainedLiteral, "GTI-S2003"),
         "the initial c_string slice should not generalize a contextual call "
         "conversion into unrestricted retained conversions");
}

void testOpaqueHandleOutPointerSurface() {
  const std::filesystem::path standardLibrary =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  const auto analyze = [&](std::string_view name, std::string source) {
    return lang::Frontend().analyze(
        std::filesystem::path(name), std::move(source),
        {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
  };

  const lang::FrontendResult frontend = analyze("native-handle-out.gti", R"(
[[c_opaque]] struct NativeDatabase;

extern "C" {
  int32_t database_open(c_string path, NativeDatabase** out_database);
  void database_close(NativeDatabase* database);
}

int main() {
  mut NativeDatabase* database = nullptr;
  unsafe {
    int32_t opened = database_open(":memory:", &database);
    if (opened != 0 || database == nullptr) {
      return 1;
    }
    database_close(database);
  }
  return 0;
}
)");
  expect(frontend.canGenerateCode() && frontend.diagnostics.empty(),
         "an extern C function should write one opaque handle pointer through "
         "an exact contextual out argument");
  if (frontend.canGenerateCode()) {
    const lang::LoweredProgram lowered = gti_test::lowerProgram(
        frontend, frontend.mir, frontend.mir, lang::TargetInfo::host());
    const std::string header =
        lang::NativeHeaderBackend().generate(lowered).contents;
    expect(header.find("NativeDatabase** out_database") != std::string::npos,
           "the native header should preserve the exact opaque-handle "
           "out-parameter ABI");
    // database_open(":memory:", &database) addresses the real pointer slot
    // of the `database` binding: the out argument is the AddressOf that
    // exact place, with no staged temporary, and later reads observe the
    // same place the callee wrote.
    std::size_t outArguments = 0;
    for (const auto &function : frontend.mir.functionInstances()) {
      if (function.entryKind == lang::ProgramEntryKind::None)
        continue;
      const auto &body = function.body;
      for (const auto &block : body.blocks)
        for (const auto &call : block.instructions) {
          if (call.kind != lang::MirInstructionKind::Call ||
              call.operands.size() != 2)
            continue;
          const auto *input = definition(body, call.operands[1]);
          const auto *address =
              input != nullptr &&
                      input->kind == lang::MirInstructionKind::CallInput &&
                      input->operands.size() == 1
                  ? definition(body, input->operands.front())
                  : nullptr;
          if (address == nullptr ||
              address->kind != lang::MirInstructionKind::Compute ||
              address->operation != lang::MirOperation::AddressOf ||
              address->operands.size() != 1 ||
              address->operands.front().kind != lang::MirOperandKind::Address)
            continue;
          const auto *slot = body.findPlace(address->operands.front().place);
          const bool exactSlot =
              slot != nullptr &&
              slot->root == lang::MirPlaceRootKind::Binding &&
              slot->projections.empty() &&
              slot->type.kind == lang::SemanticType::RawPointer &&
              address->info.type.kind == lang::SemanticType::RawPointer;
          const bool reread = std::any_of(
              body.blocks.begin(), body.blocks.end(), [&](const auto &other) {
                return std::any_of(
                    other.instructions.begin(), other.instructions.end(),
                    [&](const lang::MirInstruction &load) {
                      return load.kind == lang::MirInstructionKind::Load &&
                             load.operands.size() == 1 && slot != nullptr &&
                             load.operands.front().place == slot->id;
                    });
              });
          outArguments += exactSlot && reread ? 1 : 0;
        }
    }
    expect(gti_test::verifyMirProgram(frontend).valid() && outArguments == 1,
           "opaque out arguments address real pointer slots without "
           "contextual staging or carrier reinterpretation");
    expect(emitsNatively(frontend),
           "the native backend compiles opaque-handle out arguments");
  } else {
    for (const lang::Diagnostic &diagnostic : frontend.diagnostics) {
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    }
  }

  const lang::FrontendResult ordinary = analyze("ordinary-handle-out.gti", R"(
[[c_opaque]] struct NativeDatabase;
void ordinary(NativeDatabase** out_database) {}
int main() { return 0; }
)");
  expect(ordinary.canGenerateCode(),
         "ordinary GTI functions should use the same nested-pointer types");

  const lang::FrontendResult nonOpaque = analyze("non-opaque-out.gti", R"(
[[c_abi]] struct NativeValue { mut int32_t value; };
[[c_opaque]] struct NativeDatabase;
extern "C" {
  int32_t write_scalar(int32_t** out_value);
  int32_t write_record(NativeValue** out_value);
  int32_t write_const_handle(const NativeDatabase** out_value);
}
int main() { return 0; }
)");
  expect(nonOpaque.canGenerateCode(),
         "the C boundary should admit scalar, record and qualified opaque "
         "nested pointers through the general recursive type family");

  const lang::FrontendResult retained = analyze("retained-handle-out.gti", R"(
[[c_opaque]] struct NativeDatabase;
extern "C" { int32_t database_open(NativeDatabase** out_database); }
int main() {
  mut NativeDatabase* database = nullptr;
  unsafe { auto retained = &database; }
  return 0;
}
)");
  expect(retained.canGenerateCode(),
         "a pointer-slot address should be an ordinary storable raw value");

  const lang::FrontendResult immutable = analyze("immutable-handle-out.gti", R"(
[[c_opaque]] struct NativeDatabase;
extern "C" { int32_t database_open(NativeDatabase** out_database); }
int main() {
  NativeDatabase* database = nullptr;
  unsafe { return database_open(&database); }
}
)");
  expect(!immutable.canGenerateCode() && hasCode(immutable, "GTI-S2003"),
         "an opaque-handle out argument should require a mutable pointer "
         "binding");
}

void testNativeArrayBoundarySurface() {
  const std::filesystem::path standardLibrary =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  const lang::FrontendResult frontend = lang::Frontend().analyze(
      "native-c-array.gti", R"(
[[c_opaque]] struct NativeHandle;
[[c_abi]] struct NativePoint { mut int32_t x; mut int32_t y; };

extern "C" {
  [[c_array(count)]] NativeHandle** native_handles(int32_t* count);
  [[c_array(count)]] const NativePoint* native_points(uint32_t* count);
  [[c_array(count)]] c_string* native_names(uint32_t* count);
}

int main() {
  mut int32_t handle_count = 0;
  mut uint32_t point_count = 0;
  mut uint32_t name_count = 0;
  unsafe {
    auto handles = native_handles(&handle_count);
    auto points = native_points(&point_count);
    auto names = native_names(&name_count);
    if (handles == nullptr || points == nullptr || names == nullptr) {
      return 1;
    }
  }
  return 0;
}
)",
      {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
  expect(frontend.canGenerateCode() && frontend.diagnostics.empty(),
         "c_array should pair returned native arrays with exact integer "
         "out-count parameters");
  if (!frontend.canGenerateCode()) {
    for (const lang::Diagnostic &diagnostic : frontend.diagnostics) {
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    }
    return;
  }

  const lang::LoweredProgram lowered = gti_test::lowerProgram(
      frontend, frontend.mir, frontend.mir, lang::TargetInfo::host());
  const std::string header =
      lang::NativeHeaderBackend().generate(lowered).contents;
  expect(header.find("NativeHandle** native_handles(int32_t* count)") !=
                 std::string::npos &&
             header.find("const NativePoint* native_points(uint32_t* count)") !=
                 std::string::npos &&
             header.find("const char** native_names(uint32_t* count)") !=
                 std::string::npos,
         "native headers should erase c_array metadata into exact recursive C "
         "pointer declarations");

  const auto nativeHandles =
      std::find_if(frontend.mir.functionInstances().begin(),
                   frontend.mir.functionInstances().end(),
                   [](const lang::MirFunctionInstance &instance) {
                     return instance.externalSymbol == "native_handles";
                   });
  expect(nativeHandles != frontend.mir.functionInstances().end() &&
             nativeHandles->cArrayCountParameter ==
                 std::optional<std::size_t>{0} &&
             gti_test::verifyMirProgram(frontend).valid(),
         "MIR should retain and verify the exact native-array count parameter");
  if (nativeHandles != frontend.mir.functionInstances().end()) {
    const std::size_t functionIndex = static_cast<std::size_t>(
        std::distance(frontend.mir.functionInstances().begin(), nativeHandles));

    lang::MirProgram missingPair = frontend.mir;
    auto &missingFunctions =
        const_cast<std::vector<lang::MirFunctionInstance> &>(
            missingPair.functionInstances());
    missingFunctions[functionIndex].cArrayCountParameter.reset();
    expect(gti_test::verifyMirProgram(missingPair).valid(),
           "An ordinary nested pointer return does not require native-array "
           "count metadata");

    lang::MirProgram invalidPair = frontend.mir;
    auto &invalidFunctions =
        const_cast<std::vector<lang::MirFunctionInstance> &>(
            invalidPair.functionInstances());
    invalidFunctions[functionIndex].cArrayCountParameter =
        invalidFunctions[functionIndex].parameterTypes.size();
    expect(!gti_test::verifyMirProgram(invalidPair).valid(),
           "MIR verification should reject an out-of-range native-array count "
           "parameter identity");
  }
}

void testNativeArrayBoundaryRejectsInvalidPairs() {
  const std::filesystem::path standardLibrary =
      std::filesystem::path(__FILE__).parent_path().parent_path() / "stdlib";
  const auto analyze = [&](std::string_view name, std::string source) {
    return lang::Frontend().analyze(
        std::filesystem::path(name), std::move(source),
        {standardLibrary / "prelude.gti"}, {}, {standardLibrary});
  };

  const lang::FrontendResult missing = analyze("c-array-missing.gti", R"(
extern "C" {
  [[c_array(missing)]] int32_t* native_values(int32_t* count);
}
int main() { return 0; }
)");
  expect(!missing.canGenerateCode() && hasCode(missing, "GTI-S2073"),
         "c_array should reject a count name outside its declaration");

  const lang::FrontendResult byValue = analyze("c-array-value.gti", R"(
extern "C" {
  [[c_array(count)]] int32_t* native_values(int32_t count);
}
int main() { return 0; }
)");
  expect(!byValue.canGenerateCode() && hasCode(byValue, "GTI-S2073"),
         "c_array should require a writable integer out-pointer");

  const lang::FrontendResult nonNative = analyze("c-array-gti.gti", R"(
[[c_array(count)]] int32_t* values(int32_t* count) { return nullptr; }
int main() { return 0; }
)");
  expect(!nonNative.canGenerateCode() && hasCode(nonNative, "GTI-S2073"),
         "c_array should remain confined to C-linkage declarations");

  const lang::FrontendResult unannotated = analyze("c-array-nested.gti", R"(
[[c_opaque]] struct NativeHandle;
extern "C" { NativeHandle** native_handles(int32_t* count); }
int main() { return 0; }
)");
  expect(unannotated.canGenerateCode(),
         "nested pointer returns should not require unrelated count metadata");

  const lang::FrontendResult ordinaryPositions =
      analyze("c-array-ordinary-nested.gti", R"(
class NestedField { int32_t** value = nullptr;  public: NestedField() = default; };
void consume(int32_t** value) {}
int main() {
  int32_t** local = nullptr;
  return 0;
}
)");
  expect(ordinaryPositions.canGenerateCode(),
         "nested pointers should compose in fields, parameters and locals");

  const lang::FrontendResult readOnlyCount =
      analyze("c-array-const-count.gti", R"(
extern "C" {
  [[c_array(count)]] int32_t* native_values(const int32_t* count);
}
int main() { return 0; }
)");
  expect(!readOnlyCount.canGenerateCode() &&
             hasCode(readOnlyCount, "GTI-S2073"),
         "c_array should require a writable count pointee");

  const lang::FrontendResult nestedCString = analyze("c-array-c-string.gti", R"(
extern "C" {
  [[c_array(count)]] c_string** native_names(uint32_t* count);
}
int main() { return 0; }
)");
  expect(nestedCString.canGenerateCode(),
         "a third physical pointer level should use the recursive ABI rule");
}

} // namespace

int main() {
  testCAndCppHeaderSurface();
  testCStringBoundarySurface();
  testCStringBoundaryRejectsUnprovedUses();
  testOpaqueHandleOutPointerSurface();
  testNativeArrayBoundarySurface();
  testNativeArrayBoundaryRejectsInvalidPairs();
  if (failures != 0) {
    std::cerr << failures << " native-header test(s) failed\n";
    return 1;
  }
  std::cout << "All native-header tests passed\n";
  return 0;
}
