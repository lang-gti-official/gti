#include "../src/compiler/llvm/abi.h"
#include "../src/compiler/llvm/body.h"
#include "../src/compiler/llvm/memory_types.h"
#include "../src/compiler/llvm/places.h"
#include "../src/compiler/llvm/runtime_abi.h"
#include "gti/driver/artifact.h"
#include "gti/driver/native_toolchain.h"
#include "gti/llvm_backend.h"
#include "gti/mir_verifier.h"
#include "gti/runtime_execution.h"
#include "gti/runtime_failure.h"
#include "lowered_program_test_support.h"
#include "verified_mir_test_access.h"

#include <llvm/IR/Constants.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/GlobalAlias.h>
#include <llvm/IR/IRBuilder.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace lang {
struct MirProgramTestAccess {
  static std::vector<MirFunctionInstance> &functions(MirProgram &program) {
    return program.functions;
  }
};
} // namespace lang

namespace {
using namespace lang;
using namespace lang::native_llvm;
int failures = 0;
void expect(bool value, const char *message) {
  if (!value) {
    std::cerr << "FAIL: " << message << '\n';
    ++failures;
  }
}
template <typename Exception, typename Action>
void rejects(Action action, const char *message) {
  bool rejected = false;
  try {
    action();
  } catch (const Exception &) {
    rejected = true;
  }
  expect(rejected, message);
}

VerifiedLoweredProgram fixture() {
  const auto frontend = Frontend().analyze("llvm-session.gti", R"(
struct Node { mut Node* next = nullptr; mut int32_t value = 0;  public: Node() = default; };
[[c_abi]] struct Packet { mut uint8_t tag; mut uint64_t value; };
[[c_abi]] union Overlay { mut uint64_t bits; mut double value; };
enum Data { empty, number(int value), pair(uint8_t tag, uint64_t value), node(Node value), flag(bool value) };
int recurse(int value) {
  if (value == 0) { return 0; }
  return recurse(value - 1);
}
bool identity(bool value) { return value; }
int place_components(mut int& input, int offset) {
  mut int values[3] = {4, 5, 6};
  mut int& selected = values[offset];
  selected = input;
  return values[1];
}
int raw_components(int* input, int offset) {
  unsafe { return input[offset]; }
}
unsafe mut int&<a> raw_claim_components<lifetime a>(int* address, mut int&<a> owner) {
  unsafe { return *address; }
}
int main() {
  Node node{};
  uint64_t sizes = sizeof(Packet) + sizeof(Overlay);
  return 0;
}
)");
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    throw std::runtime_error("invalid LLVM session test fixture");
  }
  std::vector<LoweredProgramIssue> issues;
  auto verified = verifiedLoweredProgram(
      gti_test::lowerProgram(frontend, frontend.mir, frontend.mir), issues);
  if (!verified)
    throw std::runtime_error("unverified LLVM session fixture");
  return *verified;
}

void testLayoutAndAbi(const VerifiedLoweredProgram &input) {
  Session session(input, {});
  const auto *executionAbi =
      llvm::mdconst::dyn_extract_or_null<llvm::ConstantInt>(
          session.module().getModuleFlag("gti.execution.abi"));
  std::string identityError;
  const auto identity =
      queryLlvmBackendIdentity(input.program().target(), {}, identityError);
  expect(executionAbi && executionAbi->getZExtValue() == executionAbiVersion,
         "module flag must bind the selected execution ABI revision");
  expect(identity && identity->privateAbi == executionAbiVersion &&
             executionAbi &&
             identity->privateAbi == executionAbi->getZExtValue(),
         "llvm.private-abi cache producer must match the emitted module ABI");
  auto &layouts = session.layouts();
  auto &abi = session.abi();
  const auto boolean = layouts.get(SemanticType::Bool);
  expect(boolean.value->isIntegerTy(1) && boolean.storage->isIntegerTy(8) &&
             boolean.size == 1,
         "bool has distinct value/storage forms");
  const auto reference =
      layouts.get(SemanticType::referenceTo(SemanticType::Int32));
  expect(reference.value->isPointerTy() && reference.size == 8,
         "a reference transports the selected address");
  expect(layouts.get(SemanticType::StringView).value == abi.textView(),
         "text literals, storage, PHIs and ABI values share one physical type");
  const auto array =
      layouts.get(SemanticType::arrayOf(SemanticType::UInt16, 5));
  expect(array.addressOnly && array.size == 10 && array.stride == 2 &&
             array.alignment == 2,
         "arrays retain their exact stride and aggregate storage");
  const auto pointerSlots = layouts.get(
      SemanticType::arrayOf(SemanticType::rawPointerTo(SemanticType::Void), 3));
  expect(
      pointerSlots.addressOnly && pointerSlots.size == 24 &&
          pointerSlots.stride == 8 && pointerSlots.alignment == 8 &&
          llvm::cast<llvm::ArrayType>(pointerSlots.storage)
              ->getElementType()
              ->isPointerTy(),
      "pointer arrays store exact pointer-width values, not pointee layouts");
  const auto pointerGrid = layouts.get(SemanticType::arrayOf(
      SemanticType::arrayOf(SemanticType::rawPointerTo(SemanticType::Int32), 3),
      2));
  expect(pointerGrid.size == 48 && pointerGrid.stride == 24 &&
             pointerGrid.alignment == 8,
         "nested pointer arrays preserve row stride and natural alignment");
  const auto empty =
      layouts.get(SemanticType::arrayOf(SemanticType::UInt32, 0));
  expect(empty.size == 0 && empty.alignment == 4,
         "zero-sized storage retains alignment");
  rejects<BackendUnsupportedError>(
      [&] {
        static_cast<void>(layouts.get(SemanticType::arrayOf(
            SemanticType::UInt64, std::numeric_limits<std::uint64_t>::max())));
      },
      "oversized arrays reject before LLVM size computation");
  rejects<BackendUnsupportedError>(
      [&] { static_cast<void>(layouts.get(SemanticType::typeParameter(1))); },
      "unresolved types never acquire a guessed layout");
  for (const auto &instance : input.program().mir().classInstances()) {
    const auto layout = layouts.get(instance.type);
    const auto *declaration =
        input.program().findClassDeclaration(instance.declaration);
    if (declaration->qualifiedName == "Packet")
      expect(layout.size == 16 && layout.alignment == 8 &&
                 layout.fieldOffsets == std::vector<std::uint64_t>({0, 8}),
             "C records agree with sealed offsets, size and alignment");
    if (declaration->qualifiedName == "Overlay")
      expect(layout.size == 8 &&
                 layout.fieldOffsets == std::vector<std::uint64_t>({0, 0}),
             "union fields share offset zero and sealed extent");
    if (declaration->qualifiedName == "Node")
      expect(
          layout.size == 16 &&
              layout.fieldOffsets == std::vector<std::uint64_t>({0, 8}),
          "recursive pointer records are planned without recursive expansion");
  }
  expect(input.program().mir().payloadEnums().size() == 1,
         "layout fixture retains its concrete payload definition");
  for (const auto &payload : input.program().mir().payloadEnums()) {
    const auto &layout = layouts.payload(payload.type);
    expect(layout.type.addressOnly && layout.type.value->isPointerTy() &&
               layout.type.size == 24 && layout.type.alignment == 8 &&
               layout.type.fieldOffsets == std::vector<std::uint64_t>({0, 8}),
           "payload storage shares one aligned overlap after its exact tag");
    expect(layout.variants.size() == 5 &&
               layout.variants[0]->getNumElements() == 0 &&
               layout.variants[4]->getElementType(0)->isIntegerTy(8),
           "unit alternatives and bool payload storage retain exact shapes");
    expect(&layout == &layouts.payload(payload.type) &&
               layouts.get(payload.type).storage == layout.storage,
           "all payload layout consumers share a session-owned plan");
  }
  rejects<BackendUnsupportedError>(
      [&] {
        verifyTargetLayout(input.program().target(),
                           llvm::DataLayout("E-p:64:64"), session.context());
      },
      "wrong endianness rejects");
  rejects<BackendUnsupportedError>(
      [&] {
        verifyTargetLayout(input.program().target(),
                           llvm::DataLayout("e-p:32:32"), session.context());
      },
      "wrong pointer width rejects");
  rejects<BackendUnsupportedError>(
      [&] {
        verifyTargetLayout(input.program().target(),
                           llvm::DataLayout("e-p:64:64-i64:32:32"),
                           session.context());
      },
      "wrong scalar alignment rejects");
  const auto direct = abi.gti(SemanticType::Int32, {}, false);
  expect(direct.type->getReturnType()->isIntegerTy(32) &&
             direct.parameters.empty(),
         "failure-free scalar returns directly");
  const auto status = abi.gti(SemanticType::Int32, {}, true, true, true);
  expect(status.statusResult && status.type->getReturnType()->isIntegerTy(1) &&
             status.resultDestination == 0 && status.failureDestination == 1 &&
             status.parameters.size() == 5 &&
             status.parameters[2].channel == AbiChannel::Receiver &&
             status.parameters[3].channel == AbiChannel::CallerSite,
         "failure-capable ABI has explicit result/failure/receiver/caller "
         "channels");
  const auto aggregate =
      abi.gti(SemanticType::arrayOf(SemanticType::Int32, 2), {}, false);
  expect(aggregate.resultDestination == 0 &&
             aggregate.type->getReturnType()->isVoidTy(),
         "address-only returns use a destination without native C sret "
         "assumptions");
  const auto borrowed =
      abi.gti(SemanticType::referenceTo(SemanticType::Int32), {}, false);
  expect(borrowed.type->getReturnType()->isPointerTy() &&
             !borrowed.resultDestination,
         "reference results are addresses, not copied referents");
  const std::vector<SemanticType> narrow{SemanticType::Bool, SemanticType::Int8,
                                         SemanticType::UInt16};
  const auto native = abi.nativeC(SemanticType::Bool, narrow);
  expect(native.resultExtension == AbiExtension::Unsigned &&
             native.parameters[1].extension == AbiExtension::Signed &&
             native.parameters[2].extension == AbiExtension::Unsigned,
         "native narrow scalar ABI retains required extension attributes");
  rejects<BackendUnsupportedError>(
      [&] { static_cast<void>(abi.nativeC(SemanticType::StringView, {})); },
      "native aggregates cannot borrow private GTI classification");
  const auto *record =
      session.dataLayout().getStructLayout(abi.failureRecord());
  expect(record->getSizeInBytes() == sizeof(gti_failure_record_v2) &&
             record->getElementOffset(6) ==
                 offsetof(gti_failure_record_v2, message_size) &&
             record->getElementOffset(8) ==
                 offsetof(gti_failure_record_v2, message),
         "failure record matches the versioned C ABI");
  const auto *artifact =
      session.dataLayout().getStructLayout(abi.failureArtifact());
  expect(artifact->getSizeInBytes() ==
                 sizeof(gti_failure_artifact_descriptor_v1) &&
             artifact->getElementOffset(7) ==
                 offsetof(gti_failure_artifact_descriptor_v1,
                          canonical_descriptor_size),
         "failure descriptor matches the versioned C ABI");
  expect(session.dataLayout().getTypeAllocSize(abi.failureSite()) ==
                 sizeof(gti_failure_site_descriptor_v1) &&
             session.dataLayout().getTypeAllocSize(abi.failureOutcome()) ==
                 sizeof(gti_failure_outcome_descriptor_v1) &&
             session.dataLayout().getTypeAllocSize(abi.failureEmergency()) ==
                 sizeof(gti_failure_emergency_v2) &&
             session.dataLayout().getTypeAllocSize(abi.textView()) ==
                 sizeof(gti_c_string_view),
         "all required runtime records agree with native C sizes");
  const auto *begin =
      declareRuntimeService(session, RuntimeService::BeginThreadLocals);
  expect(begin->arg_empty() && begin->getReturnType()->isVoidTy(),
         "startup is an actual C void entry");
  expect(!begin->hasFnAttribute(llvm::Attribute::Cold),
         "ordinary runtime startup is not classified as failure-only");
  for (const auto service : {RuntimeService::EnterFailureCleanup,
                             RuntimeService::LeaveFailureCleanup,
                             RuntimeService::CheckFailureCleanup}) {
    const auto *cleanup = declareRuntimeService(session, service);
    expect(cleanup->hasFnAttribute(llvm::Attribute::Cold) &&
               !cleanup->hasFnAttribute(llvm::Attribute::NoUnwind) &&
               !cleanup->doesNotReturn(),
           "failure cleanup cost hints preserve return and unwind contracts");
    expect(declareRuntimeService(session, service) == cleanup,
           "repeated runtime declaration retains the canonical cost policy");
  }
  const auto *terminate =
      declareRuntimeService(session, RuntimeService::TerminateFailure);
  expect(terminate->arg_size() == 4 && terminate->doesNotReturn(),
         "failure containment uses the versioned C terminal ABI");
  llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getInt32Ty(session.context()), false),
      llvm::GlobalValue::ExternalLinkage, "gti_rt_failure_validate_v2",
      session.module());
  rejects<std::logic_error>(
      [&] {
        static_cast<void>(
            declareRuntimeService(session, RuntimeService::ValidateFailure));
      },
      "runtime declarations reject conflicting exact C signatures");
  std::vector<HirFunctionInstanceId> ids;
  for (const auto &function : input.program().mir().functionInstances())
    ids.push_back(function.id);
  abi.declareFunctions(ids);
  for (const auto id : ids) {
    auto *function = abi.declareFunction(id);
    expect(function->isDeclaration() && function->getMetadata("gti.source"),
           "all function signatures/provenance exist before body lowering");
  }
  session.verify();
  rejects<BackendUnsupportedError>(
      [&] { static_cast<void>(session.emitObject()); },
      "unlowered planned definitions cannot escape as linkable objects");
  Session debugSession(input, {.debugInfo = true});
  expect(debugSession.debugInfo() != nullptr,
         "debug sessions own the composed source metadata consumer");
  expect(session.debugInfo() == nullptr,
         "default sessions do not allocate a source debug consumer");
  for (const auto mode : {LlvmInstrumentationMode::Address,
                          LlvmInstrumentationMode::UndefinedMemory,
                          LlvmInstrumentationMode::AddressAndUndefinedMemory}) {
    Session diagnostic(input, {.instrumentation = mode});
    diagnostic.verify();
  }
  rejects<BackendUnsupportedError>(
      [&] {
        Session invalid(input,
                        {.instrumentation = LlvmInstrumentationMode::Thread});
      },
      "Thread instrumentation requires communicating-runtime provenance");
  rejects<std::invalid_argument>(
      [&] {
        Session invalid(input, {.instrumentation =
                                    static_cast<LlvmInstrumentationMode>(99)});
      },
      "invalid instrumentation identity rejects");
  rejects<std::invalid_argument>(
      [&] {
        Session invalid(
            input, {.optimization = static_cast<LlvmCodegenOptimization>(99)});
      },
      "invalid optimization identity rejects");
}

