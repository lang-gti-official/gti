#pragma once

#include "build_source_identity.h"
#include "file_digest.h"
#include "gti/llvm_backend.h"
#include "procedural_library.h"
#include "procedural_protocol.h"

namespace lang::driver::worker {

// Identifies the compiler, its embedded worker services and the linker. Only
// the executable contents matter, not the path by which this process was
// launched.
struct LibraryEnvironment {
  LlvmBackendIdentity backend;
  FileDigest image;
  std::string linker;
  Word wire = protocol;
  Word entry = macro_abi::syntaxVersion;
};

inline std::optional<LibraryEnvironment> currentLibraryEnvironment() {
  std::string error;
  // Mirror Session(const ProceduralLowering&), including default host options.
  auto backend = queryLlvmBackendIdentity(TargetInfo::host(), {}, error);
  if (!backend)
    return std::nullopt;
  // This identity can eventually select executable code. Do not accept a
  // persistent build memo in place of reading the compiler image, nor the
  // bytes of another compiler that took its path since this one started.
  auto image = digestRunningImage(backend->compilerExecutable, error);
  if (!image)
    return std::nullopt;
  const auto &linker = proceduralLinker();
  if (!linker)
    return std::nullopt;
  return LibraryEnvironment{std::move(*backend), std::move(*image),
                            linker->identity};
}

// A lookup key for an already verified producer, never authority to load an
// image. No request, arena, observation, or per-invocation limit is an input.
inline std::optional<std::string>
libraryIdentity(const ProceduralLowering &plan, const LibraryEnvironment &env) {
  const auto &[schema, llvm, path, triple, layout, cpu, tune, features, abi,
               relocation, model, optimization, units, partitioner, debug,
               instrumentation] = env.backend;
  if (!plan.isMacro() || plan.host() != TargetInfo::host() || schema.empty() ||
      llvm.empty() || triple.empty() || layout.empty() || partitioner.empty() ||
      instrumentation.empty() || env.linker.empty() || !units ||
      !env.image.size || env.image.hash.size() != 64 ||
      env.image.hash.find_first_not_of("0123456789abcdef") != std::string::npos)
    return std::nullopt;

  detail::IdentityBuilder key;
  key.add("format", "gti-procedural-library-v1");
  key.add("profile", VerifiedMacroUnit::profile);
  key.add("entry", plan.symbol());
  key.add("grammar", static_cast<Word>(plan.unit().grammar()));
  key.add("syntax-abi", env.entry);
  key.add("wire", env.wire);
  key.add("compiler", env.image.hash);
  key.add("compiler-size", env.image.size);
  key.add("linker", env.linker);
  key.add("backend", schema);
  key.add("llvm", llvm);
  key.add("host", triple);
  key.add("layout", layout);
  key.add("cpu", cpu);
  key.add("tune", tune);
  key.add("features", features);
  key.add("abi", abi);
  key.add("relocation", relocation);
  key.add("model", model);
  key.add("optimization", optimization);
  key.add("units", units);
  key.add("partitioner", partitioner);
  key.add("debug", debug);
  key.add("instrumentation", instrumentation);

  // The entry symbol includes the sealed MIR producer digest. Include the
  // derived tables in their actual dispatch order as well. Service numbers
  // and literal indices are interpreted by a different process.
  key.add("services", plan.services().size());
  for (const auto &[id, kind, arity, owner, block, instruction] :
       plan.services()) {
    key.add("site", id);
    key.add("kind", static_cast<Word>(kind));
    key.add("arity", arity);
    key.add("owner", owner);
    key.add("block", block);
    key.add("instruction", instruction);
  }
  key.add("literals", plan.literals().size());
  for (const auto &text : plan.literals())
    key.add("literal", text);
  return key.finish();
}

// The resident image table's key, within one compiler process only. Every
// library-key input that is not read from the plan (compiler and linker
// identity, backend and code generation settings, the charge trace) is
// fixed for the life of a process, so the plan's own inputs identify an image
// there; it costs no digest of the compiler executable. Never stored and never
// compared across processes. Compare mode checks it against a fresh emission.
inline std::string residentIdentity(const ProceduralLowering &plan) {
  detail::IdentityBuilder key;
  key.add("format", "gti-procedural-resident-v1");
  key.add("profile", VerifiedMacroUnit::profile);
  key.add("entry", plan.symbol());
  key.add("grammar", static_cast<Word>(plan.unit().grammar()));
  key.add("host",
          plan.host().arch + "-" + plan.host().vendor + "-" + plan.host().os);
  key.add("services", plan.services().size());
  for (const auto &[id, kind, arity, owner, block, instruction] :
       plan.services()) {
    key.add("site", id);
    key.add("kind", static_cast<Word>(kind));
    key.add("arity", arity);
    key.add("owner", owner);
    key.add("block", block);
    key.add("instruction", instruction);
  }
  key.add("literals", plan.literals().size());
  for (const auto &text : plan.literals())
    key.add("literal", text);
  return key.finish();
}

inline const std::optional<LibraryEnvironment> &cachedLibraryEnvironment() {
  static const auto environment = currentLibraryEnvironment();
  return environment;
}

inline std::optional<std::string>
libraryIdentity(const ProceduralLowering &plan) {
  const auto &environment = cachedLibraryEnvironment();
  return environment ? libraryIdentity(plan, *environment) : std::nullopt;
}
} // namespace lang::driver::worker
