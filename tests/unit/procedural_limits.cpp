// The native engine's own limits, at their numbers, through the worker's
// request loop: an image entry that only asks for storage. The programs are
// in tests/project/macro_native_limits.
#include "../../src/driver/procedural_protocol.h"
#include "gti/frontend.h"
#include "gti/lexer.h"
#include "unit_test.h"
#include <cstring>
#include <fstream>
#include <set>
#if defined(__linux__)
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace lang;
using namespace lang::driver::worker;
namespace abi = lang::macro_abi;

std::uint32_t storage(std::uint64_t *p, abi::Storage operation,
                      std::uint64_t value, std::uint64_t type) {
  p[abi::ServiceSite] = 0;
  p[abi::First] = static_cast<std::uint64_t>(operation);
  p[abi::Second] = value;
  p[abi::Third] = type;
  p[abi::TextSize] = 0;
  p[abi::RootToken] = 0;
  return reinterpret_cast<abi::Service>(p[abi::Callback])(p, abi::SyntaxWords);
}

// Read by the entries, which take no other input.
std::uint64_t ownerBytes = 0, owners = 0, reached = 0;
std::set<std::uint64_t> addresses;

// `owners` objects alive together.
std::uint32_t together(std::uint64_t *p, std::uint64_t) {
  for (reached = 0; reached < owners; ++reached)
    if (auto status = storage(p, abi::Storage::AllocateOwner, 0, ownerBytes);
        status != abi::Success)
      return status;
  return abi::Failed;
}
// `owners` objects one after another, each written whole.
std::uint32_t inTurn(std::uint64_t *p, std::uint64_t) {
  for (reached = 0; reached < owners; ++reached) {
    if (auto status = storage(p, abi::Storage::AllocateOwner, 0, ownerBytes);
        status != abi::Success)
      return status;
    const auto at = p[abi::Answer];
    auto *bytes = reinterpret_cast<unsigned char *>(at);
    for (std::uint64_t i = 0; i < ownerBytes; i += 4096)
      if (bytes[i])
        return abi::Success; // not zeroed
    std::memset(bytes, 0xa5, ownerBytes);
    // No object's range holds an address of an earlier one.
    const auto next = addresses.lower_bound(at);
    if ((next != addresses.end() && *next < at + ownerBytes) ||
        (next != addresses.begin() && *std::prev(next) + ownerBytes > at))
      return abi::Success;
    addresses.insert(at);
    if (auto status = storage(p, abi::Storage::DestroyOwner, at, 0);
        status != abi::Success)
      return status;
  }
  return abi::Failed;
}
std::uint32_t exhaustsStack(std::uint64_t *p, std::uint64_t) {
  p[abi::StackBytes] = abi::stackExhausted | (abi::stackLimit + 16);
  return abi::Failed;
}
// Uses all that the counted frames may, and calls a service from there.
[[gnu::noinline]] std::uint32_t descend(std::uint64_t *p, std::uint64_t left) {
  volatile unsigned char frame[1 << 20];
  frame[0] = 1;
  if (left > sizeof frame)
    return descend(p, left - sizeof frame) + frame[0];
  return storage(p, abi::Storage::AllocateOwner, 0, 24) == abi::Success
             ? frame[0]
             : 0;
}
std::uint32_t usesStack(std::uint64_t *p, std::uint64_t) {
  reached = descend(p, abi::stackLimit);
  return abi::Failed;
}