void testInvalidModule(const VerifiedLoweredProgram &input) {
  Session session(input, {});
  auto *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getInt32Ty(session.context()), false),
      llvm::GlobalValue::ExternalLinkage, "malformed", session.module());
  llvm::BasicBlock::Create(session.context(), "unterminated", function);
  rejects<std::logic_error>(
      [&] { session.verify(); },
      "LLVM verifier rejects malformed CFG before code generation");
  rejects<std::logic_error>([&] { static_cast<void>(session.emitObject()); },
                            "malformed modules cannot publish object bytes");
}

void testDiagnostics(const VerifiedLoweredProgram &input) {
  struct Diagnostic final : llvm::DiagnosticInfo {
    explicit Diagnostic(llvm::DiagnosticSeverity severity)
        : DiagnosticInfo(llvm::DK_FirstPluginKind, severity) {}
    void print(llvm::DiagnosticPrinter &printer) const override {
      printer << "LLVM session diagnostic probe";
    }
  };
  Session session(input, {});
  session.context().diagnose(Diagnostic(llvm::DS_Warning));
  expect(session.diagnostics().size() == 1 &&
             session.diagnostics().front().find("diagnostic probe") !=
                 std::string::npos,
         "LLVM diagnostics stay in the owning session");
  session.verify();
  session.context().diagnose(Diagnostic(llvm::DS_Error));
  rejects<std::runtime_error>([&] { session.verify(); },
                              "LLVM errors prevent artifact publication");
  Session separate(input, {});
  expect(separate.diagnostics().empty(),
         "independent sessions do not share diagnostics or IR");
  separate.module().setDataLayout("e-p:32:32");
  rejects<std::logic_error>(
      [&] { separate.verify(); },
      "module target-layout mutation cannot bypass the target contract");
}

// Exercise the private address component independently of program admission.
// Its place/loan identities come from a verified real source body. This is a
// component oracle, not an alternate executable GTI backend or coverage claim.
void emitPlaceComponentProbe(Session &session) {
  const auto &program = session.program().mir();
  const MirFunctionInstance *source = nullptr;
  for (const auto &candidate : program.functionInstances())
    if (candidate.parameterTypes.size() == 2 &&
        candidate.parameterTypes[0].kind == SemanticType::Reference &&
        candidate.parameterTypes[1] == SemanticType::Int32)
      source = &candidate;
  if (!source)
    throw std::logic_error("missing place-component source fixture");
  const auto &body = *findMirBody(program, {MirBodyKind::Function, source->id});
  const MirPlace *array = nullptr, *indexed = nullptr, *referent = nullptr;
  for (const auto &place : body.places) {
    if (place.type.kind == SemanticType::Array && place.projections.empty())
      array = &place;
    if (place.projections.size() == 1 &&
        place.projections[0].kind == MirProjectionKind::Index &&
        !place.projections[0].constantIndex)
      indexed = &place;
    if (place.binding == source->parameterBindings[0] &&
        place.projections.size() == 1)
      referent = &place;
  }
  if (!array || !indexed || !referent)
    throw std::logic_error("place-component fixture lost selected addresses");
  MirLoanId selected = 0;
  for (const auto &loan : body.loans)
    if (loan.kind == MirLoanKind::Local && !loan.entry)
      selected = loan.id;
  if (!selected)
    throw std::logic_error("place-component fixture lost its local loan");
  const auto pointer = SemanticType::rawPointerTo(SemanticType::Int32);
  const std::vector<SemanticType> parameters{pointer, SemanticType::Int32};
  const auto signature = session.abi().nativeC(SemanticType::Int32, parameters);
  auto *function = llvm::Function::Create(
      signature.type, llvm::GlobalValue::ExternalLinkage,
      "gti_llvm_place_component_probe", session.module());
  signature.applyTo(*function);
  llvm::IRBuilder<> ir(
      llvm::BasicBlock::Create(session.context(), "entry", function));
  std::vector<llvm::Value *> values(body.values.size() + 1);
  values.at(indexed->projections[0].index) = function->getArg(1);
  Places places(
      session, ir, body, values,
      [&](llvm::Value *failed, DefinedFailureOutcome outcome) {
        expect(outcome ==
                   DefinedFailureOutcome{DefinedFailureCode::IndexOutOfBounds,
                                         DefinedFailureDetail::FixedArray},
               "array component requests only the fixed-array bound failure");
        auto *failure = llvm::BasicBlock::Create(session.context(),
                                                 "bound.failed", function);
        auto *success = llvm::BasicBlock::Create(session.context(),
                                                 "bound.success", function);
        ir.CreateCondBr(failed, failure, success);
        ir.SetInsertPoint(failure);
        ir.CreateRet(ir.getInt32(-77));
        ir.SetInsertPoint(success);
      });
  places.allocate({});
  places.parameter({.binding = source->parameterBindings[0],
                    .type = source->parameterTypes[0]},
                   function->getArg(0), false);
  places.parameter({.binding = source->parameterBindings[1],
                    .type = source->parameterTypes[1]},
                   function->getArg(1), false);
  auto *storageType =
      llvm::cast<llvm::ArrayType>(session.layouts().get(array->type).storage);
  auto *initial = llvm::ConstantArray::get(
      storageType, {ir.getInt32(4), ir.getInt32(5), ir.getInt32(6)});
  places.store(initial, places.address(array->id), array->type);
  places.publish(selected, places.address(indexed->id));
  auto *input = places.load(places.address(referent->id), SemanticType::Int32);
  places.store(input, places.loan(selected), SemanticType::Int32);
  // Mutating the index SSA mapping cannot reseat an already selected loan.
  values.at(indexed->projections[0].index) = ir.getInt32(2);
  auto *one = places.index(places.address(array->id), array->type,
                           ir.getInt64(1), true);
  ir.CreateRet(
      ir.CreateAdd(places.load(places.loan(selected), SemanticType::Int32),
                   places.load(one, SemanticType::Int32)));
  session.requireDefinition(*function);
}

