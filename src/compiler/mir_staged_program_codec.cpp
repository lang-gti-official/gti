#include "mir_staged_program_codec.h"
#include "mir_archive.h"

namespace lang::mir_detail {
using wire::Archive;
using wire::BadArchive;
constexpr std::string_view format = "GTI-STAGED-MIR-1\n";
template <class Program, class A>
void StagedProgramCodec::contents(Program &program, A &archive) {
  // Construction of the current HIR seals the snapshot, target and failure
  // table. Every remaining interpreter or verification input is in the wire
  // schema; adding a MIR field breaks this structured binding.
  auto &[foreignStorage, nativeObjectLayout, semanticSnapshot, valid,
         sourceDebugProfile, target, executionProfile, programKind,
         failureMetadata, embeddingPlan, programInitialization,
         hostedStartupPlan, hostedStartupBody, moduleBody, threadLocalStorage,
         payloadEnums, integralEnums, classes, noAmbientStorageImports,
         functions, nativeCallbacks, threadTasks, constructors, destructors,
         lambdas] = program;
  archive.fields(foreignStorage, nativeObjectLayout, valid, sourceDebugProfile,
                 executionProfile, programKind, embeddingPlan,
                 programInitialization, hostedStartupPlan, hostedStartupBody,
                 moduleBody, threadLocalStorage, payloadEnums, integralEnums,
                 classes, noAmbientStorageImports, functions, nativeCallbacks,
                 threadTasks, constructors, destructors, lambdas);
}

std::string StagedProgramCodec::encode(const MirProgram &program) {
  try {
    Archive<false> archive;
    archive.output.assign(format);
    archive.snapshot = program.semanticSnapshot();
    archive.placeSnapshot = program.module().placeDomain.snapshot;
    contents(program, archive);
    return std::move(archive.output);
  } catch (const BadArchive &) {
    return {};
  }
}
std::optional<MirProgram>
StagedProgramCodec::decode(std::string_view bytes, const HirProgram &hir,
                           const FailureMetadata &metadata,
                           const SemanticModel &model) {
  if (bytes.size() > wire::limit || !bytes.starts_with(format))
    return {};
  try {
    MirProgram program;
    Archive<true> archive;
    archive.model = &model;
    archive.snapshot = hir.analysisSeal().programSnapshot;
    archive.placeSnapshot = hir.module().placeDomain.snapshot;
    archive.input = bytes.substr(format.size());
    contents(program, archive);
    if (!archive.input.empty())
      return {};
    program.target_ = hir.analysisSeal().target;
    program.semanticSnapshot_ = archive.snapshot;
    program.failureMetadata_ = metadata;
    return program;
  } catch (const BadArchive &) {
    return {};
  }
}
} // namespace lang::mir_detail
