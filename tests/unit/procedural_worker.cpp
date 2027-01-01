// Mutate the real worker's reply before publication into a fresh caller.
#include "../../src/driver/procedural_protocol.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "unit_test.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace lang;
using namespace lang::driver::worker;
namespace abi = lang::macro_abi;
// An image entry that sends one storage request (Storage::Resolve and its
// kin) for a null pointer with the given access word, and answers the
// host's status.
template <abi::Storage Operation, std::uint64_t Access>
std::uint32_t storageRequest(std::uint64_t *p, std::uint64_t) {
  auto service = reinterpret_cast<abi::Service>(p[abi::Callback]);
  p[abi::ServiceSite] = 0;
  p[abi::First] = static_cast<std::uint64_t>(Operation);
  p[abi::Second] = 0;
  p[abi::Third] = 0;
  p[abi::TextSize] = Access;
  return service(p, abi::SyntaxWords);
}

// Allocates an 8-byte region, types it with the given element, and
// constructs into its first slot. A slot of an opaque element (a type
// constant execution cannot hold) is never filled: the host refuses it.
template <std::uint64_t Element>
std::uint32_t fillRegion(std::uint64_t *p, std::uint64_t) {
  auto service = reinterpret_cast<abi::Service>(p[abi::Callback]);
  const auto call = [&](abi::Storage operation, std::uint64_t value,
                        std::uint64_t type, std::uint64_t aux) {
    p[abi::ServiceSite] = 0;
    p[abi::First] = static_cast<std::uint64_t>(operation);
    p[abi::Second] = value;
    p[abi::Third] = type;
    p[abi::TextSize] = aux;
    p[abi::RootToken] = 0;
    return service(p, abi::SyntaxWords);
  };
  if (auto status = call(abi::Storage::Allocate, 8, 8, 0);
      status != abi::Success)
    return status;
  if (auto status = call(abi::Storage::Type, p[abi::Answer], Element,
                         8 | std::uint64_t{8} << 32);
      status != abi::Success)
    return status;
  return call(abi::Storage::Construct, p[abi::Answer], Element, 7);
}

template <class F> void refuses(F operation) {
  try {
    operation();
  } catch (const std::runtime_error &) {
    return;
  }
  throw std::runtime_error("unexpected worker admission");
}

struct Caller {
  std::shared_ptr<SyntaxBudget> budget = std::make_shared<SyntaxBudget>();
  SyntaxArena arena{1, 2, []() {return 3; }, {}, {}, {}, budget};
  MirProceduralRequest request{.arena = arena};
  Caller() {
    Lexer lexer;
    std::string text = "{v}";
    auto tokens = lexer.scan(text, "app.gti");
    require(!lexer.hadError());
    tokens.pop_back();
    request.input = arena.capture(captureSyntax(tokens, text));
  }
};

// Forms an address through a loan whose referent the host never saw: no
// capture, owner, holder or region slot, and no binding token.
std::uint32_t unrootedLoanAddress(std::uint64_t *p, std::uint64_t) {
  static int referent = 0;
  p[abi::ServiceSite] = 0;
  p[abi::First] = static_cast<std::uint64_t>(abi::Storage::Local);
  p[abi::Second] = reinterpret_cast<std::uintptr_t>(&referent);
  p[abi::Third] = (std::uint64_t{sizeof referent} << 32) |
                  static_cast<std::uint64_t>(SemanticType::Int32);
  p[abi::TextSize] = 0;
  p[abi::RootToken] = abi::rootBorrowed;
  p[abi::Steps] = 1;
  auto service = reinterpret_cast<abi::Service>(p[abi::Callback]);
  return service(p, abi::SyntaxWords);
}