void emitRawAddressComponentProbe(Session &session) {
  const auto &program = session.program().mir();
  const MirFunctionInstance *source = nullptr;
  for (const auto &candidate : program.functionInstances())
    if (candidate.parameterTypes.size() == 2 &&
        candidate.parameterTypes[0].kind == SemanticType::RawPointer &&
        candidate.parameterTypes[1] == SemanticType::Int32)
      source = &candidate;
  if (!source)
    throw std::logic_error("missing raw-address component source fixture");
  const auto &body = *findMirBody(program, {MirBodyKind::Function, source->id});
  const MirPlace *indexed = nullptr;
  for (const auto &place : body.places)
    if (place.root == MirPlaceRootKind::Value &&
        place.projections.size() == 1 &&
        place.projections[0].kind == MirProjectionKind::RawIndex)
      indexed = &place;
  if (!indexed)
    throw std::logic_error("missing verified raw-index place");
  const auto signature =
      session.abi().nativeC(SemanticType::Int32, source->parameterTypes);
  auto *function = llvm::Function::Create(
      signature.type, llvm::GlobalValue::ExternalLinkage,
      "gti_llvm_raw_address_component_probe", session.module());
  signature.applyTo(*function);
  llvm::IRBuilder<> ir(
      llvm::BasicBlock::Create(session.context(), "entry", function));
  std::vector<llvm::Value *> values(body.values.size() + 1);
  values.at(indexed->value) = function->getArg(0);
  values.at(indexed->projections[0].index) = function->getArg(1);
  Places places(
      session, ir, body, values, [](llvm::Value *, DefinedFailureOutcome) {
        throw std::logic_error(
            "raw-address obligations must not become checked-array guards");
      });
  places.allocate({});
  auto *address = places.address(indexed->id);
  auto *advanced = places.advance(function->getArg(0), SemanticType::Int32,
                                  function->getArg(1), true, false);
  auto *restored = places.advance(advanced, SemanticType::Int32,
                                  function->getArg(1), true, true);
  auto *valid = ir.CreateAnd(ir.CreateICmpEQ(address, advanced),
                             ir.CreateICmpEQ(restored, function->getArg(0)));
  valid = ir.CreateAnd(
      valid,
      ir.CreateICmpEQ(
          places.difference(advanced, function->getArg(0), SemanticType::Int32),
          ir.CreateSExt(function->getArg(1), ir.getInt64Ty())));
  auto *value = places.load(address, SemanticType::Int32);
  ir.CreateRet(ir.CreateSelect(valid, value, ir.getInt32(-99)));
  session.requireDefinition(*function);
}

void emitRawClaimComponentProbe(Session &session) {
  const auto &program = session.program().mir();
  const MirBody *body = nullptr;
  const MirInstruction *claim = nullptr;
  for (const auto &candidate : program.functionInstances()) {
    const auto *current =
        findMirBody(program, {MirBodyKind::Function, candidate.id});
    if (!current)
      continue;
    for (const auto &block : current->blocks)
      for (const auto &stage : block.instructions)
        if (stage.intrinsic == IntrinsicKind::RawBorrowMut) {
          body = current;
          claim = &stage;
        }
  }
  if (!claim || !claim->loan ||
      claim->borrowOrigin != BorrowOriginKind::Argument ||
      claim->borrowArgument != 1)
    throw std::logic_error(
        "missing verified owner-backed raw reference fixture");
  const std::vector<SemanticType> parameters{
      SemanticType::rawPointerTo(SemanticType::Int32),
      SemanticType::rawPointerTo(SemanticType::Int32)};
  const auto signature = session.abi().nativeC(SemanticType::Int32, parameters);
  auto *function = llvm::Function::Create(
      signature.type, llvm::GlobalValue::ExternalLinkage,
      "gti_llvm_raw_claim_component_probe", session.module());
  signature.applyTo(*function);
  llvm::IRBuilder<> ir(
      llvm::BasicBlock::Create(session.context(), "entry", function));
  std::vector<llvm::Value *> values(body->values.size() + 1);
  Places places(session, ir, *body, values,
                [](llvm::Value *, DefinedFailureOutcome) {
                  throw std::logic_error(
                      "verified raw assertion has no runtime failure check");
                });
  places.allocate({});
  // The owner protects the referent but is not its physical address. Publish
  // the already evaluated pointer, never the witness's protected source place.
  places.publish(*claim->loan, function->getArg(0));
  places.store(ir.getInt32(39), places.loan(*claim->loan), SemanticType::Int32);
  ir.CreateRet(places.load(function->getArg(1), SemanticType::Int32));
  session.requireDefinition(*function);
}

