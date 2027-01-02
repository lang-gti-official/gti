#include "gti/llvm_backend.h"

#include "gti/compiled_interface_names.h"
#include "gti/generated_debug_origin.h"
#include "gti/llvm_admission.h"
#include "gti/lowered_program.h"
#include "gti/native_header.h"
#include "gti/support.h"
#include "gti/target.h"
#include "llvm/body.h"
#include "llvm/debug_info.h"
#include "llvm/placement.h"
#include "llvm/session.h"
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lang {
namespace {

bool sameNativeTarget(const TargetInfo &left, const TargetInfo &right) {
  return left.os == right.os && left.vendor == right.vendor &&
         left.arch == right.arch && left.dataLayout == right.dataLayout;
}

} // namespace

std::vector<std::string>
compiledLibrarySupportSymbols(std::string_view bytes,
                              const TargetInfo &target) {
  auto archive = llvm::object::Archive::create(llvm::MemoryBufferRef(
      llvm::StringRef(bytes.data(), bytes.size()), "compiled library runtime"));
  if (!archive)
    throw std::invalid_argument("invalid compiled library runtime archive: " +
                                llvm::toString(archive.takeError()));
  // Thin members can refer outside the pinned bytes and must never be opened.
  if ((*archive)->isThin())
    throw std::invalid_argument("compiled library runtime must not be thin");
  const auto machine = native_llvm::makeMachine(target, {});
  const auto &triple = machine->getTargetTriple();
  std::set<std::string> services;
  llvm::Error error = llvm::Error::success();
  for (const auto &child : (*archive)->children(error)) {
    auto binary = child.getAsBinary();
    if (!binary) {
      llvm::consumeError(std::move(error));
      throw std::invalid_argument("invalid compiled library runtime member: " +
                                  llvm::toString(binary.takeError()));
    }
    const auto *object =
        llvm::dyn_cast<llvm::object::ObjectFile>(binary->get());
    if (!object || !object->isRelocatableObject() ||
        object->getArch() != triple.getArch() ||
        object->getBytesInAddress() != 8 ||
        object->isMachO() != triple.isOSBinFormatMachO() ||
        object->isELF() != triple.isOSBinFormatELF() ||
        object->isCOFF() != triple.isOSBinFormatCOFF()) {
      llvm::consumeError(std::move(error));
      throw std::invalid_argument(
          "compiled library runtime target or format mismatch");
    }
    for (const auto &symbol : object->symbols()) {
      auto flags = symbol.getFlags();
      auto name = symbol.getName();
      if (!flags || !name) {
        if (!flags)
          llvm::consumeError(flags.takeError());
        if (!name)
          llvm::consumeError(name.takeError());
        llvm::consumeError(std::move(error));
        throw std::invalid_argument(
            "invalid compiled library runtime symbol table");
      }
      if (!(*flags & llvm::object::SymbolRef::SF_Global) ||
          (*flags & llvm::object::SymbolRef::SF_Undefined))
        continue;
      auto canonical = *name;
      if (object->isMachO())
        canonical.consume_front("_");
      // Admit only the runtime C ABI actually defined in this archive, not
      // arbitrary libc/C++ implementation symbols or a prefix-only promise.
      if (canonical.starts_with("gti_rt_"))
        services.insert(canonical.str());
    }
  }
  if (error)
    throw std::invalid_argument("invalid compiled library runtime inventory: " +
                                llvm::toString(std::move(error)));
  if (services.empty())
    throw std::invalid_argument(
        "compiled library runtime has no C ABI services");
  // LLVM may lower memory intrinsics/aggregate copies to the target's hosted
  // C ABI, including at O0. The ordinary final native link already supplies
  // these. Keep this target-derived support family explicit and bounded; it
  // does not authorize arbitrary producer native inputs or library names.
  const llvm::TargetLibraryInfoImpl implementation(triple);
  const llvm::TargetLibraryInfo libraries(implementation);
  for (auto function : {llvm::LibFunc_memcpy, llvm::LibFunc_memmove,
                        llvm::LibFunc_memset, llvm::LibFunc_bzero})
    if (libraries.has(function))
      services.insert(libraries.getName(function).str());
  return {services.begin(), services.end()};
}

void verifyCompiledScalarObject(std::string_view bytes,
                                const TargetInfo &target,
                                const std::vector<std::string> &symbols,
                                const std::vector<std::string> &imports) {
  auto parsed = llvm::object::ObjectFile::createObjectFile(
      llvm::MemoryBufferRef(llvm::StringRef(bytes.data(), bytes.size()),
                            "compiled scalar object"));
  if (!parsed)
    throw std::invalid_argument("invalid compiled scalar object: " +
                                llvm::toString(parsed.takeError()));
  const auto machine = native_llvm::makeMachine(target, {});
  const auto &triple = machine->getTargetTriple();
  const auto &object = **parsed;
  if (!object.isRelocatableObject() || object.getArch() != triple.getArch() ||
      object.getBytesInAddress() != 8 ||
      object.isMachO() != triple.isOSBinFormatMachO() ||
      object.isELF() != triple.isOSBinFormatELF() ||
      object.isCOFF() != triple.isOSBinFormatCOFF())
    throw std::invalid_argument(
        "compiled scalar object target or format mismatch");
  std::set<std::string> expected;
  for (const auto &symbol : symbols)
    expected.insert(object.isMachO() ? "_" + symbol : symbol);
  std::set<std::string> allowedImports;
  for (const auto &symbol : imports)
    allowedImports.insert(object.isMachO() ? "_" + symbol : symbol);
  for (const auto &symbol : object.symbols()) {
    auto flags = symbol.getFlags();
    auto name = symbol.getName();
    if (!flags || !name) {
      if (!flags)
        llvm::consumeError(flags.takeError());
      if (!name)
        llvm::consumeError(name.takeError());
      throw std::invalid_argument(
          "invalid compiled scalar object symbol table");
    }
    if (*flags & llvm::object::SymbolRef::SF_Undefined) {
      if (!allowedImports.contains(name->str()))
        throw std::invalid_argument(
            "compiled scalar library has unresolved native dependency: " +
            name->str());
      continue;
    }
    if (!(*flags & llvm::object::SymbolRef::SF_Global))
      continue;
    // Exception tables on ELF find an imported personality through this.
    if (auto personality = *name;
        object.isELF() && personality.consume_front("DW.ref.") &&
        (*flags & llvm::object::SymbolRef::SF_Weak) != 0 &&
        allowedImports.contains(personality.str()))
      continue;
    if (!expected.erase(name->str()))
      throw std::invalid_argument(
          "unexpected compiled scalar external definition: " + name->str());
    auto canonical = *name;
    if (object.isMachO())
      canonical.consume_front("_");
    const bool data = canonical.starts_with(compiledModuleDataPrefix);
    if (data || canonical.starts_with(compiledModuleFunctionPrefix)) {
      auto section = symbol.getSection();
      if (!section)
        throw std::invalid_argument("invalid native library symbol section: " +
                                    llvm::toString(section.takeError()));
      const bool weak = (*flags & llvm::object::SymbolRef::SF_Weak) != 0;
      if (*section == object.section_end() || (**section).isText() == data ||
          weak != data)
        throw std::invalid_argument(
            "native library code or storage linkage mismatch: " + name->str());
    }
  }
  if (!expected.empty())
    throw std::invalid_argument(
        "compiled scalar object is missing an exported symbol");
}

std::string_view llvmInstrumentationModeName(LlvmInstrumentationMode mode) {
  switch (mode) {
  case LlvmInstrumentationMode::None:
    return "none";
  case LlvmInstrumentationMode::Address:
    return "address";
  case LlvmInstrumentationMode::UndefinedMemory:
    return "undefined-memory";
  case LlvmInstrumentationMode::AddressAndUndefinedMemory:
    return "address-and-undefined-memory";
  case LlvmInstrumentationMode::Thread:
    return "thread";
  }
  throw std::invalid_argument("invalid LLVM instrumentation policy");
}

std::optional<LlvmBackendIdentity>
queryLlvmBackendIdentity(const TargetInfo &target, LlvmBackendOptions options,
                         std::string &error) {
  try {
    const auto machine = native_llvm::makeMachine(target, options);
    const auto layout = machine->createDataLayout();
    llvm::LLVMContext context;
    native_llvm::verifyTargetLayout(target, layout, context);
    static int executableAnchor;
    const std::string executable =
        llvm::sys::fs::getMainExecutable(nullptr, &executableAnchor);
    if (executable.empty()) {
      error = "cannot locate the containing compiler executable";
      return std::nullopt;
    }
    return LlvmBackendIdentity{
        .schema = "gti-llvm-object-identity-v2",
        .llvmVersion = LLVM_VERSION_STRING,
        .compilerExecutable = executable,
        .triple = machine->getTargetTriple().str(),
        .dataLayout = layout.getStringRepresentation(),
        .cpu = machine->getTargetCPU().str(),
        .tuneCpu = std::string(native_llvm::tuneCpu(target)),
        .features = machine->getTargetFeatureString().str(),
        .privateAbi = native_llvm::executionAbiVersion,
        .relocation = static_cast<std::uint64_t>(machine->getRelocationModel()),
        .codeModel = static_cast<std::uint64_t>(machine->getCodeModel()),
        .codegenOptimization =
            static_cast<std::uint64_t>(machine->getOptLevel()),
        .codegenUnits = options.codegen.units,
        .partitioner = options.codegen.units == 1     ? "single"
                       : !options.codegen.incremental ? "llvm-name-hash-v1"
                       : options.codegen.atMost ? "llvm-incremental-v7"
                                                : "llvm-incremental-exact-v7",
        .debugInfo = options.debugInfo,
        .instrumentation =
            std::string(llvmInstrumentationModeName(options.instrumentation)),
    };
  } catch (const std::exception &failure) {
    error = failure.what();
    return std::nullopt;
  }
}

LlvmBackend::LlvmBackend(LlvmBackendOptions options) : options(options) {}

std::string_view LlvmBackend::name() const { return "llvm"; }

BackendArtifact LlvmBackend::generate(LoweredProgram program) {
  return generate(std::move(program), {});
}

BackendArtifact
LlvmBackend::generate(LoweredProgram program,
                      std::span<const GeneratedDebugOrigin> generatedOrigins) {
  if (options.codegen.units == 0 || options.codegen.units > maxLlvmCodegenUnits)
    throw BackendUnsupportedError(
        "LLVM code generation unit count is outside 1–256");
  if (!options.textualIr && options.codegen.units > 1) {
    if (program.programKind() != ProgramKind::Executable ||
        program.compiledNativeProducer() || program.embeddingPlan())
      throw BackendUnsupportedError(
          "multiple LLVM code generation units require a hosted executable");
    if (options.instrumentation != LlvmInstrumentationMode::None)
      throw BackendUnsupportedError(
          "instrumented LLVM builds require one code generation unit");
  }
  std::vector<LoweredProgramIssue> issues;
  std::optional<VerifiedLoweredProgram> verified =
      verifiedLoweredProgram(std::move(program), issues);
  if (!verified) {
    throw std::logic_error(
        "LLVM backend requires a verified lowered program: " +
        issues.front().detail);
  }

  if (!sameNativeTarget(verified->program().target(), TargetInfo::host())) {
    throw BackendUnsupportedError(
        "the LLVM backend foundation currently accepts only the host target");
  }

  // Admission, lowering and emission share one immutable program snapshot.
  const native_llvm::HierarchyStorageScope hierarchyStorage(
      verified->program().mir());
  auto admission = planLlvmAdmission(*verified, options);
  // Some legal operations are supported only in particular executable
  // contexts. Uncalled functions are optional native exports. Try a smaller
  // export closure, always under the ordinary complete admission policy.
  if (options.packageCode && options.packageCode->producer &&
      !admission.admitted()) {
    for (auto roots : {LlvmPackageRoots::StaticCalls, LlvmPackageRoots::None}) {
      options.packageCode->roots = roots;
      admission = planLlvmAdmission(*verified, options);
      if (admission.admitted())
        break;
    }
  }
  if (const auto *unsupported = admission.firstUnsupported()) {
    if (!unsupported->source.source.empty()) {
      throw BackendUnsupportedError(admission.limitation(),
                                    unsupported->source);
    }
    throw BackendUnsupportedError(admission.limitation());
  }

  native_llvm::Session session(*verified, options);
  if (auto *debug = session.debugInfo(); debug && !generatedOrigins.empty())
    debug->setGeneratedOrigins(generatedOrigins);
  {
    const PhaseTimeScope timing("llvm-lower");
    native_llvm::lowerScalarProgram(session, admission);
  }
  if (options.storageOnly)
    return {};
  auto artifact = session.emitObject();
  if (const auto &plan = verified->program().embeddingPlan()) {
    EmbeddingCompanion companion;
    companion.header =
        NativeHeaderBackend().generate(verified->program()).contents;
    companion.publicSymbols = {"gti_context_create_v1",
                               "gti_context_destroy_v1",
                               "gti_get_module_descriptor_v1"};
    for (const auto &selected : plan->exports)
      companion.publicSymbols.push_back(selected.symbol);
    artifact.embedding = std::move(companion);
  }
  return artifact;
}

} // namespace lang