GTI_UNIT_TEST_OWN_ENGINE(procedural_worker) {
  auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  auto stdlib = root / "stdlib";
  std::shared_ptr<const VerifiedMacroUnit> unit;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  auto target = parseTargetTriple(TargetInfo::host().os == "macos"
                                      ? "x86_64-unknown-linux-gnu"
                                      : "arm64-apple-macos");
  require(target.has_value());
  options.target = *target;
  options.onMacroUnit = [&](auto verified) { unit = std::move(verified); };
  auto result = Frontend(options).analyze(
      root / "tests/project/verified_macro_unit/main.gti", std::nullopt,
      {stdlib / "prelude.gti"}, {}, {stdlib});
  require(result.semanticValid && unit && unit->hostTarget().os != target->os);
  const auto plan = ProceduralLowering::macro(unit);
  Caller caller;
  Inspection proof;
  auto expansion = inspect(unit, caller.request, 130, 2, proof);
  require(expansion.expression && expansion.execution.steps == 130 &&
          expansion.expression->syntax->text == "v" &&
          expansion.expression->syntax->tokens.at(0).expansion == 2);
  require(proof.ir.find("call i1 @gti.helper.2(") != std::string::npos &&
          proof.ir.find("llvm.smul.with.overflow.i32") != std::string::npos &&
          proof.ir.find(plan.symbol()) != std::string::npos &&
          proof.ir.find("main(") == std::string::npos);
  // Every local keeps its own stack slot: the host's root lookup by address
  // relies on a dead local never sharing a slot with a live one.
  require(proof.ir.find("llvm.lifetime.") == std::string::npos);
  const auto &q = proof.request;
  const auto &out = proof.response;
  require(out.peakDepth == 2 && !expansion.callHeadroom);
  require(out.edges.size() == 4 && out.packet[abi::Invocations] == 1);
  const auto bytes = q.encode(), binding = digest(bytes),
             reply = out.encode(binding);
  if (argc > 1) {
    std::filesystem::path dir(argv[1]);
    std::filesystem::create_directories(dir);
    auto save = [&](const char *name, const std::string &data) {
      std::ofstream stream(dir / name, std::ios::binary);
      stream << data;
      require(stream.good());
    };
    save("choose.ll", proof.ir);
    save("choose.o", proof.object);
    save(plan.host().os == "macos" ? "choose.dylib" : "choose.so",
         proof.library);
    save("request.bin", bytes);
    save("response.bin", reply);
    std::cout << q.symbol << " " << q.image << " " << binding
              << " steps=" << out.packet[abi::Steps] << "\n";
  }
  require(digest(proof.library) == q.image);
  refuses([&] { verifyImage(proof.library, plan.symbol() + "_other"); });
  refuses([&] { verifyImage(proof.library.substr(0, 7), plan.symbol()); });
  // The real link product, changed where the loader would read it.
  const auto word = [&](const std::string &b, std::size_t at) {
    std::uint32_t v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
  };
  if (plan.host().os == "macos") {
    bool fixups = false;
    for (std::size_t at = 32, n = 0; n < word(proof.library, 16); ++n) {
      if (word(proof.library, at) == 0x80000034) { // LC_DYLD_CHAINED_FIXUPS
        auto imports = proof.library;
        ++imports[word(imports, at + 8) + 16]; // imports_count
        refuses([&] { verifyImage(imports, plan.symbol()); });
        fixups = true;
      }
      at += word(proof.library, at + 4);
    }
    require(fixups);
  } else {
    std::uint64_t phoff, dynamic = 0;
    std::memcpy(&phoff, proof.library.data() + 32, 8);
    for (std::size_t i = 0; i < std::uint8_t(proof.library[56]); ++i)
      if (word(proof.library, phoff + i * 56) == 2) // PT_DYNAMIC
        std::memcpy(&dynamic, proof.library.data() + phoff + i * 56 + 8, 8);
    require(dynamic != 0);
    auto needed = proof.library;
    needed[dynamic] = 1; // DT_NEEDED in place of the first tag
    refuses([&] { verifyImage(needed, plan.symbol()); });
  }
  for (auto i : {0u, 8u}) {
    auto bad = bytes;
    bad[i] ^= 1;
    refuses([&] { Request::decode(bad); });
  }
  auto unauthorized = q;
  unauthorized.sites.front().kind = IntrinsicKind::None;
  refuses([&] { Request::decode(unauthorized.encode()); });
  unauthorized = q;
  unauthorized.sites.front().arity++;
  refuses([&] { Request::decode(unauthorized.encode()); });
  unauthorized = q;
  unauthorized.sites.front().kind = IntrinsicKind::Panic;
  unauthorized.sites.front().arity = 3;
  refuses([&] { Request::decode(unauthorized.encode()); });
  unauthorized = q;
  unauthorized.sites.front().kind = IntrinsicKind::AllocateUniqueOwner;
  refuses([&] { Request::decode(unauthorized.encode()); });
  unauthorized = q;
  unauthorized.sites.push_back(q.sites.front());
  refuses([&] { Request::decode(unauthorized.encode()); });
  refuses([&] { Request::decode(bytes.substr(0, bytes.size() - 1)); });
  refuses([&] { Response::decode(reply, digest(bytes + "obsolete")); });
  for (size_t n = 0; n < reply.size(); ++n)
    refuses([&] {
      Response::decode(std::string_view(reply).substr(0, n), binding);
    });
  refuses([&] { Response::decode(reply + "x", binding); });
  auto bad = reply;
  bad[0] ^= 1;
  refuses([&] { Response::decode(bad, binding); });
  // Observation count follows the version, length-prefixed binding, status,
  // scalar words, request identity, generation and call count (no frames).
  bad = reply;
  bad.at(8 + 8 + binding.size() + 8 + 8 * abi::Trace + 24) = 1;
  refuses([&] { Response::decode(bad, binding); });

  Caller clean;
  const auto unchanged = [&] {
    const auto &b = q.input.storage;
    require(clean.budget->nodes == b.nodes && clean.budget->bytes == b.bytes &&
            clean.budget->tokens == b.tokens);
  };
  // The wire version and a self-consistent archive are insufficient.
  // Recheck the verified producer's authority over service sites and text.
  for (auto change : {0, 1, 2}) {
    auto altered = q;
    if (!change)
      altered.grammar = SyntaxCategory::Source;
    if (change == 1)
      altered.literals.push_back("injected");
    if (change == 2)
      ++altered.sites.front().instruction;
    refuses([&] { validate(plan, clean.request, altered, out); });
    unchanged();
  }
  auto reject = [&](auto change) {
    auto altered = out;
    change(altered);
    refuses([&] {
      validate(plan, clean.request, q,
               Response::decode(altered.encode(binding), binding));
    });
    unchanged();
  };
  for (auto index :
       {unsigned(abi::Input), unsigned(abi::Version), unsigned(abi::StepLimit),
        unsigned(abi::DepthLimit), unsigned(abi::Owner), unsigned(abi::Site),
        unsigned(abi::RequestIdentity), unsigned(abi::Generation),
        unsigned(abi::Invocations), unsigned(abi::NativeLayout)})
    reject([&](auto &x) { x.packet[index]++; });
  reject([](auto &x) { x.packet[abi::Steps]++; });
  reject([](auto &x) { x.peakDepth = 0; });
  reject([](auto &x) { x.peakDepth = x.packet[abi::DepthLimit] + 1; });
  reject([](auto &x) { x.packet[abi::Depth] = x.packet[abi::DepthLimit] + 1; });
  reject([](auto &x) { x.packet.pop_back(); });
  reject([](auto &x) { x.packet.resize(abi::SyntaxWords - 1); });
  reject([](auto &x) { x.packet[abi::Result] = x.packet[abi::Input]; });
  reject([](auto &x) { x.packet[abi::Result] ^= 1ull << 24; });
  reject([](auto &x) { x.packet[abi::Result] ^= 1ull << 20; });
  reject([](auto &x) { x.packet[abi::Result] |= 0xfffff; });
  reject([](auto &x) { x.edges.back().first = x.edges.back().answer; });
  reject([](auto &x) { x.edges.front().first ^= 1ull << 24; });
  reject([](auto &x) { x.edges.front().first ^= 1ull << 20; });
  reject([](auto &x) { x.edges.front().before = UINT64_MAX; });
  reject([](auto &x) { x.edges.front().after++; });
  reject([](auto &x) { x.edges.front().bytes = "unbound"; });
  reject([](auto &x) { x.edges.front().site = 0; });
  reject([](auto &x) { x.edges.front().answer++; });
  reject([](auto &x) { x.storage.nodes++; });
  reject([](auto &x) { x.storage.tokens++; });
  reject([](auto &x) { x.storage.bytes++; });
  reject([](auto &x) { x.error = "injected"; });
  reject([](auto &x) {
    x.status = abi::Failed;
    x.packet[abi::Result] = 0;
    x.packet[abi::Failure] = 1;
  });
  clean.request.cancelled = []() { return true; };
  refuses([&] { validate(plan, clean.request, q, out); });
  unchanged();
  clean.request.cancelled = {};
  Caller stale;
  stale.arena.reset();
  refuses([&] { validate(plan, stale.request, q, out); });
  auto restored =
      validate(plan, clean.request, q, Response::decode(reply, binding));
  require(restored.expression && restored.expression->syntax->text == "v");
  // A host check that fails while serving the image answers the compiler
  // with the failed check through the protocol; the worker does not exit.
  const auto served = [&](abi::Entry entry, std::string_view check) {
    auto reply = execute(q, entry);
    require(reply.status == abi::Invalid && reply.edges.empty() &&
            reply.error.starts_with(invalidHostResponse) &&
            reply.error.find(check) != std::string::npos);
    auto echoed = Response::decode(reply.encode(binding), binding);
    require(echoed.error == reply.error);
    try {
      requireServedHost(echoed);
      throw std::logic_error("unreported procedural host failure");
    } catch (const std::runtime_error &e) {
      require(std::string_view(e.what()) == reply.error);
    }
    Caller fresh;
    refuses([&] { validate(plan, fresh.request, q, echoed); });
    const auto &b = q.input.storage;
    require(fresh.budget->nodes == b.nodes && fresh.budget->bytes == b.bytes &&
            fresh.budget->tokens == b.tokens);
  };
  // A service request under the wrong wire version fails the host's
  // packet check, which the message names by its source position.
  served(
      [](std::uint64_t *p, std::uint64_t) -> std::uint32_t {
        auto service = reinterpret_cast<abi::Service>(p[abi::Callback]);
        ++p[abi::Version];
        auto status = service(p, abi::SyntaxWords);
        --p[abi::Version];
        return status;
      },
      "invalid procedural worker contract (driver/procedural_protocol.cpp:");
  served(
      [](std::uint64_t *p, std::uint64_t) -> std::uint32_t {
        auto service = reinterpret_cast<abi::Service>(p[abi::Callback]);
        return service(p, abi::SyntaxWords - 1);
      },
      "named another packet");
  served(
      [](std::uint64_t *p, std::uint64_t) -> std::uint32_t {
        p[abi::Scratch] = 1;
        return abi::Success;
      },
      "scratch word");
  // A resolve's access size goes alone, or for a cleanup also beside bit 0
  // (1 | size << 1, the replaced object's extent after its path was
  // charged); a plain or writing resolve with a charged path carries none.
  // The host refuses that word before it inspects the pointer, which a
  // null pointer otherwise fails with an ordinary failure.
  constexpr std::uint64_t charged = 1 | std::uint64_t{8} << 1;
  served(storageRequest<abi::Storage::Resolve, charged>,
         "invalid procedural worker contract (driver/procedural_protocol.cpp:");
  served(storageRequest<abi::Storage::ResolveWrite, charged>,
         "invalid procedural worker contract (driver/procedural_protocol.cpp:");
  for (const auto entry :
       {storageRequest<abi::Storage::ResolveCleanup, charged>,
        storageRequest<abi::Storage::ResolveCleanup, (std::uint64_t{8} << 1)>,
        storageRequest<abi::Storage::Resolve, (std::uint64_t{8} << 1)>}) {
    auto reply = execute(q, entry);
    require(reply.status == abi::Failed && reply.error.empty());
  }
  // Forming the referent itself (resolveFormingWhole) goes only with bit 0
  // and resolveForming: never with a designation or a member count, and
  // without forming the bit is a size beside bit 0.
  constexpr std::uint64_t whole =
      1 | abi::resolveForming | abi::resolveFormingWhole;
  served(storageRequest<abi::Storage::Resolve, whole | abi::resolveDesignator>,
         "invalid procedural worker contract (driver/procedural_protocol.cpp:");
  served(storageRequest<abi::Storage::Resolve, whole | std::uint64_t{1} << 32>,
         "invalid procedural worker contract (driver/procedural_protocol.cpp:");
  served(storageRequest<abi::Storage::Resolve, 1 | abi::resolveFormingWhole>,
         "invalid procedural worker contract (driver/procedural_protocol.cpp:");
  served(storageRequest<abi::Storage::ResolveWrite, whole>,
         "invalid procedural worker contract (driver/procedural_protocol.cpp:");
  {
    auto reply = execute(q, storageRequest<abi::Storage::Resolve, whole>);
    require(reply.status == abi::Failed && reply.error.empty());
  }
  // An opaque element's slot is never filled; an ordinary one is.
  served(fillRegion<abi::opaqueTag>,
         "invalid procedural worker contract (driver/procedural_protocol.cpp:");
  {
    auto reply =
        execute(q, fillRegion<static_cast<std::uint64_t>(SemanticType::Int64)>);
    require(reply.error.find("invalid procedural worker contract") ==
            std::string::npos);
  }
  // A worker exchange past its deadline is a host that could not run the
  // request, never a refusal by the image.
  {
    Caller late;
    Inspection hurried;
    hurried.deadline = std::chrono::nanoseconds(0);
    try {
      (void)inspect(unit, late.request, 130, 2, hurried);
      throw std::logic_error("worker deadline not reported");
    } catch (const lang::driver::ProceduralHostUnavailable &e) {
      require(std::string_view(e.what()) == "procedural worker timed out");
    }
  }
  // How a worker ended, from real wait statuses. Only a kill from outside
  // (or the worker's own deadline) is host unavailability; a signal the
  // image raises itself stays a termination naming it.
  const auto ended = [](auto child, bool killFromOutside = false) {
    const pid_t pid = fork();
    require(pid >= 0);
    if (pid == 0)
      child();
    if (killFromOutside)
      require(!kill(pid, SIGKILL));
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
      require(errno == EINTR);
    return status;
  };
  const auto classify = [](int status) -> std::pair<int, std::string> {
    try {
      requireWorkerExit(status);
      return {0, ""};
    } catch (const lang::driver::ProceduralHostUnavailable &e) {
      return {1, e.what()};
    } catch (const std::runtime_error &e) {
      return {2, e.what()};
    }
  };
  require(classify(ended([] { _exit(0); })).first == 0);
  require(
      classify(ended([] { _exit(1); })) ==
      std::pair<int, std::string>(
          2, "procedural worker terminated during request (exit status 1)"));
  require(classify(ended([] { _exit(3); })) ==
          std::pair<int, std::string>(1, "procedural worker timed out"));
  require(classify(ended([] {
            ::signal(SIGSEGV, SIG_DFL);
            ::raise(SIGSEGV);
            _exit(0);
          })) ==
          std::pair<int, std::string>(
              2, "procedural worker terminated by signal " +
                     std::to_string(SIGSEGV) + " (SIGSEGV)"));
  require(classify(ended(
              [] {
                for (;;)
                  ::pause();
              },
              true)) ==
          std::pair<int, std::string>(1, "procedural worker killed by signal " +
                                             std::to_string(SIGKILL) +
                                             " (SIGKILL)"));
  // Only a served host failure is reported as one: a reply that claims
  // Invalid without naming a host check is a broken contract.
  auto forged = out;
  forged.status = abi::Invalid;
  forged.edges.clear();
  forged.error = "injected";
  try {
    requireServedHost(Response::decode(forged.encode(binding), binding));
    throw std::logic_error("unchecked procedural host failure");
  } catch (const std::runtime_error &e) {
    require(std::string_view(e.what()).starts_with(
        "invalid procedural worker contract"));
  }
  Caller limit;
  Inspection failure;
  auto stopped = inspect(unit, limit.request, 129, 2, failure);
  require(!stopped.expression &&
          stopped.execution.exhaustedLimit == &CompileLimits::constexprSteps &&
          stopped.execution.steps == 130 && failure.request.id != q.id);
  Caller next;
  refuses([&] { validate(plan, next.request, failure.request, out); });
  auto corrupt = failure.response;
  corrupt.packet[abi::Instruction] = UINT64_MAX;
  refuses([&] { validate(plan, next.request, failure.request, corrupt); });
  auto ok = inspect(unit, next.request, 130, 2, proof);
  require(ok.expression && ok.execution.steps == 130);
  // The rejected signature is present in the verified source but does
  // not acquire a host body, symbol or call.
  unit.reset();
  auto conditional = Frontend(options).analyze(
      root / "tests/project/procedural_depth/conditional.gti", std::nullopt,
      {stdlib / "prelude.gti"}, {}, {stdlib});
  require(conditional.semanticValid && unit);
  auto conditionalPlan = ProceduralLowering::macro(unit);
  require(conditionalPlan.bodies().size() == 2 &&
          unit->program().functionInstances().size() == 3);
  Caller untaken;
  Inspection conditionalProof;
  auto selected = inspect(unit, untaken.request, 100, 8, conditionalProof);
  require(selected.expression && selected.expression->syntax->text == "v" &&
          conditionalProof.ir.find("forbidden") == std::string::npos &&
          conditionalProof.ir.find("@gti.helper.3(") == std::string::npos);
  // A separate producer issues snapshot queries.
  auto source = root / "tests/project/procedural_inputs/main.gti";
  unit.reset();
  auto analyzed = Frontend(options).analyze(
      source, std::nullopt, {stdlib / "prelude.gti"}, {}, {stdlib});
  require(analyzed.semanticValid && unit);
  auto inputPlan = ProceduralLowering::macro(unit);
  MacroInputSnapshot snapshot(nullptr, 0);
  auto pkg = snapshot.packageFor(source);
  MacroInputAccess inputs{&snapshot, pkg, pkg, {}};
  Caller invocation;
  invocation.request.inputs = &inputs;
  Inspection roots;
  auto chosen = inspect(unit, invocation.request, 100, 8, roots);
  require(chosen.expression && chosen.expression->syntax->text == "v" &&
          roots.queries.size() == 2 && roots.response.receipt.size() == 64);
  Caller retry;
  retry.request.inputs = &inputs;
  bool cancelled = false;
  retry.request.cancelled = [&]() { return cancelled; };
  auto &queries = roots.queries;
  for (int mode = 0; mode < 7; ++mode) {
    InputBroker attempt(inputPlan, retry.request, roots.request);
    auto out = roots.response;
    auto initial = *retry.budget;
    refuses([&] {
      if (mode == 0)
        attempt.answer(queries.back());
      if (mode == 1)
        attempt.answer(queries.front().substr(1));
      attempt.answer(queries.front());
      if (mode == 2)
        attempt.answer(queries.front());
      attempt.answer(queries.back());
      if (mode == 3)
        out.receipt[1] ^= 1;
      if (mode == 4)
        ++out.observations;
      if (mode == 5)
        ++out.edges.front().answer;
      if (mode == 6)
        cancelled = true;
      attempt.finish(out);
    });
    cancelled = false;
    require(retry.budget->nodes == initial.nodes &&
            retry.budget->bytes == initial.bytes &&
            retry.budget->tokens == initial.tokens &&
            inputs.observations.empty());
    refuses([&] { attempt.finish(roots.response); });
  }
  InputBroker recovered(inputPlan, retry.request, roots.request);
  for (const auto &query : queries)
    recovered.answer(query);
  std::string evidence;
  auto done = recovered.finish(roots.response, &evidence);
  require(evidence.size() == 128);
  Caller replay;
  replay.request.inputs = &inputs;
  replay.request.cancelled = [&]() { return cancelled; };
  auto initial = *replay.budget;
  auto cached = roots.response;
  cached.receipt = digest(evidence);
  InputBroker interrupted(inputPlan, replay.request, roots.request);
  require(interrupted.prepareReplay(cached, evidence));
  cancelled = true;
  refuses([&] { interrupted.finish(cached); });
  cancelled = false;
  InputBroker changed(inputPlan, replay.request, roots.request);
  evidence.back() ^= 1;
  cached.receipt = digest(evidence);
  require(!changed.prepareReplay(cached, evidence));
  refuses([&] { changed.finish(cached); });
  require(replay.budget->nodes == initial.nodes &&
          replay.budget->bytes == initial.bytes &&
          replay.budget->tokens == initial.tokens);
  require(done.expression && done.expression->syntax->text == "v");

  // Abandoned reads keep the immutable snapshot without publishing build
  // observations. A later cache hit must still publish both kinds.
  std::set<MacroHostInput> pending;
  auto file = snapshot.read(*pkg, "main.gti", &pending);
  auto missing = snapshot.read(*pkg, "absent.txt", &pending);
  require(file.contents && missing.status == MacroFileRead::Status::Absent &&
          snapshot.hostInputs().empty() && pending.size() == 2);
  pending.clear();
  require(snapshot.read(*pkg, "main.gti", &pending).contents == file.contents);
  require(snapshot.read(*pkg, "absent.txt", &pending).status == missing.status);
  snapshot.commit(std::move(pending));
  require(snapshot.hostInputs().size() == 2);
  // An address through a loan the host cannot root is a compiler defect:
  // the host names it UnrootedAddress, which the decoder refuses as an
  // internal error, never reads as a macro's unsupported construct.
  auto unrooted = execute(q, &unrootedLoanAddress);
  require(unrooted.status == abi::Failed &&
          unrooted.packet[abi::Failure] ==
              static_cast<std::uint64_t>(
                  ConstantEvaluationFailure::UnsupportedExpression) &&
          unrooted.packet[abi::Detail] == abi::UnrootedAddress);

  // A failed host check or an unavailable host is a hard error of the
  // request: analysis neither retries the macro in the interpreter nor in
  // the AST driver. (Without a forced executor no native host runs.)
  static unsigned executed = 0;
  static bool unavailable = false;
  // Installable once per process: this case runs last in its own process.
  installProceduralExecutor([](std::shared_ptr<const VerifiedMacroUnit>,
                               MirProceduralRequest &, size_t, size_t,
                               std::uint64_t, bool *) {
    ++executed;
    MirProceduralEvaluation failed;
    failed.execution.failure = ConstantEvaluationFailure::UnsupportedExpression;
    if (unavailable) {
      failed.hostUnavailable = "procedural worker timed out";
      failed.execution.detail = "procedural worker timed out";
    } else {
      failed.hostFailed = true;
      failed.execution.detail = "invalid procedural host response: witness";
    }
    return failed;
  });
  for (bool hostDown : {false, true}) {
    executed = 0;
    unavailable = hostDown;
    auto refused = Frontend(options).analyze(
        root / "tests/project/verified_macro_unit/main.gti", std::nullopt,
        {stdlib / "prelude.gti"}, {}, {stdlib});
    const auto expected =
        std::string("The native macro engine could not run "
                    "procedural macro 'choose': ") +
        (hostDown ? "procedural worker timed out"
                  : "invalid procedural host response: witness");
    require(!refused.semanticValid && executed >= 1 &&
            std::ranges::any_of(refused.diagnostics, [&](const auto &d) {
              return d.message.find(expected) != std::string::npos;
            }));
  }
  return 0;
}
} // namespace