void testObjectHandoff(const VerifiedLoweredProgram &input) {
  namespace fs = std::filesystem;
  const auto root =
      fs::temp_directory_path() /
      ("gti-llvm-object-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directory(root);
  struct Cleanup {
    fs::path root;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(root, ignored);
    }
  } cleanup{root};
  const std::string consumer = R"(
#include <stdint.h>
#include <stdbool.h>
extern const unsigned char gti_llvm_object_probe[8];
extern int8_t gti_llvm_echo_i8(int8_t);
extern uint16_t gti_llvm_echo_u16(uint16_t);
extern bool gti_llvm_echo_bool(bool);
extern double gti_llvm_echo_double(double);
extern int8_t gti_llvm_call_c_i8(int8_t);
extern int32_t gti_llvm_place_component_probe(int32_t*, int32_t);
extern int32_t gti_llvm_raw_address_component_probe(int32_t*, int32_t);
extern int32_t gti_llvm_raw_claim_component_probe(int32_t*, int32_t*);
int8_t native_c_echo_i8(int8_t value) { return value; }
int main(void) {
  const unsigned char expected[8] = {0, 128, 255, 13, 10, 0, 26, 127};
  for (int i = 0; i < 8; ++i) if (gti_llvm_object_probe[i] != expected[i]) return 1;
  if (gti_llvm_echo_i8(-127) != -127 || gti_llvm_echo_i8(126) != 126) return 2;
  if (gti_llvm_echo_u16(65535) != 65535) return 3;
  if (!gti_llvm_echo_bool(true) || gti_llvm_echo_bool(false)) return 4;
  if (gti_llvm_echo_double(-3.5) != -3.5) return 5;
  if (gti_llvm_call_c_i8(-127) != -127) return 6;
  int32_t claimed = 11, owner = 77;
  if (gti_llvm_raw_claim_component_probe(&claimed, &owner) != 77 || claimed != 39 || owner != 77) return 13;
  int32_t input = 9;
  if (gti_llvm_place_component_probe(&input, 1) != 18 || input != 9) return 7;
  if (gti_llvm_place_component_probe(&input, 0) != 14 || input != 9) return 8;
  if (gti_llvm_place_component_probe(&input, -1) != -77 ||
      gti_llvm_place_component_probe(&input, 3) != -77) return 9;
  int32_t data[4] = {11, 22, 33, 44};
  if (gti_llvm_raw_address_component_probe(data, 2) != 33 ||
      gti_llvm_raw_address_component_probe(data + 1, -1) != 11 ||
      gti_llvm_raw_address_component_probe(data + 1, 2) != 44) return 10;
  return 0;
}
)";
  const auto csource = root / "consumer.c";
  expect(driver::writeArtifact(csource, consumer) ==
             driver::ArtifactWriteStatus::Success,
         "write C object consumer");
  driver::NativeToolchain toolchain;
  expect(toolchain
             .invoke(driver::NativeCCompileRequest(
                 driver::discoverCCompiler(), csource, root / "consumer.o",
                 driver::CStandard::C17, OptimizationLevel::O2, {}, {}))
             .succeeded(),
         "compile native object consumer");
  for (const auto level :
       {LlvmCodegenOptimization::None, LlvmCodegenOptimization::Less,
        LlvmCodegenOptimization::Default,
        LlvmCodegenOptimization::Aggressive}) {
    Session session(input, {.optimization = level});
    auto &abi = session.abi();
    emitPlaceComponentProbe(session);
    emitRawAddressComponentProbe(session);
    emitRawClaimComponentProbe(session);
    // Native ABI oracle only: these identity bodies are not GTI instruction
    // lowering, a hosted entry, or evidence of any admitted language family.
    for (const auto &[name, type] :
         std::vector<std::pair<std::string, SemanticType>>{
             {"gti_llvm_echo_i8", SemanticType::Int8},
             {"gti_llvm_echo_u16", SemanticType::UInt16},
             {"gti_llvm_echo_bool", SemanticType::Bool},
             {"gti_llvm_echo_double", SemanticType::Double}}) {
      const std::vector<SemanticType> parameters{type};
      const auto plan = abi.nativeC(type, parameters);
      auto *function =
          llvm::Function::Create(plan.type, llvm::GlobalValue::ExternalLinkage,
                                 name, session.module());
      plan.applyTo(*function);
      auto *block =
          llvm::BasicBlock::Create(session.context(), "entry", function);
      llvm::ReturnInst::Create(session.context(), function->getArg(0), block);
    }
    const std::vector<std::uint8_t> payload{0, 128, 255, 13, 10, 0, 26, 127};
    const std::vector<SemanticType> cParameters{SemanticType::Int8};
    const auto cPlan = abi.nativeC(SemanticType::Int8, cParameters);
    auto *cTarget =
        llvm::Function::Create(cPlan.type, llvm::GlobalValue::ExternalLinkage,
                               "native_c_echo_i8", session.module());
    cPlan.applyTo(*cTarget);
    auto *wrapper =
        llvm::Function::Create(cPlan.type, llvm::GlobalValue::ExternalLinkage,
                               "gti_llvm_call_c_i8", session.module());
    cPlan.applyTo(*wrapper);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(session.context(), "entry", wrapper));
    auto *call = builder.CreateCall(cTarget, {wrapper->getArg(0)});
    cPlan.applyTo(*call);
    builder.CreateRet(call);
    auto *constant = llvm::ConstantDataArray::get(session.context(), payload);
    new llvm::GlobalVariable(session.module(), constant->getType(), true,
                             llvm::GlobalValue::ExternalLinkage, constant,
                             "gti_llvm_object_probe");
    const auto object = session.emitObject();
    expect(object.kind == BackendArtifactKind::Object &&
               object.extension == ".o" && object.singleObject().size() > 100 &&
               object.singleObject().find('\0') != std::string::npos,
           "target machine emits actual binary object data at every "
           "optimization level");
    const auto staged = root / "probe.staged";
    const auto published = root / "probe.o";
    expect(driver::writeArtifact(staged, object.singleObject()) ==
                   driver::ArtifactWriteStatus::Success &&
               driver::publishArtifact(staged, published).succeeded(),
           "driver atomically publishes object bytes");
    std::ifstream stream(published, std::ios::binary);
    const std::string restored{std::istreambuf_iterator<char>(stream), {}};
    expect(
        restored == object.singleObject(),
        "object handoff preserves every byte including NUL and high-bit bytes");
    driver::NativeInputs inputs;
    inputs.libraryFiles.push_back(root / "consumer.o");
    const auto executable = root / "consumer";
    expect(
        toolchain
            .invoke(driver::NativeLinkRequest(driver::discoverNativeCompiler(),
                                              published, executable, inputs))
            .succeeded(),
        "NativeLinkRequest links LLVM objects without a source compilation "
        "step");
    const auto executed = driver::invokeProcess({executable.string()});
    expect(executed.succeeded(),
           ("linked C consumer observes exact object bytes (exit " +
            std::to_string(executed.exitCode) + ")")
               .c_str());
  }
}
void testConservativeClassObject() {
  const auto frontend = Frontend().analyze("llvm-rootless-class-object.gti", R"(
class Value {
  int data;
public:
  Value(int input) : data(input) {}
  int read() { return this.data; }
};
int inspect(int input) { Value value{input}; return value.read(); }
)");
  expect(frontend.canGenerateCode(),
         "rootless object consumer source verifies");
  if (!frontend.canGenerateCode())
    return;
  const auto lowered =
      gti_test::lowerProgram(frontend, frontend.mir, frontend.mir);
  std::vector<LoweredProgramIssue> issues;
  const auto input = verifiedLoweredProgram(lowered, issues);
  if (!input)
    throw std::runtime_error("rootless object consumer lost its source seal");
  const auto admission = planLlvmAdmission(*input);
  expect(admission.admitted() &&
             admission.closure() == LlvmAdmissionClosure::AllExecutableBodies,
         "real public object source keeps its complete conservative inventory");
  Session proof(*input, {});
  const auto target = std::find_if(
      proof.program().mir().functionInstances().begin(),
      proof.program().mir().functionInstances().end(),
      [&](const auto &function) {
        const auto *declaration =
            proof.program().findFunctionDeclaration(function.declaration);
        return declaration && declaration->qualifiedName == "inspect";
      });
  if (target == proof.program().mir().functionInstances().end())
    throw std::runtime_error(
        "rootless object consumer lost its selected GTI target");
  const auto domain = constantIntegerDomain(SemanticType::Int32);
  const bool sourceSignature =
      target->returnType == SemanticType::Int32 &&
      target->parameterTypes ==
          std::vector<SemanticType>{SemanticType::Int32} &&
      !target->mayRaiseDefinedFailure && !target->tracksCaller &&
      !target->owner && !target->neverReturns && domain &&
      domain->width == 32 && domain->signedValue &&
      proof.layouts().get(SemanticType::Int32).size == 4;
  expect(sourceSignature, "consumer target is independently proven infallible "
                          "signed int32 -> int32");
  if (!sourceSignature)
    return; // Never strip a failure/caller/receiver channel to obtain C
            // compatibility.
  const auto gti = proof.abi().gti(target->returnType, target->parameterTypes,
                                   target->mayRaiseDefinedFailure, false,
                                   target->tracksCaller);
  const auto nativeC =
      proof.abi().nativeC(target->returnType, target->parameterTypes);
  auto *function = proof.abi().declareFunction(target->id);
  auto *cDeclaration =
      llvm::Function::Create(nativeC.type, llvm::GlobalValue::ExternalLinkage,
                             "consumer.signature.proof", proof.module());
  nativeC.applyTo(*cDeclaration);
  const bool compatible =
      gti == nativeC && !gti.statusResult && !gti.resultDestination &&
      !gti.failureDestination && gti.parameters.size() == 1 &&
      gti.parameters[0].channel == AbiChannel::Argument &&
      gti.parameters[0].sourceIndex == 0 && !gti.parameters[0].indirect &&
      gti.type->getReturnType()->isIntegerTy(32) &&
      gti.type->getParamType(0)->isIntegerTy(32) &&
      function->getCallingConv() == llvm::CallingConv::C &&
      function->getCallingConv() == cDeclaration->getCallingConv() &&
      function->getFunctionType() == cDeclaration->getFunctionType() &&
      function->getAttributes() == cDeclaration->getAttributes();
  expect(compatible, "central GTI/C plans agree on complete physical channels, "
                     "attributes, extensions and calling convention");
  cDeclaration->eraseFromParent();
  if (!compatible)
    return;
  const std::string symbol = function->getName().str();
  // This tests one planner-proved scalar compatibility, not a stable GTI C
  // export or Library/Embedding ABI. Actual bytes come from public generate.
  namespace fs = std::filesystem;
  const auto root =
      fs::temp_directory_path() /
      ("gti-rootless-object-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directory(root);
  struct Cleanup {
    fs::path root;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(root, ignored);
    }
  } cleanup{root};
  const auto consumer = root / "consumer.c";
  expect(driver::writeArtifact(
             consumer, "#include <stdint.h>\nextern int32_t " + symbol +
                           "(int32_t);\nint main(void) { if (" + symbol +
                           "(25) != 25) return 1; if (" + symbol +
                           "(-7) != -7) return 2; return 0; }\n") ==
             driver::ArtifactWriteStatus::Success,
         "write planner-proved rootless object consumer");
  driver::NativeToolchain toolchain;
  const auto compiled = driver::invokeProcess(
      toolchain.command(driver::NativeCCompileRequest(
          driver::discoverCCompiler(), consumer, root / "consumer.o",
          driver::CStandard::C17, OptimizationLevel::O2, {}, {})),
      {.timeout = std::chrono::seconds(30), .isolateProcessGroup = true});
  if (!compiled.succeeded())
    std::cerr << compiled.output;
  expect(compiled.succeeded(), "compile the bounded C17 object consumer");
  if (!compiled.succeeded())
    return;
  fs::path published;
  std::string previous;
  for (const auto level :
       {LlvmCodegenOptimization::None, LlvmCodegenOptimization::Aggressive}) {
    const auto object = LlvmBackend({.optimization = level}).generate(lowered);
    published = root / (level == LlvmCodegenOptimization::None ? "source-O0.o"
                                                               : "source-O3.o");
    expect(object.kind == BackendArtifactKind::Object &&
               driver::writeArtifact(published, object.singleObject()) ==
                   driver::ArtifactWriteStatus::Success,
           "publish the actual public backend's ordinary-class object");
    driver::NativeInputs inputs;
    inputs.libraryFiles.push_back(root / "consumer.o");
    const auto executable =
        root / (level == LlvmCodegenOptimization::None ? "run-O0" : "run-O3");
    const auto linked = driver::invokeProcess(
        toolchain.command(driver::NativeLinkRequest(
            driver::discoverNativeCompiler(), published, executable, inputs)),
        {.timeout = std::chrono::seconds(30), .isolateProcessGroup = true});
    if (!linked.succeeded())
      std::cerr << linked.output;
    expect(linked.succeeded(),
           "link the unmodified public ordinary-class object");
    if (linked.succeeded()) {
      const auto run = driver::invokeProcess(
          {executable.string()}, {.captureSuccessfulOutput = true,
                                  .timeout = std::chrono::seconds(30),
                                  .isolateProcessGroup = true});
      if (!run.succeeded())
        std::cerr << run.output;
      expect(run.succeeded() && run.output.empty(),
             "O0/O3 execute actual constructor/getter observations 25 and -7");
    }
    previous = object.singleObject();
  }
  const auto unsupported =
      Frontend().analyze("llvm-rootless-pending-payload.gti", R"(
enum class Choice { empty, held(int value) };
class Value {
  Choice data;
public:
  Value(int input) : data(Choice::held(input)) {}
  int read() { return 0; }
};
int inspect(int input) { Value value{input}; return value.read(); }
)");
  expect(unsupported.canGenerateCode(),
         "negative object source has valid class storage and payload syntax");
  if (unsupported.canGenerateCode()) {
    const auto bad =
        gti_test::lowerProgram(unsupported, unsupported.mir, unsupported.mir);
    std::vector<LoweredProgramIssue> badIssues;
    const auto badVerified = verifiedLoweredProgram(bad, badIssues);
    expect(badVerified.has_value(),
           "pending payload negative retains its verified lowered snapshot");
    if (!badVerified)
      return;
    const auto badAdmission = planLlvmAdmission(*badVerified);
    expect(!badAdmission.admitted() &&
               std::any_of(badAdmission.requirements().begin(),
                           badAdmission.requirements().end(),
                           [](const auto &use) {
                             return use.required &&
                                    use.entry->key() == "Shape.PayloadEnum" &&
                                    !use.implementedShape;
                           }),
           "payload generation remains blocked by its exact pending coverage "
           "requirement");
    rejects<BackendUnsupportedError>(
        [&] {
          const auto object = LlvmBackend().generate(bad);
          static_cast<void>(
              driver::writeArtifact(published, object.singleObject()));
        },
        "pending payload generation rejects before replacing an existing "
        "object");
    std::ifstream stream(published, std::ios::binary);
    const std::string retained{std::istreambuf_iterator<char>(stream), {}};
    expect(retained == previous,
           "a rejected required body leaves previous artifact bytes unchanged");
  }
}