GTI_UNIT_TEST_OWN_ENGINE(procedural_limits) {
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto stdlib = root / "stdlib";
  std::shared_ptr<const VerifiedMacroUnit> unit;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.onMacroUnit = [&](auto verified) { unit = std::move(verified); };
  auto result = Frontend(options).analyze(
      root / "tests/project/verified_macro_unit/main.gti", std::nullopt,
      {stdlib / "prelude.gti"}, {}, {stdlib});
  require(result.semanticValid && unit);
  SyntaxArena arena{
      1, 2, [] { return 3; }, {}, {}, {}, std::make_shared<SyntaxBudget>()};
  MirProceduralRequest request{.arena = arena};
  const std::string text = "{v}";
  Lexer lexer;
  auto tokens = lexer.scan(text, "app.gti");
  tokens.pop_back();
  request.input = arena.capture(captureSyntax(tokens, text));
  Inspection proof;
  (void)inspect(unit, request, 130, 2, proof);
  const auto &q = proof.request;

  // A limit is a reply with no result, reported as a host that could not run
  // the request, so it is never stored; the text names both numbers.
  const auto limited = [&](abi::Entry entry, std::string_view text) {
    const auto reply = execute(q, entry);
    require(reply.status == abi::Invalid && reply.edges.empty());
    const auto received = Response::decode(reply.encode("b"), "b");
    try {
      requireServedHost(received);
    } catch (const lang::driver::ProceduralHostUnavailable &e) {
      require(std::string_view(e.what()) == text);
      return;
    }
    throw std::logic_error("native limit not reported");
  };
  const auto completes = [&](abi::Entry entry) {
    const auto reply = execute(q, entry);
    require(reply.status == abi::Failed && reply.error.empty() &&
            reached == owners);
  };
  // 128 objects of just under 8 MiB fit together, a 129th does not.
  ownerBytes = abi::objectLimit - 8;
  owners = 128;
  completes(together);
  owners = 129;
  limited(together, "its live objects and pointers need 1082129400 bytes; the "
                    "native engine allows at most 1073741824");
  require(reached == 128);
  // A released object no longer counts, and no later one has its address.
  for (const std::uint64_t bytes :
       {std::uint64_t{24}, std::uint64_t{65528}, std::uint64_t{65536},
        std::uint64_t{abi::objectLimit - 8}}) {
    ownerBytes = bytes;
    owners = 130;
    addresses.clear();
    completes(inTurn);
    require(addresses.size() == owners);
  }
  // Every allocation a request may make, each a mapping of its own: far fewer
  // than Linux allows a process (65,530 by default).
  require(MirConstantLimits{}.allocations == 1024);
  auto many = q;
  many.input.steps = 5000;
  ownerBytes = 65536;
  owners = 1024;
  for (const auto entry : {together, inTurn}) {
    addresses.clear();
    const auto reply = execute(many, entry);
    require(reply.status == abi::Failed && reply.error.empty() &&
            reached == owners);
  }
  // One object of the limit never reaches the worker.
  ownerBytes = abi::objectLimit;
  const auto refused = execute(q, together);
  require(refused.status == abi::Invalid &&
          refused.error.starts_with(invalidHostResponse));

  limited(exhaustsStack, "its nested calls need 1073741840 bytes of stack; the "
                         "native engine allows at most 1073741824");
  reached = 0;
  const auto deep = execute(q, usesStack);
  require(deep.status == abi::Failed && deep.error.empty() && reached == 1024);

#if defined(__linux__)
  // Memory the system refuses below the limits (macOS has no such setting) is
  // a failure of the host: the service fails and nothing goes on.
  const auto refusing = [&](std::uint64_t room, std::string_view text) {
    const auto child = fork();
    if (!child) {
      std::uint64_t pages = 0;
      std::ifstream("/proc/self/statm") >> pages;
      const rlim_t most = pages * sysconf(_SC_PAGESIZE) + room;
      const rlimit limit{most, most};
      try {
        require(!setrlimit(RLIMIT_AS, &limit));
        ownerBytes = abi::objectLimit - 8;
        owners = 128;
        reached = 0;
        limited(together, text);
        _exit(reached < 128 ? 0 : 1);
      } catch (...) {
        _exit(2);
      }
    }
    int status = 0;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
            WEXITSTATUS(status) == 0);
  };
  refusing(std::uint64_t{100} << 20, "the system refused its native stack");
  refusing(
      std::uint64_t{1500} << 20,
      "the system refused 8388608 bytes of memory for the macro's objects");
#endif
  return 0;
}
} // namespace
