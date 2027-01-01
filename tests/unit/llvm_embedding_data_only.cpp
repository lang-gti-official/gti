// A scalar library without executable initialization has no module body.
// Context creation must not turn that absent body into an unresolved call.
#include "../lowered_program_test_support.h"
#include "gti/llvm_embedding.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(llvm_embedding_data_only) {
  lang::ProgramRequest request{.kind = lang::ProgramKind::Library};
  request.exports.push_back({.function = "echo", .symbol = "scalar_echo"});
  const auto frontend =
      lang::Frontend({.program = request})
          .analyze("scalar.gti", "uint64_t echo(uint64_t n) { return n; }");
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  auto lowered = gti_test::lowerOptimizedProgram(frontend);
  const auto *init = lowered.findBody({lang::MirBodyKind::Module, 0});
  if (!init || init->role != lang::LoweredBodyRole::DataOnly)
    return 1;
  const auto artifacts = lang::generateLlvmEmbedding(std::move(lowered));
  return artifacts.object.singleObject().empty() ||
         artifacts.header.contents.find("scalar_echo") == std::string::npos;
}