// Real source -> verified lowered bodies -> private native body component.
// Admission is tested separately; this does not grant a public coverage row.
void testClassBodyComponent() {
  const auto frontend = Frontend().analyze("llvm-class-component.gti", R"(
mut int events = 0;
class Ticket {
public:
  mut int value = 1;
  Ticket(int input) : value(input) { events = events * 10 + 1; }
  ~Ticket() { events = events * 10 + 2; }
  int read() { return this.value; }
public:
  Ticket() = default;
};
int divide(int value) { return 1 / value; }
class Field {
  int id;
  mut Field* constructed_at = nullptr;
public:
  Field(int id, bool fail) : id(id) {
    this.constructed_at = &this;
    if (fail) { [[discard]] divide(0); }
  }
  Field(Field&) = delete;
  Field(Field&&) = delete;
  ~Field() {
    if (this.constructed_at != &this) { events = 9; }
    events = events * 10 + this.id;
  }
};
class Partial {
  Field first;
  Field second;
  Field third;
public:
  Partial(bool fail) : first(Field(1, false)), second(Field(2, false)),
                       third(Field(3, fail)) {}
  ~Partial() { events = events * 10 + 4; }
};
int rollback(bool fail) { Partial value{fail}; return 0; }
class Element {
  int id;
  mut Element* constructed_at = nullptr;
public:
  Element(int id, bool fail) : id(id) {
    this.constructed_at = &this;
    if (fail) { [[discard]] divide(0); }
  }
  ~Element() {
    if (this.constructed_at != &this) { events = 9; }
    events = events * 10 + this.id;
  }
};
int array_rollback(bool fail) {
  Field values[3] = {Field(1, false), Field(2, false), Field(3, fail)};
  return 0;
}
int nested_array_rollback(bool fail) {
  Field values[2][2] = {{Field(1, false), Field(2, false)},
                        {Field(3, fail), Field(4, false)}};
  return 0;
}
mut int& select_reference(mut int& value, bool fail) {
  if (fail) { [[discard]] divide(0); }
  return value;
}
class Referenced {
  Field first;
  mut int& selected;
  Field last;
public:
  Referenced(mut int& value, bool fail) : first(Field(1, false)),
      selected(select_reference(value, fail)), last(Field(2, false)) {}
  void update() mut { this.selected = 42; }
};
int reference_rollback(bool fail) {
  mut int value = 0;
  { mut Referenced result = Referenced(value, fail); result.update(); }
  return value == 42 ? 0 : 1;
}
void consume_element(Element element, int other) {}
int argument_rollback(bool fail) {
  consume_element(Element(1, false), divide(fail ? 0 : 1));
  return 0;
}
class Cargo {
  int id;
public:
  Cargo(int id) : id(id) {}
  ~Cargo() { events = events * 10 + this.id; }
};
void consume_array(Cargo values[2], int other) {}
int array_argument_rollback(bool fail) {
  consume_array({Cargo(1), Cargo(2)}, divide(fail ? 0 : 1));
  return 0;
}
class Exit {
  bool fail;
public:
  Exit(bool fail) : fail(fail) {}
  ~Exit() { events = 4; if (this.fail) { [[discard]] divide(0); } }
};
Field return_rollback(bool fail) { Exit guard{fail}; return Field(5, false); }
int main() {
  { Ticket ticket{7}; if (ticket.read() != 7) { return 1; } }
  if (events != 12) { return 2; }
  events = 0;
  [[discard]] rollback(false);
  if (events != 4321) { return 3; }
  events = 0;
  [[discard]] array_rollback(false);
  if (events != 321) { return 4; }
  events = 0;
  [[discard]] nested_array_rollback(false);
  if (events != 4321) { return 8; }
  events = 0;
  if (reference_rollback(false) != 0 || events != 21) { return 9; }
  events = 0;
  [[discard]] argument_rollback(false);
  if (events != 1) { return 5; }
  events = 0;
  [[discard]] array_argument_rollback(false);
  if (events != 21) { return 6; }
  events = 0;
  { Field result = return_rollback(false); }
  return events == 45 ? 0 : 7;
}
)");
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.message << '\n';
    throw std::runtime_error("invalid native class component fixture");
  }
  std::vector<LoweredProgramIssue> issues;
  const auto program = verifiedLoweredProgram(
      gti_test::lowerProgram(frontend, frontend.mir, frontend.mir), issues);
  if (!program)
    throw std::runtime_error("unverified native class component fixture");
  const auto root =
      std::filesystem::temp_directory_path() /
      ("gti-llvm-class-component-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto layout = driver::discoverToolchainLayout(nullptr);
  driver::NativeToolchain toolchain;
  for (const auto level :
       {LlvmCodegenOptimization::None, LlvmCodegenOptimization::Less,
        LlvmCodegenOptimization::Default,
        LlvmCodegenOptimization::Aggressive}) {
    Session session(*program, {.optimization = level});
    const auto admission = planLlvmAdmission(*program, session.options());
    expect(admission.admitted(), "real class component has public admission");
    lowerScalarProgram(session, admission);
    auto *registration = llvm::StructType::getTypeByName(
        session.context(), "gti_thread_local_cleanup_entry_v1");
    const auto *shape = session.dataLayout().getStructLayout(registration);
    expect(shape->getSizeInBytes() ==
                   sizeof(gti_thread_local_cleanup_entry_v1) &&
               shape->getElementOffset(1) ==
                   offsetof(gti_thread_local_cleanup_entry_v1, storage) &&
               shape->getElementOffset(2) ==
                   offsetof(gti_thread_local_cleanup_entry_v1, cleanup) &&
               shape->getElementOffset(3) ==
                   offsetof(gti_thread_local_cleanup_entry_v1, artifact) &&
               shape->getElementOffset(4) ==
                   offsetof(gti_thread_local_cleanup_entry_v1, registered),
           "native TLS registration agrees with the public C record layout");
    // A test-only C main observes the real checked GTI call after failure,
    // rather than inferring cleanup from the process's terminal exit code.
    auto *original = session.module().getFunction("main");
    original->setName("gti_class_success_oracle");
    auto *main = llvm::Function::Create(original->getFunctionType(),
                                        llvm::GlobalValue::ExternalLinkage,
                                        "main", session.module());
    llvm::IRBuilder<> ir(
        llvm::BasicBlock::Create(session.context(), "entry", main));
    auto *success = ir.CreateCall(original);
    const auto symbol = program->program()
                            .mir()
                            .programInitializationPlan()
                            .steps.front()
                            .symbol;
    auto *events = session.module().getGlobalVariable(
        "__gti_native_v1_g" + std::to_string(symbol), true);
    ir.CreateStore(ir.getInt32(0), events);
    auto *correct = ir.CreateICmpEQ(success, ir.getInt32(0));
    unsigned probes = 0;
    for (const auto &target : program->program().mir().functionInstances()) {
      const auto *declaration =
          program->program().findFunctionDeclaration(target.declaration);
      if (!declaration ||
          (declaration->qualifiedName != "rollback" &&
           declaration->qualifiedName != "array_rollback" &&
           declaration->qualifiedName != "nested_array_rollback" &&
           declaration->qualifiedName != "reference_rollback" &&
           declaration->qualifiedName != "return_rollback" &&
           declaration->qualifiedName != "argument_rollback" &&
           declaration->qualifiedName != "array_argument_rollback"))
        continue;
      const bool returned = declaration->qualifiedName == "return_rollback";
      const bool argument = declaration->qualifiedName == "argument_rollback" ||
                            declaration->qualifiedName == "reference_rollback";
      ir.CreateStore(ir.getInt32(0), events);
      const auto abi =
          session.abi().gti(target.returnType, target.parameterTypes,
                            target.mayRaiseDefinedFailure);
      expect(abi.statusResult && abi.resultDestination,
             "rollback oracle uses the real checked value ABI");
      auto *result =
          ir.CreateAlloca(session.layouts().get(target.returnType).storage);
      auto *failure = ir.CreateAlloca(session.abi().failureChannel());
      auto *status = ir.CreateCall(session.abi().declareFunction(target.id),
                                   {result, failure, ir.getTrue()});
      abi.applyTo(*status);
      auto *code = ir.CreateLoad(
          ir.getInt16Ty(),
          ir.CreateStructGEP(
              session.abi().failureRecord(),
              ir.CreateStructGEP(session.abi().failureChannel(), failure, 0),
              1));
      correct = ir.CreateAnd(
          correct,
          ir.CreateAnd(
              ir.CreateNot(status),
              ir.CreateAnd(
                  ir.CreateICmpEQ(ir.CreateLoad(ir.getInt32Ty(), events),
                                  ir.getInt32(returned   ? 45
                                              : argument ? 1
                                                         : 21)),
                  ir.CreateICmpEQ(code,
                                  ir.getInt16(static_cast<unsigned>(
                                      DefinedFailureCode::DivisionByZero))))));
      ++probes;
    }
    expect(probes == 7,
           "field, array, prepared-argument and return rollback probes found");
    ir.CreateRet(ir.CreateSelect(correct, ir.getInt32(0), ir.getInt32(1)));
    expect(!ir.GetInsertBlock()->empty() &&
               ir.GetInsertBlock()->back().isTerminator(),
           "rollback function was found by sealed declaration identity");
    const auto object = session.emitObject();
    const auto path = root / "probe.o";
    expect(driver::writeArtifact(path, object.singleObject()) ==
               driver::ArtifactWriteStatus::Success,
           "write class component object");
    driver::NativeInputs inputs;
    inputs.finalLibraryFiles.push_back(layout.runtimeLibrary);
    const auto executable = root / "probe";
    const auto linked = toolchain.invoke(driver::NativeLinkRequest(
        driver::discoverNativeCompiler(), path, executable, inputs));
    if (!linked.succeeded())
      std::cerr << linked.output;
    expect(linked.succeeded(), "link class component with the C runtime ABI");
    if (linked.succeeded()) {
      const auto run = driver::invokeProcess({executable.string()});
      if (!run.succeeded())
        std::cerr << run.output;
      expect(run.succeeded(), "source lifecycle success and exact partial "
                              "rollback execute at O0-O3");
    }
  }
  std::filesystem::remove_all(root);
}

void testConcretePackAliases() {
  SemanticType empty;
  empty.kind = SemanticType::TypePack;
  empty.concretePack = true;
  const std::vector<SemanticType> noParameters;
  const std::vector<HirBindingId> noBindings;
  const std::vector<HirBindingId> emptyBinding{7};
  expect(concretePackPrefix(noParameters, emptyBinding, 7, empty) == 0,
         "empty trailing pack retains its exact source formal binding");
  expect(!concretePackPrefix(noParameters, noBindings, 7, empty),
         "an unrelated absent binding cannot witness an empty formal pack");
  auto pair = empty;
  pair.arguments = {SemanticType::Int32, SemanticType::Int32};
  const std::vector<HirBindingId> physicalContinuations{7, 0};
  expect(!concretePackPrefix(pair.arguments, physicalContinuations, 7, pair),
         "unproduced zero-continuation binding compatibility stays rejected");
  const std::vector<SemanticType> nonTrailing{pair, SemanticType::Int32};
  rejects<BackendUnsupportedError>(
      [&] { static_cast<void>(flattenConcreteParameters(nonTrailing)); },
      "non-trailing native packs remain rejected");
  namespace fs = std::filesystem;
  const auto root =
      fs::temp_directory_path() /
      ("gti-llvm-pack-aliases-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root);
  struct Cleanup {
    fs::path root;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(root, ignored);
    }
  } cleanup{root};
  for (const bool projected : {false, true}) {
    // The proof of the lifetime check covers only the MIR that it judged. This
    // test changes the MIR by hand, so it asks for no proof.
    FrontendOptions options;
    options.borrowCheck.enforce = false;
    options.borrowCheck.require = false;
    auto frontend = Frontend(options).analyze("pack-aliases.gti", R"(
struct Pair {
  int left;
  int right;
  Pair(int left, int right) : left(left), right(right) {}
  int sum() { return this.left + this.right; }
};
T create<T, Args...>(Args... args) { return T(args...); }
int main() { Pair value = create<Pair>(20, 22); return value.sum() == 42 ? 0 : 1; }
)");
    expect(frontend.canGenerateCode(), "pack alias source fixture is valid");
    bool duplicated = false;
    for (auto &function : MirProgramTestAccess::functions(frontend.mir)) {
      const MirPlace *selected = nullptr;
      for (const auto &place : function.body.places) {
        if (place.root != MirPlaceRootKind::Binding)
          continue;
        if ((!projected && place.projections.empty() &&
             place.type.kind == SemanticType::TypePack) ||
            (projected && place.projections.size() == 1 &&
             place.projections[0].kind == MirProjectionKind::PackElement)) {
          selected = &place;
          break;
        }
      }
      if (selected) {
        auto invalid = function.body;
        const auto root =
            std::find_if(invalid.places.begin(), invalid.places.end(),
                         [](const auto &place) {
                           return place.type.kind == SemanticType::TypePack &&
                                  place.projections.empty();
                         });
        const auto element =
            std::find_if(invalid.places.begin(), invalid.places.end(),
                         [](const auto &place) {
                           return place.projections.size() == 1 &&
                                  place.projections[0].kind ==
                                      MirProjectionKind::PackElement;
                         });
        if (root != invalid.places.end() && root->key &&
            element != invalid.places.end()) {
          element->key = root->key;
          element->key->projections.push_back(
              {.kind = PlaceProjectionKind::ConstantIndex,
               .index = root->type.arguments.size()});
          expect(!planConcreteParameters(function.parameterTypes,
                                         function.parameterBindings, invalid),
                 "a supplied conflicting projected key cannot be ignored");
        } else {
          expect(false,
                 "alias fixture retains its projected-key negative control");
        }
        auto alias = *selected;
        alias.id = function.body.places.size() + 1;
        function.body.places.push_back(std::move(alias));
        duplicated = true;
        break;
      }
    }
    expect(duplicated, "fixture retains a concrete pack root/element");
    const auto checked = gti_test::verifyMir(frontend.mir);
    for (const auto &error : checked.errors)
      std::cerr << error.message << '\n';
    expect(checked.valid(), "compatible duplicate pack views are verified MIR");
    if (!checked.valid())
      continue;
    std::vector<LoweredProgramIssue> issues;
    const auto program = verifiedLoweredProgram(
        gti_test::lowerProgram(frontend, frontend.mir, frontend.mir), issues);
    expect(program.has_value(), "duplicate views survive the sealed boundary");
    if (!program)
      continue;
    std::cout << (projected ? "projected" : "root")
              << " pack alias: MIR and sealed snapshot verified\n";
    for (const auto level :
         {LlvmCodegenOptimization::None, LlvmCodegenOptimization::Aggressive}) {
      try {
        const LlvmBackendOptions options{.optimization = level};
        const auto admission = planLlvmAdmission(*program, options);
        Session session(*program, options);
        expect(admission.admitted(),
               "concrete pack aliases have native admission");
        lowerScalarProgram(session, admission);
        const auto object = session.emitObject();
        const auto path = root / "probe.o";
        expect(driver::writeArtifact(path, object.singleObject()) ==
                   driver::ArtifactWriteStatus::Success,
               "write concrete pack alias object");
        driver::NativeInputs inputs;
        inputs.finalLibraryFiles.push_back(
            driver::discoverToolchainLayout(nullptr).runtimeLibrary);
        const auto executable = root / "probe";
        const auto linked =
            driver::NativeToolchain().invoke(driver::NativeLinkRequest(
                driver::discoverNativeCompiler(), path, executable, inputs));
        expect(linked.succeeded(), "link concrete pack alias source program");
        if (linked.succeeded())
          expect(driver::invokeProcess({executable.string()}).succeeded(),
                 "duplicate views preserve distinct incoming pack lanes");
      } catch (const std::exception &error) {
        std::cerr << (projected ? "projected" : "root")
                  << " pack alias: " << error.what() << '\n';
        expect(false, "verified aliases must not consume additional ABI lanes");
      }
    }
  }
}

void testPolymorphicStorageLayout(const std::filesystem::path &repository) {
  namespace fs = std::filesystem;
  const auto library = fs::canonical(repository / "stdlib/std/polymorphic.gti");
  std::ifstream input(library);
  std::string source(std::istreambuf_iterator<char>{input}, {});
  expect(input.good() || input.eof(), "read trusted polymorphic declarations");
  source += "\nnamespace slot_layout_probe {\n"
            "interface Target { int read(); };\nexport int run() {\n";
  for (std::uint64_t alignment = 1; alignment <= 4096; alignment *= 2)
    for (const auto capacity : {1, 4096})
      source += "gti_internal::polymorphic_storage<Target, " +
                std::to_string(capacity) + ", " + std::to_string(alignment) +
                "> slot_" + std::to_string(capacity) + "_" +
                std::to_string(alignment) + "{};\n";
  source += "return 0; } }\n";
  FrontendOptions options;
  options.lowerReachableOnly = true;
  options.lowerLibraryReachableOnly = true;
  auto frontend = Frontend(options).analyze(
      repository / "tests/slot-layout-entry.gti",
      "import std.polymorphic;\n"
      "int main() { return slot_layout_probe::run(); }\n",
      {repository / "stdlib/prelude.gti"}, {{library.string(), source}},
      {repository / "stdlib"});
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    throw std::runtime_error("invalid polymorphic slot layout source");
  }
  std::vector<LoweredProgramIssue> issues;
  const auto program = verifiedLoweredProgram(
      gti_test::lowerProgram(frontend, frontend.mir, frontend.mir), issues);
  if (!program)
    throw std::runtime_error("unverified polymorphic slot layout source");
  Session session(*program, {});
  const auto &mir = program->program().mir();
  std::size_t count = 0;
  for (const auto &owner : mir.classInstances()) {
    if (owner.compilerCapability !=
        CompilerCapabilityTypeKind::PolymorphicStorage)
      continue;
    ++count;
    expect(polymorphicStorageRepresentation(mir, owner),
           "real sealed capability has one concrete footprint");
    const auto slot = session.layouts().polymorphicStorage(owner.type);
    const auto layout = session.layouts().get(owner.type);
    const auto pointer = session.dataLayout().getPointerSize();
    const auto expectedAlignment = std::max<std::uint64_t>(
        session.dataLayout().getPointerABIAlignment(0).value(),
        slot.payloadAlignment);
    const auto roundUp = [](std::uint64_t value, std::uint64_t alignment) {
      return (value + alignment - 1) / alignment * alignment;
    };
    const auto payloadOffset = roundUp(2 * pointer, slot.payloadAlignment);
    expect(layout.storage == slot.type.storage && layout.addressOnly &&
               layout.alignment == expectedAlignment &&
               layout.fieldOffsets.at(slot.operationsIndex) == 0 &&
               layout.fieldOffsets.at(slot.interfaceIndex) == pointer &&
               layout.fieldOffsets.at(slot.payloadIndex) == payloadOffset &&
               layout.size ==
                   roundUp(payloadOffset + slot.capacity, expectedAlignment) &&
               layout.stride == layout.size,
           "inline slot extent and payload alignment use target DataLayout");
    auto *nested = llvm::StructType::get(
        session.context(),
        {llvm::Type::getInt8Ty(session.context()), layout.storage,
         llvm::Type::getInt8Ty(session.context())});
    const auto *nestedLayout = session.dataLayout().getStructLayout(nested);
    expect(nestedLayout->getElementOffset(1) == expectedAlignment &&
               nestedLayout->getElementOffset(2) ==
                   expectedAlignment + layout.size &&
               session.dataLayout().getABITypeAlign(nested).value() ==
                   expectedAlignment,
           "slot alignment survives ordinary containment without alloca "
           "overrides");
    auto invalid = owner;
    invalid.compilerCapability = CompilerCapabilityTypeKind::None;
    expect(!polymorphicStorageRepresentation(mir, invalid),
           "nominal spelling without capability does not grant representation");
    invalid = owner;
    invalid.type.valueArguments[1] = CompileTimeValue::uint64(3);
    expect(!polymorphicStorageRepresentation(mir, invalid),
           "non-power-of-two alignment rejects");
    invalid = owner;
    invalid.type.valueArguments[0] = CompileTimeValue::uint64(0);
    expect(!polymorphicStorageRepresentation(mir, invalid),
           "zero capacity rejects");
    invalid = owner;
    invalid.type.valueArguments[0] = CompileTimeValue::uint64(4097);
    expect(!polymorphicStorageRepresentation(mir, invalid),
           "oversized capacity rejects");
    invalid = owner;
    invalid.type.arguments[0] = SemanticType::Int32;
    expect(!polymorphicStorageRepresentation(mir, invalid),
           "non-interface target rejects");
    invalid = owner;
    invalid.requiresActiveCleanup = true;
    expect(!polymorphicStorageRepresentation(mir, invalid),
           "active cleanup cannot use inert slot representation");
  }
  expect(count == 26,
         "all capacities and supported alignment powers were tested");
  // Empty slots are hierarchy storage. Each construction, slot constructor
  // body and drop carries its own exact dispatch-storage witness; the
  // representation layout checked above grants none of them.
  const auto admission = planLlvmAdmission(*program);
  std::size_t constructors = 0;
  bool construct = false;
  bool drop = false;
  for (const auto &use : admission.requirements()) {
    if (!use.required || !use.implementedShape ||
        use.implementedShape->name != "NativeStaticDispatchStorage")
      continue;
    constructors += use.entry->key() == "MirBodyKind.Constructor";
    construct |= use.entry->key() == "MirInstructionKind.Construct";
    drop |= use.entry->key() == "MirInstructionKind.Drop";
  }
  if (!admission.admitted())
    std::cerr << "slot layout admission: " << admission.limitation() << '\n';
  expect(admission.admitted() && constructors == count && construct && drop,
         "empty slot lifecycle is admitted by exact hierarchy-storage "
         "witnesses");

  // Native representation oracle only, not an alternative GTI body emitter.
  // The external observer prevents alignment and payload accesses from being
  // folded away based solely on LLVM's own layout assumptions.
  const auto root =
      fs::temp_directory_path() /
      ("gti-slot-layout-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directory(root);
  struct Cleanup {
    fs::path root;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(root, ignored);
    }
  } cleanup{root};
  const auto consumer = root / "consumer.c";
  expect(driver::writeArtifact(consumer, R"(
#include <stdint.h>
#include <stddef.h>
extern int gti_slot_probe(void);
int gti_slot_observe(void *slot, void *payload, uint64_t size,
                     uint64_t alignment, uint64_t capacity) {
  uint64_t owner_align = alignment > _Alignof(void*) ? alignment : _Alignof(void*);
  uint64_t offset = (2 * sizeof(void*) + alignment - 1) / alignment * alignment;
  uint64_t expected = (offset + capacity + owner_align - 1) / owner_align * owner_align;
  if ((uintptr_t)slot % owner_align || (uintptr_t)payload % alignment ||
      (unsigned char*)payload - (unsigned char*)slot != (ptrdiff_t)offset ||
      size != expected) return 1;
  ((unsigned char*)payload)[0] = 91;
  ((unsigned char*)payload)[capacity - 1] = 92;
  return 0;
}
int main(void) { return gti_slot_probe(); }
)") == driver::ArtifactWriteStatus::Success,
         "write inline slot C observer");
  driver::NativeToolchain toolchain;
  const auto cobject = root / "consumer.o";
  const auto compiled = toolchain.invoke(driver::NativeCCompileRequest(
      driver::discoverCCompiler(), consumer, cobject, driver::CStandard::C17,
      OptimizationLevel::O2, {}, {}));
  expect(compiled.succeeded(), "compile inline slot C observer");
  if (!compiled.succeeded())
    return;
  for (const auto level :
       {LlvmCodegenOptimization::None, LlvmCodegenOptimization::Aggressive}) {
    Session native(*program, {.optimization = level});
    const auto plan = native.abi().nativeC(SemanticType::Int32, {});
    auto *probe =
        llvm::Function::Create(plan.type, llvm::GlobalValue::ExternalLinkage,
                               "gti_slot_probe", native.module());
    plan.applyTo(*probe);
    const std::vector<SemanticType> parameters{
        SemanticType::rawPointerTo(SemanticType::UInt8),
        SemanticType::rawPointerTo(SemanticType::UInt8), SemanticType::UInt64,
        SemanticType::UInt64, SemanticType::UInt64};
    const auto observerPlan =
        native.abi().nativeC(SemanticType::Int32, parameters);
    auto *observer = llvm::Function::Create(
        observerPlan.type, llvm::GlobalValue::ExternalLinkage,
        "gti_slot_observe", native.module());
    observerPlan.applyTo(*observer);
    llvm::IRBuilder<> ir(
        llvm::BasicBlock::Create(native.context(), "entry", probe));
    llvm::Value *result = ir.getInt32(0);
    for (const auto &owner : mir.classInstances()) {
      if (!polymorphicStorageRepresentation(mir, owner))
        continue;
      const auto slot = native.layouts().polymorphicStorage(owner.type);
      auto *address = ir.CreateAlloca(slot.type.storage);
      auto *payload =
          ir.CreateStructGEP(slot.type.storage, address, slot.payloadIndex);
      auto *call = ir.CreateCall(observer,
                                 {address, payload, ir.getInt64(slot.type.size),
                                  ir.getInt64(slot.payloadAlignment),
                                  ir.getInt64(slot.capacity)});
      observerPlan.applyTo(*call);
      auto *last = ir.CreateInBoundsGEP(ir.getInt8Ty(), payload,
                                        ir.getInt64(slot.capacity - 1));
      auto *actual =
          ir.CreateZExt(ir.CreateLoad(ir.getInt8Ty(), last), ir.getInt32Ty());
      result = ir.CreateOr(
          result, ir.CreateOr(call, ir.CreateXor(actual, ir.getInt32(92))));
    }
    ir.CreateRet(result);
    native.requireDefinition(*probe);
    const auto object = native.emitObject();
    const auto path = root / "probe.o";
    expect(driver::writeArtifact(path, object.singleObject()) ==
               driver::ArtifactWriteStatus::Success,
           "write native inline slot layout object");
    driver::NativeInputs inputs;
    inputs.libraryFiles.push_back(cobject);
    const auto executable = root / "probe";
    const auto linked = toolchain.invoke(driver::NativeLinkRequest(
        driver::discoverNativeCompiler(), path, executable, inputs));
    expect(linked.succeeded(), "link native inline slot layout object");
    if (linked.succeeded())
      expect(driver::invokeProcess({executable.string()}).succeeded(),
             "native slot addresses and full payload extents agree with C at "
             "O0/O3");
  }
}

void testPayloadUniqueOwner(const std::filesystem::path &repository,
                            bool sourceOnly) {
  namespace fs = std::filesystem;
  const auto library = fs::canonical(repository / "stdlib/std/memory.gti");
  std::ifstream input(library);
  std::string source(std::istreambuf_iterator<char>{input}, {});
  expect(input.good() || input.eof(),
         "read actual trusted memory declarations");
  // Overlay a real trusted unit, keeping its capability declarations intact.
  // Only this source fixture may name the private scalar owner representation.
  source += R"(
namespace payload_owner_probe {
mut int32_t allocated = 0;
mut int32_t released = 0;
extern "C" { void payload_owner_observe_v1(const int32_t* value); }
enum Packet { owned(gti_internal::unique_owner<int32_t> value) };
gti_internal::unique_owner<int32_t> extract() {
  mut Packet source = Packet::owned(gti_internal::allocate_unique_owner<int32_t>(42));
  switch (std::move(source)) {
  case Packet::owned(value): return std::move(value);
  }
}
export int run() {
  {
    gti_internal::unique_owner<int32_t> selected = extract();
    // The source payload is already dead, while its extracted owner is live.
    unsafe { payload_owner_observe_v1(&gti_internal::unique_owner_borrow(selected)); }
    if (allocated != 1 || released != 0) { return 1; }
    if (gti_internal::unique_owner_borrow(selected) != 42) { return 2; }
  }
  // Counter writes belong to the instrumented provider. Observe them through
  // an ordinary foreign edge, preserving production allocation effect facts.
  unsafe { payload_owner_observe_v1(nullptr); }
  return allocated == 1 && released == 1 ? 0 : 3;
}
}
)";
  FrontendOptions options;
  options.lowerReachableOnly = true;
  options.lowerLibraryReachableOnly = true;
  auto frontend = Frontend(options).analyze(
      repository / "tests/payload-owner-entry.gti",
      "import std.memory;\n"
      "int main() { return payload_owner_probe::run(); }\n",
      {repository / "stdlib/prelude.gti"}, {{library.string(), source}},
      {repository / "stdlib"});
  for (const auto &diagnostic : frontend.diagnostics)
    if (!frontend.canGenerateCode())
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  expect(frontend.canGenerateCode(),
         "trusted scalar-owner payload fixture produces authoritative MIR");
  if (!frontend.canGenerateCode())
    return;
  const auto checked = gti_test::verifyMir(frontend.mir);
  expect(checked.valid(), "scalar-owner payload MIR verifies without mutation");
  std::vector<LoweredProgramIssue> issues;
  const auto program = verifiedLoweredProgram(
      gti_test::lowerProgram(frontend, frontend.mir, frontend.mir), issues);
  expect(program.has_value(), "scalar-owner payload crosses sealed boundary");
  if (!program)
    return;
  const auto &mir = program->program().mir();
  std::array<SymbolId, 2> counterSymbols{};
  for (std::size_t index = 0; index < counterSymbols.size(); ++index) {
    const auto name = index == 0 ? "payload_owner_probe::allocated"
                                 : "payload_owner_probe::released";
    unsigned matches = 0;
    bool valid = false;
    for (const auto &symbol : program->program().symbols()) {
      if (symbol.qualifiedName != name)
        continue;
      ++matches;
      counterSymbols[index] = symbol.id;
      valid = symbol.kind == SymbolKind::GlobalVariable &&
              symbol.type == SemanticType::Int32 && symbol.mutableBinding;
    }
    expect(matches == 1 && valid,
           "each provider counter is one exact sealed mutable scalar global");
    if (matches != 1 || !valid)
      return;
  }
  const auto owner = SemanticType::uniqueOwnerOf(SemanticType::Int32);
  bool exactField = false;
  for (const auto &payload : mir.payloadEnums())
    for (const auto &variant : payload.variants)
      exactField |= variant.payloadTypes == std::vector<SemanticType>{owner};
  bool move = false;
  bool payloadDrop = false;
  bool ownerDrop = false;
  for (const auto &function : mir.functionInstances()) {
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        move |= instruction.operation == MirOperation::PayloadExtract &&
                instruction.info.type == owner &&
                instruction.payloadExtractionKind ==
                    PayloadExtractionKind::MoveValue;
        if (instruction.kind == MirInstructionKind::Drop &&
            instruction.destination) {
          const auto *place = function.body.findPlace(*instruction.destination);
          ownerDrop |= place && place->type == owner;
          payloadDrop |= place && mir.findPayloadEnum(place->type);
        }
      }
  }
  expect(exactField && move && payloadDrop && ownerDrop,
         "sealed body retains scalar UniqueOwner MoveValue and both drops");
  if (!exactField || !move || !payloadDrop || !ownerDrop)
    return;
  std::cout << "scalar UniqueOwner payload: verified source, MoveValue and "
               "both drops\n";
  if (sourceOnly)
    return;

  const auto root =
      fs::temp_directory_path() /
      ("gti-llvm-payload-owner-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root);
  struct Cleanup {
    fs::path root;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(root, ignored);
    }
  } cleanup{root};
  const auto shim = root / "provider.c";
  expect(driver::writeArtifact(shim, R"(
#define _POSIX_C_SOURCE 200112L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static void *active;
extern int32_t payload_owner_allocated_v1, payload_owner_released_v1;
void payload_owner_observe_v1(const int32_t *value) {
  if (payload_owner_allocated_v1 != 1 ||
      payload_owner_released_v1 != (value ? 0 : 1)) abort();
  if (value ? ((const void *)value != active || *value != 42) : active != NULL)
    abort();
}
static void *allocate(uint64_t bytes, uint64_t alignment) {
  if (payload_owner_allocated_v1 || !bytes || !alignment) abort();
  if (alignment < sizeof(void *)) alignment = sizeof(void *);
  void *address = NULL;
  if (posix_memalign(&address, (size_t)alignment, (size_t)bytes) || !address)
    abort();
  active = address;
  ++payload_owner_allocated_v1;
  return address;
}
void *gti_rt_malloc_v1(uint64_t bytes) { return allocate(bytes, sizeof(void *)); }
void *gti_rt_posix_memalign_v1(uint64_t bytes, uint64_t alignment, int32_t *status) {
  void *address = allocate(bytes, alignment);
  *status = 0;
  return address;
}
void gti_rt_posix_free_v1(void *address) {
  if (!address || address != active || payload_owner_released_v1) {
    fputs("payload provider: invalid or duplicate release\n", stderr);
    abort();
  }
  active = NULL;
  ++payload_owner_released_v1;
  free(address);
}
)") == driver::ArtifactWriteStatus::Success,
         "write versioned counting memory provider");
  driver::NativeToolchain toolchain;
  const auto shimObject = root / "provider.o";
  const auto compiled = toolchain.invoke(driver::NativeCCompileRequest(
      driver::discoverCCompiler(), shim, shimObject, driver::CStandard::C17,
      OptimizationLevel::O2, {}, {}));
  if (!compiled.succeeded())
    std::cerr << compiled.output;
  expect(compiled.succeeded(), "compile exact v1 count/double-free oracle");
  if (!compiled.succeeded())
    return;
  for (const auto level :
       {LlvmCodegenOptimization::None, LlvmCodegenOptimization::Aggressive}) {
    const LlvmBackendOptions options{.optimization = level};
    const auto admission = planLlvmAdmission(*program, options);
    Session session(*program, options);
    expect(admission.admitted(),
           "combined O7/O8 scalar-owner payload admission");
    if (!admission.admitted()) {
      std::cerr << admission.limitation() << '\n';
      return;
    }
    lowerScalarProgram(session, admission);
    // Only the test shim sees these aliases. Production admission/exports are
    // unchanged; verify and optimize this instrumented module normally.
    for (std::size_t index = 0; index < counterSymbols.size(); ++index) {
      auto *global = session.module().getGlobalVariable(
          "__gti_native_v1_g" + std::to_string(counterSymbols[index]), true);
      const bool valid = global && global->getValueType()->isIntegerTy(32) &&
                         !global->isConstant() && !global->isThreadLocal();
      expect(valid, "provider alias retains exact mutable global storage");
      if (!valid)
        return;
      llvm::GlobalAlias::create(global->getValueType(),
                                global->getAddressSpace(),
                                llvm::GlobalValue::ExternalLinkage,
                                index == 0 ? "payload_owner_allocated_v1"
                                           : "payload_owner_released_v1",
                                global, &session.module());
    }
    const auto object = root / "probe.o";
    expect(driver::writeArtifact(object, session.emitObject().singleObject()) ==
               driver::ArtifactWriteStatus::Success,
           "write real scalar-owner payload body object");
    driver::NativeInputs inputs;
    inputs.finalLibraryFiles = {
        shimObject, driver::discoverToolchainLayout(nullptr).runtimeLibrary};
    const auto executable = root / "probe";
    const auto linked = toolchain.invoke(driver::NativeLinkRequest(
        driver::discoverNativeCompiler(), object, executable, inputs));
    if (!linked.succeeded())
      std::cerr << linked.output;
    expect(linked.succeeded(), "link real body with independent memory oracle");
    if (linked.succeeded()) {
      const auto run = driver::invokeProcess({executable.string()});
      if (!run.succeeded()) {
        std::cerr << "scalar-owner payload program exit " << run.exitCode
                  << ": " << run.output;
      }
      expect(run.succeeded(), "scalar payload move has exactly one allocation "
                              "and release, without early or double cleanup");
      if (run.succeeded())
        std::cout << "scalar UniqueOwner payload: "
                  << (level == LlvmCodegenOptimization::None ? "O0" : "O3")
                  << " allocation/release 1/1, no early/double cleanup\n";
    }
  }
}

void testExecutionCAbi() {
  const auto root =
      std::filesystem::temp_directory_path() /
      ("gti-tls-c-oracle-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto layout = driver::discoverToolchainLayout(nullptr);
  const auto source = root / "oracle.c";
  expect(driver::writeArtifact(source, R"(
#include <gti/runtime_execution.h>
static int order;
static bool cleanup(void *value, gti_failure_record_v2 *failure,
                    const gti_failure_record_v2 *primary,
                    const gti_failure_artifact_descriptor_v1 *artifact) {
  (void)failure; (void)primary; (void)artifact;
  order = order * 10 + *(int *)value;
  return true;
}
int main(void) {
  int first = 1, second = 2;
  gti_thread_local_cleanup_entry_v1 a = {0}, b = {0};
  if (gti_rt_thread_locals_attached_v1() || gti_rt_thread_locals_closing_v1()) return 1;
  gti_rt_thread_locals_begin_v1();
  a.storage = &first; a.cleanup = cleanup;
  b.storage = &second; b.cleanup = cleanup;
  gti_rt_thread_locals_register_v1(&a);
  gti_rt_thread_locals_register_v1(&b);
  gti_rt_thread_locals_drain_v2(0, 0);
  gti_rt_thread_locals_drain_v2(0, 0);
  return order == 21 && !a.registered && !b.registered &&
         gti_rt_thread_locals_closing_v1() && !gti_rt_thread_locals_attached_v1() ? 0 : 2;
}
)") == driver::ArtifactWriteStatus::Success,
         "write C TLS oracle");
  driver::NativeToolchain toolchain;
  const auto object = root / "oracle.o";
  const auto compiled = toolchain.invoke(driver::NativeCCompileRequest(
      driver::discoverCCompiler(), source, object, driver::CStandard::C17,
      OptimizationLevel::O2, {layout.runtimeInclude}, {}));
  expect(compiled.succeeded(),
         "TLS runtime header and callback compile as C17");
  if (compiled.succeeded()) {
    driver::NativeInputs inputs;
    inputs.finalLibraryFiles.push_back(layout.runtimeLibrary);
    const auto executable = root / "oracle";
    const auto linked = toolchain.invoke(driver::NativeLinkRequest(
        driver::discoverNativeCompiler(), object, executable, inputs));
    expect(linked.succeeded(),
           "C TLS oracle links only to the runtime archive");
    if (linked.succeeded())
      expect(driver::invokeProcess({executable.string()}).succeeded(),
             "C TLS registration drains in reverse order exactly once");
  }
  std::filesystem::remove_all(root);
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc == 3 &&
        std::string_view(argv[1]) == "--polymorphic-storage-layout") {
      testPolymorphicStorageLayout(argv[2]);
      return failures == 0 ? 0 : 1;
    }
    if (argc >= 3 && std::string_view(argv[1]) == "--payload-unique-owner") {
      testPayloadUniqueOwner(argv[2], argc == 4 && std::string_view(argv[3]) ==
                                                       "--source-only");
      return failures == 0 ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--pack-aliases") {
      testConcretePackAliases();
      return failures == 0 ? 0 : 1;
    }
    const auto input = fixture();
    testLayoutAndAbi(input);
    testInvalidModule(input);
    testDiagnostics(input);
    testObjectHandoff(input);
    testConservativeClassObject();
    testClassBodyComponent();
    testConcretePackAliases();
    testExecutionCAbi();
  } catch (const std::exception &error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
  return failures == 0 ? 0 : 1;
}
