#include "execute.h"
#include "lsp.h"
#include "project.h"
#include "snapshot.h"

#include "../unit/region_choice.h"
#include "gti/compile_limits.h"
#include "gti/driver/build.h"
#include "gti/driver/compilation.h"
#include "gti/driver/compiled_scalar_library.h"
#include "gti/driver/native_toolchain.h"
#include "gti/driver/project.h"
#include "gti/driver/project_facts.h"
#include "gti/formatter.h"
#include "gti/frontend.h"
#include "gti/frontend_cache.h"
#include "gti/lexer.h"
#include "gti/llvm_admission.h"
#include "gti/lowered_program.h"
#include "gti/optimization/report.h"
#include "gti/parser.h"
#include "gti/region_intrinsic_flow.h"
#include "gti/region_scheme_printer.h"
#include "gti/semantic_analyzer.h"
#include "gti/semantic_preamble.h"
#include "gti/standard_library.h"
#include "gti/target.h"

#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <exception>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;

namespace gti_test {

int writeAdmissionEvidence(const char *self, const fs::path &source,
                           const fs::path &output,
                           const std::string &optimization,
                           const std::vector<std::string> &arguments) {
  try {
    if (optimization != "O0" && optimization != "O2")
      throw std::invalid_argument("admission evidence requires O0 or O2");
    if (!fs::is_regular_file(source))
      throw std::invalid_argument("admission evidence requires a source file");
    if (!fs::create_directory(output))
      throw std::invalid_argument("admission output directory already exists");
    const auto write = [&](const char *name, const std::string &contents) {
      std::ofstream file(output / name, std::ios::binary);
      file << contents;
      file.close();
      if (!file)
        throw std::runtime_error(std::string("cannot write evidence: ") + name);
    };
    const auto layout = lang::driver::discoverToolchainLayout(self);
    const auto test = parseTestFile(fs::absolute(source), source.string());
    if (!test.errors.empty())
      throw std::invalid_argument(test.errors.front());
    if (test.sections.size() != 1 || !test.stdlibOverlay.empty() ||
        !test.target.empty() || !test.compileLimits.empty() ||
        !test.nativeArgs.empty() || test.noPrelude ||
        test.rawPointerAudit != "off" || test.rawPointerAuditLibraryFindings)
      throw std::invalid_argument(
          "admission evidence does not yet support this input's multi-file, "
          "overlay, target, limit, native, prelude or audit configuration");
    auto profile = test.concurrent ? lang::ExecutionProfile::Concurrent
                                   : lang::ExecutionProfile::SingleThreaded;
    lang::ProgramRequest programRequest;
    std::size_t argument = 0;
    if (argument < arguments.size() &&
        arguments[argument] == "--execution-profile") {
      if (++argument == arguments.size())
        throw std::invalid_argument("missing evidence execution profile");
      const auto selected = lang::parseExecutionProfile(arguments[argument++]);
      if (!selected)
        throw std::invalid_argument("invalid evidence execution profile");
      profile = *selected;
    }
    if (argument < arguments.size()) {
      if (arguments[argument++] != "--library" || argument == arguments.size())
        throw std::invalid_argument("expected --library FUNCTION=SYMBOL ...");
      programRequest.kind = lang::ProgramKind::Library;
      for (; argument < arguments.size(); ++argument) {
        const auto &spec = arguments[argument];
        const auto split = spec.find('=');
        if (split == std::string::npos || split == 0 ||
            split + 1 == spec.size() ||
            spec.find('=', split + 1) != std::string::npos)
          throw std::invalid_argument("invalid evidence library export");
        programRequest.exports.push_back({.function = spec.substr(0, split),
                                          .symbol = spec.substr(split + 1)});
      }
    }
    const lang::driver::AnalysisConfiguration configuration(
        lang::TargetInfo::host(), profile, lang::driver::RuntimeProfile::Hosted,
        test.defines);
    const auto request =
        lang::driver::CompilationRequest(
            fs::absolute(source), layout.standardLibrary,
            configuration.target(),
            optimization == "O0" ? lang::OptimizationLevel::O0
                                 : lang::OptimizationLevel::O2,
            lang::CppStandard::Cpp23, {}, configuration.configurationFlags(),
            {}, {}, false, {}, lang::RawPointerAuditMode::Off, programRequest)
            .withBackend(lang::BackendKind::Llvm)
            .withDefinitionClosure();
    class EvidenceBackend final : public lang::Backend {
    public:
      std::function<void(lang::LoweredProgram)> inspect;
      std::string_view name() const override {
        return "llvm-admission-evidence";
      }
      lang::BackendArtifact generate(lang::LoweredProgram program) override {
        inspect(std::move(program));
        return {};
      }
    } backend;
    backend.inspect = [&](lang::LoweredProgram program) {
      std::vector<lang::LoweredProgramIssue> issues;
      auto verified = lang::verifiedLoweredProgram(program, issues);
      if (!verified)
        throw std::logic_error("admission evidence lost verified input");
      auto options = lang::driver::llvmBackendOptions(request);
      try {
        const auto plan = lang::planLlvmAdmission(*verified, options);
        std::ostringstream dump;
        lang::printLlvmAdmissionPlan(dump, plan);
        write("plan.txt", dump.str());
        std::ostringstream statistics;
        if (plan.statistics())
          lang::printLlvmAdmissionStatistics(statistics, *plan.statistics());
        else
          statistics << "validation-disabled\n";
        write("statistics.txt", statistics.str());
        if (!plan.admitted()) {
          write("outcome.txt",
                "admission-rejected\n" + plan.limitation() + "\n");
          return;
        }
        options.textualIr = true;
        write("module.ll",
              lang::LlvmBackend(options).generate(program).contents);
        options.textualIr = false;
        write("module.o",
              lang::LlvmBackend(options).generate(program).singleObject());
        write("outcome.txt", "admitted\n");
      } catch (const lang::BackendUnsupportedError &failure) {
        // Rejections thrown while planning are evidence too. Other failures,
        // including an internal validation mismatch, must fail the harness.
        std::ostringstream rejection;
        rejection << "backend-rejected\n"
                  << std::quoted(failure.what()) << '\n';
        if (failure.location()) {
          const auto &span = *failure.location();
          rejection << "source " << std::quoted(span.source) << ' '
                    << span.start << ' ' << span.end << ' ' << span.line
                    << '\n';
        }
        write("outcome.txt", rejection.str());
      }
    };
    const auto result = lang::driver::compileWithBackend(request, backend);
    if (!result.succeeded()) {
      for (const auto &diagnostic : result.diagnostics)
        std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
      if (result.backendFailureDetails)
        std::cerr << *result.backendFailureDetails << '\n';
      return 1;
    }
    return 0;
  } catch (const std::exception &failure) {
    std::cerr << "gti-test admission evidence: " << failure.what() << '\n';
    return 1;
  }
}

const char *statusName(Status status) {
  switch (status) {
  case Status::Pass:
    return "PASS";
  case Status::Fail:
    return "FAIL";
  case Status::Ice:
    return "ICE";
  case Status::Crash:
    return "CRASH";
  case Status::Timeout:
    return "TIMEOUT";
  case Status::Skip:
    return "SKIP";
  }
  return "?";
}

namespace {

double cpuSeconds(int who) {
  rusage usage{};
  getrusage(who, &usage);
  return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
         static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) /
             1e6;
}

// CPU spent by this process and every child it has reaped.
double totalCpu() {
  return cpuSeconds(RUSAGE_SELF) + cpuSeconds(RUSAGE_CHILDREN);
}

double wallSeconds() {
  return std::chrono::duration<double>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void limitCpu(double seconds) {
  rlimit limit{};
  getrlimit(RLIMIT_CPU, &limit);
  limit.rlim_cur =
      seconds <= 0 ? RLIM_INFINITY : static_cast<rlim_t>(std::ceil(seconds));
  setrlimit(RLIMIT_CPU, &limit);
}

// The `check` proof level stops after the verified, optimized MIR and the
// lowered program built from it; nothing is generated.
class CheckBackend final : public lang::Backend {
public:
  [[nodiscard]] std::string_view name() const override {
    return "gti-test-check";
  }
  [[nodiscard]] lang::BackendArtifact
  generate(lang::LoweredProgram program) override {
    if (inspect)
      inspect(program);
    return {};
  }
  // Called with the lowered program, for the mir snapshot.
  std::function<void(const lang::LoweredProgram &)> inspect;
};

bool internalError(const std::string &code, const std::string &message) {
  const std::string prefix = "internal compiler error";
  if (code == "GTI-B0001")
    return true;
  if (message.size() < prefix.size())
    return false;
  for (std::size_t index = 0; index < prefix.size(); ++index)
    if (std::tolower(static_cast<unsigned char>(message[index])) !=
        prefix[index])
      return false;
  return true;
}

std::string tail(const std::string &text, std::size_t lines) {
  std::size_t position = text.size();
  std::size_t count = 0;
  while (position > 0) {
    --position;
    if (text[position] == '\n' && position + 1 < text.size() && ++count > lines)
      return "..." + text.substr(position);
  }
  return text;
}

std::vector<std::string> lines(const std::string &text) {
  std::vector<std::string> result;
  std::size_t start = 0;
  while (start < text.size()) {
    std::size_t end = text.find('\n', start);
    if (end == std::string::npos)
      end = text.size();
    result.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  return result;
}

std::string indent(const std::string &text, const std::string &prefix) {
  std::string result;
  for (const std::string &line : lines(text))
    result += prefix + line + "\n";
  return result;
}

std::string diff(const std::string &expected, const std::string &actual) {
  // Binary output is compared bytewise but shown with escapes.
  if (!inlineSafe(expected + actual))
    return lineDiff(visibleBytes(expected), visibleBytes(actual), 40);
  return lineDiff(expected, actual, 40);
}

// The `//@` lines of a test's text, which bless leaves alone unless
// --bless-directives is given.
std::vector<std::string> directiveLines(const std::string &text) {
  std::vector<std::string> result;
  for (const std::string &line : lines(text)) {
    const std::size_t first = line.find_first_not_of(" \t");
    if (first != std::string::npos && line.compare(first, 3, "//@") == 0)
      result.push_back(line);
  }
  return result;
}

struct ProcessRun {
  bool started = false;
  int exitCode = -1;
  int signal = 0;
  bool timedOut = false;
  std::string out;
  std::string err;
};

using Environment = std::vector<std::pair<std::string, std::string>>;

ProcessRun runProcess(const std::vector<std::string> &argv,
                      const std::optional<std::string> &input, double cpuLimit,
                      double wallLimit, const fs::path &directory,
                      const Environment &environment = {},
                      const std::optional<fs::path> &inputFile = std::nullopt,
                      bool closedStdout = false) {
  const fs::path in = inputFile ? *inputFile : directory / ".stdin";
  const fs::path out = directory / ".stdout";
  const fs::path err = directory / ".stderr";
  if (!inputFile)
    writeFile(in, input.value_or(""));
  std::vector<char *> arguments;
  for (const std::string &argument : argv)
    arguments.push_back(const_cast<char *>(argument.c_str()));
  arguments.push_back(nullptr);
  ProcessRun run;
  // `//@ stdout-closed`: a pipe whose only reader is gone before launch.
  int closedPipe[2] = {-1, -1};
  if (closedStdout) {
    if (pipe(closedPipe) != 0)
      return run;
    close(closedPipe[0]);
  }
  const pid_t pid = fork();
  if (pid == 0) {
    rlimit core{0, 0};
    setrlimit(RLIMIT_CORE, &core);
    if (cpuLimit > 0) {
      const auto seconds = static_cast<rlim_t>(std::ceil(cpuLimit));
      rlimit cpu{seconds, seconds + 1};
      setrlimit(RLIMIT_CPU, &cpu);
    }
    // The worker ignores SIGPIPE; a program starts with the default, as
    // from a shell.
    signal(SIGPIPE, SIG_DFL);
    const int inFd = open(in.c_str(), O_RDONLY);
    const int outFd =
        closedStdout ? closedPipe[1]
                     : open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    const int errFd = open(err.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (inFd < 0 || outFd < 0 || errFd < 0 || chdir(directory.c_str()) != 0)
      _exit(127);
    for (const auto &[name, value] : environment)
      setenv(name.c_str(), value.c_str(), 1);
    dup2(inFd, 0);
    dup2(outFd, 1);
    dup2(errFd, 2);
    execv(arguments[0], arguments.data());
    _exit(127);
  }
  if (closedStdout)
    close(closedPipe[1]);
  if (pid < 0)
    return run;
  run.started = true;
  const double start = wallSeconds();
  int status = 0;
  while (true) {
    const pid_t done = waitpid(pid, &status, WNOHANG);
    if (done == pid)
      break;
    if (done < 0)
      return run;
    if (wallSeconds() - start > wallLimit) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      run.timedOut = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (WIFEXITED(status))
    run.exitCode = WEXITSTATUS(status);
  if (WIFSIGNALED(status)) {
    run.signal = WTERMSIG(status);
    if (run.signal == SIGXCPU)
      run.timedOut = true;
  }
  run.out = closedStdout ? "" : readFile(out).value_or("");
  run.err = readFile(err).value_or("");
  return run;
}

struct Compiled {
  bool succeeded = false;
  // An internal compiler error or a failure that is not a diagnostic (MIR
  // verification, native link). Never blessed.
  std::optional<std::string> internalFailure;
  std::vector<LocatedDiagnostic> diagnostics;
  std::vector<std::string> diagnosticNotes;
  fs::path executable;
  // The test's own C/C++ sections did not build: a failing test, not an
  // internal error, and not blessable.
  std::optional<std::string> nativeFailure;
  // --package: the split program did not build (not an internal error).
  std::optional<std::string> packageFailure;
  // --package: what `gti build --verbose` printed.
  std::string packageReport;
};

bool singleFile(const TestFile &test) {
  return test.sections.size() == 1 && test.sections.front().firstLine == 1;
}

std::string where(const TestFile &test, const std::string &section, int line) {
  if (section.empty())
    return "outside the test";
  if (singleFile(test))
    return "line " + std::to_string(line);
  return section + ":" + std::to_string(line);
}

std::string describe(const TestFile &test,
                     const LocatedDiagnostic &diagnostic) {
  std::string text = std::string(severityName(diagnostic.severity)) + " " +
                     diagnostic.code + " at " +
                     where(test, diagnostic.section, diagnostic.line);
  if (diagnostic.section.empty() && !diagnostic.elsewhere.empty())
    text += " (" + diagnostic.elsewhere + ")";
  return text + ": " + diagnostic.message;
}

bool matches(const Annotation &annotation,
             const LocatedDiagnostic &diagnostic) {
  if (annotation.severity != diagnostic.severity ||
      annotation.code != diagnostic.code)
    return false;
  if (annotation.unlocated) {
    if (!diagnostic.section.empty())
      return false;
  } else if (annotation.section != diagnostic.section ||
             annotation.line != diagnostic.line) {
    return false;
  }
  return annotation.substring.empty() ||
         diagnostic.message.find(annotation.substring) != std::string::npos;
}

// Errors and warnings are always annotated; information and hints (LSP) only
// in a test that annotates one of that severity.
bool annotatesSeverity(const TestFile &test, Severity severity) {
  return severity == Severity::Error || severity == Severity::Warning ||
         std::any_of(test.annotations.begin(), test.annotations.end(),
                     [&](const Annotation &annotation) {
                       return annotation.severity == severity;
                     });
}

// Every annotation must match a distinct diagnostic and every error or
// warning must be annotated. Returns the mismatch lines.
std::vector<std::string>
compareDiagnostics(const TestFile &test,
                   const std::vector<LocatedDiagnostic> &diagnostics) {
  std::vector<bool> used(diagnostics.size(), false);
  std::vector<std::string> problems;
  std::vector<std::size_t> order(test.annotations.size());
  for (std::size_t index = 0; index < order.size(); ++index)
    order[index] = index;
  // Annotations with message text first, so a bare one cannot take the
  // diagnostic a more specific one needs.
  std::stable_sort(order.begin(), order.end(),
                   [&](std::size_t a, std::size_t b) {
                     return !test.annotations[a].substring.empty() &&
                            test.annotations[b].substring.empty();
                   });
  std::vector<std::string> expected;
  for (const std::size_t index : order) {
    const Annotation &annotation = test.annotations[index];
    bool found = false;
    for (std::size_t candidate = 0; candidate < diagnostics.size();
         ++candidate) {
      if (!used[candidate] && matches(annotation, diagnostics[candidate])) {
        used[candidate] = true;
        found = true;
        break;
      }
    }
    if (!found) {
      std::string text =
          "expected: " + std::string(severityName(annotation.severity)) + " " +
          annotation.code + " at " +
          (annotation.unlocated
               ? std::string("outside the test")
               : where(test, annotation.section, annotation.line));
      if (!annotation.substring.empty())
        text += " containing \"" + annotation.substring + "\"";
      problems.push_back(text);
    }
  }
  for (std::size_t index = 0; index < diagnostics.size(); ++index)
    if (!used[index] &&
        !(test.allowWarnings &&
          diagnostics[index].severity == Severity::Warning) &&
        annotatesSeverity(test, diagnostics[index].severity))
      problems.push_back("actual:   " + describe(test, diagnostics[index]));
  return problems;
}

} // namespace

struct Engine::State {
  EngineOptions options;
  lang::driver::ToolchainLayout toolchain;
  lang::TargetInfo target;
  lang::TargetInfo concurrentTarget;
  lang::driver::FrontendReuse reuse;
  std::set<std::string> warmGroups;
  // One language server per distinct argument list (`//@
  // execution-profile:` and the like), each kept for every test using it.
  std::map<std::string, std::unique_ptr<LspServer>> lspServers;
  int lspDocuments = 0;
  fs::path caseDirectory;
};

Engine::Engine(EngineOptions options) : state(std::make_unique<State>()) {
  state->options = std::move(options);
  state->toolchain =
      lang::driver::discoverToolchainLayout(state->options.self.c_str());
  state->target =
      lang::driver::AnalysisConfiguration(
          lang::TargetInfo::host(), lang::ExecutionProfile::SingleThreaded,
          lang::driver::RuntimeProfile::Hosted)
          .target();
  state->concurrentTarget =
      lang::driver::AnalysisConfiguration(lang::TargetInfo::host(),
                                          lang::ExecutionProfile::Concurrent,
                                          lang::driver::RuntimeProfile::Hosted)
          .target();
  state->reuse = lang::driver::FrontendReuse{
      .parses = std::make_shared<lang::FrontendCache>(lang::FrontendCacheLimits{
          .maximumEntries = 2048,
          .maximumEstimatedBytes = 768U * 1024U * 1024U}),
      .preambles = std::make_shared<lang::SemanticPreambleCache>(
          lang::SemanticPreambleCacheLimits{.maximumEntries = 4})};
  fs::create_directories(state->options.workDirectory / "case");
  state->caseDirectory = fs::canonical(state->options.workDirectory / "case");
}

Engine::~Engine() = default;

// A project transcript: its commands' CPU, all together, against the
// project limit.
Outcome Engine::runProject(const TestFile &test) {
  Outcome outcome;
  const EngineOptions &options = state->options;
  const double start = lspClock();
  const ProjectResult result =
      runProjectTest(test,
                     ProjectTools{options.gti, options.lsp,
                                  state->toolchain.standardLibrary.root},
                     state->caseDirectory / "project",
                     options.limits.forTest(test), options.bless);
  if (result.blessed)
    outcome.blessed.push_back(test.display);
  outcome.cpu = result.cpu;
  outcome.wall = lspClock() - start;
  if (result.timedOut)
    outcome.status = Status::Timeout;
  else if (!result.failure.empty())
    outcome.status = Status::Fail;
  outcome.detail = result.failure;
  return outcome;
}

// LSP tests are judged on the language server's CPU time while the test runs
// (the work happens there), so a loaded machine's waiting never counts. Wall
// time is only a hang guard for each awaited message. A worker's first LSP
// test (or any transcript, which starts its own server) may also spend the
// cold allowance analysing the standard library.
Outcome Engine::runLsp(const TestFile &test) {
  Outcome outcome;
  const EngineOptions &options = state->options;
  const double limit = options.limits.forTest(test);
  const double start = lspClock();
  const fs::path directory =
      state->caseDirectory / ("lsp" + std::to_string(++state->lspDocuments));
  std::error_code error;
  fs::remove_all(directory, error);
  bool cold = test.mode == Mode::LspTranscript;
  LspResult result;
  if (test.mode == Mode::LspTranscript) {
    // Silent and idle servers still fail at once (runLspTranscript); a
    // busy one only at the hang guard.
    result = runLspTranscript(options.lsp, test, directory,
                              start + options.limits.lspHang +
                                  options.limits.coldAllowance,
                              options.limits.lspHang);
  } else {
    std::string key;
    for (const std::string &argument : test.serverArguments)
      key += argument + "\n";
    std::unique_ptr<LspServer> &server = state->lspServers[key];
    if (!server || !server->running()) {
      server = std::make_unique<LspServer>(
          options.lsp,
          options.workDirectory /
              ("gti_lsp" + std::to_string(state->lspServers.size()) + ".log"),
          test.serverArguments);
      std::string failure;
      if (!server->startInitialized(limit + options.limits.coldAllowance,
                                    failure)) {
        outcome.status = Status::Fail;
        std::string command = options.lsp.string();
        for (const std::string &argument : test.serverArguments)
          command += " " + argument;
        outcome.detail = "could not start " + command + ": " + failure + "\n";
        return outcome;
      }
    }
    cold = !server->warm;
    const double cpuBefore = server->cpuSeconds();
    result = runLspTest(
        *server, test, directory, state->toolchain.standardLibrary.root,
        options.limits.lspHang + (cold ? options.limits.coldAllowance : 0.0));
    const double cpuAfter = server->cpuSeconds();
    if (cpuBefore >= 0 && cpuAfter >= cpuBefore)
      result.serverCpu = cpuAfter - cpuBefore;
  }
  outcome.wall = lspClock() - start;
  // Wall time only when the server's CPU could not be read (it exited).
  outcome.cpu = result.serverCpu.value_or(outcome.wall);
  outcome.cold = cold;
  if (result.crashed || result.timedOut) {
    outcome.status = result.crashed ? Status::Crash : Status::Timeout;
    outcome.detail = result.failure;
    return outcome;
  }
  std::string detail = result.failure;
  if (result.published) {
    const std::vector<std::string> problems =
        compareDiagnostics(test, result.diagnostics);
    if (!problems.empty() && options.bless) {
      std::vector<LocatedDiagnostic> annotated;
      for (const LocatedDiagnostic &diagnostic : result.diagnostics)
        if (annotatesSeverity(test, diagnostic.severity))
          annotated.push_back(diagnostic);
      writeFile(test.path, blessAnnotations(test, annotated));
      outcome.blessed.push_back(test.display);
    } else {
      for (const std::string &problem : problems)
        detail += problem + "\n";
    }
  }
  if (!detail.empty()) {
    outcome.status = Status::Fail;
    outcome.detail = detail;
  } else if (!cold && outcome.cpu > limit) {
    outcome.status = Status::Timeout;
    outcome.detail = "over the CPU budget: gti_lsp used " +
                     std::to_string(outcome.cpu).substr(0, 5) + " s of CPU > " +
                     std::to_string(limit).substr(0, 5) + " s (" +
                     std::to_string(outcome.wall).substr(0, 5) +
                     " s of wall time)\n";
  }
  return outcome;
}

namespace {

struct Materialized {
  fs::path entry;
  std::map<std::string, std::string> sections; // path string -> name
  // C and C++ sections, built and linked as a project's native sources.
  std::vector<fs::path> cSources;
  std::vector<fs::path> cppSources;
  // A private standard library holding `//@ stdlib-overlay:` sections.
  std::optional<lang::StandardLibraryLayout> standardLibrary;
  std::string failure;
};

// The stdlib module name a `std/a/b.gti` overlay registers (`a.b`), or "".
std::string overlayModule(const std::string &section) {
  if (!section.starts_with("std/") || !section.ends_with(".gti"))
    return "";
  std::string name = section.substr(4, section.size() - 8);
  std::replace(name.begin(), name.end(), '/', '.');
  return name;
}

// Copies the standard library to `copy` and writes the overlay sections over
// it, registering each new `std/...` file in module-map.json the way the
// test-only map helpers did.
std::optional<lang::StandardLibraryLayout>
overlayStandardLibrary(const TestFile &test,
                       const lang::StandardLibraryLayout &original,
                       const fs::path &copy, std::string &failure) {
  std::error_code error;
  fs::remove_all(copy, error);
  fs::create_directories(copy, error);
  for (const auto &entry : fs::directory_iterator(original.root, error)) {
    if (entry.path().filename() == "tests")
      continue;
    fs::copy(entry.path(), copy / entry.path().filename(),
             fs::copy_options::recursive, error);
    if (error) {
      failure = "could not copy the standard library: " + error.message();
      return std::nullopt;
    }
  }
  const fs::path mapPath = copy / "module-map.json";
  for (const Section &section : test.sections) {
    if (std::find(test.stdlibOverlay.begin(), test.stdlibOverlay.end(),
                  section.name) == test.stdlibOverlay.end())
      continue;
    const fs::path path = copy / section.name;
    fs::create_directories(path.parent_path(), error);
    writeFile(path, section.text);
  }
  llvm::Expected<llvm::json::Value> parsed =
      llvm::json::parse(readFile(mapPath).value_or(""));
  if (!parsed) {
    failure = "module-map.json: " + llvm::toString(parsed.takeError());
    return std::nullopt;
  }
  llvm::json::Object *map = parsed->getAsObject();
  llvm::json::Object *modules = map ? map->getObject("modules") : nullptr;
  if (modules == nullptr) {
    failure = "module-map.json has no modules object";
    return std::nullopt;
  }
  bool changed = false;
  for (const std::string &name : test.stdlibOverlay) {
    if (!fs::exists(copy / name)) {
      failure = "no " + name + " in the standard library or the test";
      return std::nullopt;
    }
    const std::string module = overlayModule(name);
    if (module.empty())
      continue;
    bool registered = false;
    for (const auto &[key, value] : *modules)
      registered = registered || value.getAsString() == name;
    if (!registered) {
      (*modules)[module] = name;
      changed = true;
    }
  }
  if (changed) {
    std::string text;
    llvm::raw_string_ostream out(text);
    out << llvm::formatv("{0:2}", llvm::json::Value(std::move(*map)));
    out.flush();
    writeFile(mapPath, text + "\n");
  }
  return lang::StandardLibraryLayout{
      .root = copy,
      .prelude = copy / original.prelude.lexically_relative(original.root)};
}

Materialized materialize(const TestFile &test, const fs::path &directory,
                         const lang::StandardLibraryLayout &standardLibrary) {
  std::error_code error;
  for (const auto &entry : fs::directory_iterator(directory, error))
    fs::remove_all(entry.path(), error);
  Materialized result;
  const fs::path overlayRoot = directory.parent_path() / "stdlib";
  if (!test.stdlibOverlay.empty())
    result.standardLibrary = overlayStandardLibrary(
        test, standardLibrary, overlayRoot, result.failure);
  for (const Section &section : test.sections) {
    const bool overlay =
        std::find(test.stdlibOverlay.begin(), test.stdlibOverlay.end(),
                  section.name) != test.stdlibOverlay.end();
    const fs::path path = overlay
                              ? fs::canonical(overlayRoot, error) / section.name
                              : directory / section.name;
    if (!overlay) {
      fs::create_directories(path.parent_path(), error);
      writeFile(path, section.text);
    }
    result.sections[path.string()] = section.name;
    result.sections[path.lexically_normal().string()] = section.name;
    if (overlay)
      continue;
    if (nativeKind(section.name) == NativeKind::C)
      result.cSources.push_back(path);
    else if (nativeKind(section.name) == NativeKind::Cpp)
      result.cppSources.push_back(path);
  }
  for (const std::string &imported : test.importDirectories)
    fs::copy(test.path.parent_path() / imported, directory / imported,
             fs::copy_options::recursive, error);
  result.entry = directory / test.sections.front().name;
  return result;
}

LocatedDiagnostic locate(const Materialized &files,
                         lang::DiagnosticSeverity severity,
                         const std::string &code, const std::string &message,
                         const std::string &source, int line) {
  LocatedDiagnostic located;
  located.severity = severity == lang::DiagnosticSeverity::Error
                         ? Severity::Error
                         : Severity::Warning;
  located.code = code;
  located.message = message;
  auto found = files.sections.find(source);
  if (found == files.sections.end() && !source.empty()) {
    std::error_code error;
    const fs::path canonical = fs::weakly_canonical(source, error);
    if (!error)
      found = files.sections.find(canonical.string());
  }
  if (found != files.sections.end() && line > 0) {
    located.section = found->second;
    located.line = line;
  } else {
    located.elsewhere = source + ":" + std::to_string(line);
  }
  return located;
}

void collect(Compiled &compiled, const Materialized &files,
             const std::vector<lang::Diagnostic> &diagnostics) {
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    if (diagnostic.severity != lang::DiagnosticSeverity::Error &&
        diagnostic.severity != lang::DiagnosticSeverity::Warning)
      continue;
    if (internalError(diagnostic.code, diagnostic.message) &&
        !compiled.internalFailure)
      compiled.internalFailure =
          diagnostic.code + " at " + diagnostic.primary.source + ":" +
          std::to_string(diagnostic.primary.line) + ": " + diagnostic.message;
    for (const auto &related : diagnostic.related)
      compiled.diagnosticNotes.push_back(related.message);
    compiled.diagnostics.push_back(
        locate(files, diagnostic.severity, diagnostic.code, diagnostic.message,
               diagnostic.primary.source, diagnostic.primary.line));
  }
}

void collectCompilation(Compiled &compiled, const Materialized &files,
                        const lang::driver::CompilationResult &result) {
  collect(compiled, files, result.diagnostics);
  if (result.status ==
          lang::driver::CompilationStatus::MirVerificationFailure &&
      !compiled.internalFailure)
    compiled.internalFailure =
        "MIR verification failed: " + (result.mirErrors.empty()
                                           ? std::string("(no detail)")
                                           : result.mirErrors.front().message);
  if (result.status == lang::driver::CompilationStatus::BackendFailure &&
      !compiled.internalFailure &&
      std::none_of(compiled.diagnostics.begin(), compiled.diagnostics.end(),
                   [](const LocatedDiagnostic &d) {
                     return d.severity == Severity::Error;
                   }))
    compiled.internalFailure =
        "backend failed: " + result.backendFailureDetails.value_or("");
}

const std::regex &locatedHeader() {
  static const std::regex pattern(
      R"(^(.+):(\d+):(\d+): (error|warning)\[(GTI-[A-Z]+[0-9]+)\]: (.*)$)");
  return pattern;
}

const std::regex &unlocatedHeader() {
  static const std::regex pattern(
      R"(^(error|warning)\[(GTI-[A-Z]+[0-9]+)\]: (.*)$)");
  return pattern;
}

void collectRendered(Compiled &compiled, const Materialized &files,
                     const std::string &stderrText) {
  std::vector<lang::Diagnostic> diagnostics;
  for (const std::string &line : lines(stderrText)) {
    std::smatch match;
    lang::Diagnostic diagnostic;
    if (std::regex_match(line, match, locatedHeader())) {
      diagnostic.primary.source = match[1].str();
      diagnostic.primary.line = std::stoi(match[2].str());
      diagnostic.severity = match[4].str() == "error"
                                ? lang::DiagnosticSeverity::Error
                                : lang::DiagnosticSeverity::Warning;
      diagnostic.code = match[5].str();
      diagnostic.message = match[6].str();
    } else if (std::regex_match(line, match, unlocatedHeader())) {
      diagnostic.primary.line = 0;
      diagnostic.severity = match[1].str() == "error"
                                ? lang::DiagnosticSeverity::Error
                                : lang::DiagnosticSeverity::Warning;
      diagnostic.code = match[2].str();
      diagnostic.message = match[3].str();
    } else {
      static const std::regex note(R"(^.+:[0-9]+:[0-9]+: note: (.*)$)");
      if (std::regex_match(line, match, note))
        compiled.diagnosticNotes.push_back(match[1].str());
      continue;
    }
    diagnostics.push_back(std::move(diagnostic));
  }
  collect(compiled, files, diagnostics);
}

// parse-pass / parse-fail: the lexer and parser of every section, nothing
// after them.
void parseOnly(Compiled &compiled, const Materialized &files,
               const TestFile &test) {
  // Only a written `//@ error-limit:` applies (0: none), so recovery tests
  // see every error by default.
  std::size_t errorLimit = 0;
  for (const auto &[name, value] : test.compileLimits)
    if (name == "error-limit")
      errorLimit = value;
  std::vector<lang::Diagnostic> diagnostics;
  for (const Section &section : test.sections) {
    if (!section.name.ends_with(".gti"))
      continue;
    lang::Lexer lexer;
    lexer.setErrorLimit(errorLimit);
    std::vector<lang::Token> tokens = lexer.scan(
        section.text,
        (files.entry.parent_path() / section.name).lexically_normal().string());
    diagnostics.insert(diagnostics.end(), lexer.errors().begin(),
                       lexer.errors().end());
    lang::Parser parser(std::move(tokens), section.text);
    parser.setErrorLimit(errorLimit);
    (void)parser.parse();
    diagnostics.insert(diagnostics.end(), parser.errors().begin(),
                       parser.errors().end());
  }
  // As the driver: the limit's last error, then GTI-D0002.
  (void)lang::applyErrorLimit(diagnostics, errorLimit);
  collect(compiled, files, diagnostics);
  compiled.succeeded = std::none_of(
      compiled.diagnostics.begin(), compiled.diagnostics.end(),
      [](const LocatedDiagnostic &d) { return d.severity == Severity::Error; });
}

// Rendered diagnostics as `gti` prints them, with the test's directory and
// the standard library root replaced by stable names.
std::string normalizeRendered(std::string text, const fs::path &directory,
                              const fs::path &standardLibrary) {
  const auto replace = [&](const std::string &from, const std::string &to) {
    if (from.empty())
      return;
    for (std::size_t at = 0; (at = text.find(from, at)) != std::string::npos;
         at += to.size())
      text.replace(at, from.size(), to);
  };
  replace(directory.string() + "/", "");
  replace(standardLibrary.string() + "/", "$STD/");
  return text;
}

// --package: a run test's program as a library and a client. The library
// holds every namespace-scope declaration but `main`, exported; the client
// imports it and holds `main`. Both keep the test's line numbers, so located
// run-time messages still match.
struct PackageSplit {
  std::string library;
  std::string client;
  // Why the program cannot be split; the test is skipped.
  std::string unsupported;
};

PackageSplit splitPackage(const std::string &text) {
  PackageSplit split;
  lang::Lexer lexer;
  std::vector<lang::Token> tokens = lexer.scan(text, "main.gti");
  if (!lexer.errors().empty()) {
    split.unsupported = "the program does not lex";
    return split;
  }
  for (const lang::Token &token : tokens)
    if (token.kind == lang::TokenKind::MODULE) {
      split.unsupported = "the program declares a module";
      return split;
    }
  lang::Parser parser(std::move(tokens), text);
  const lang::Program program = parser.parse();
  if (!parser.errors().empty()) {
    split.unsupported = "the program does not parse";
    return split;
  }
  // Byte ranges that only the client keeps (main), that both keep, and the
  // positions where the library gains `export `.
  std::vector<std::pair<std::size_t, std::size_t>> clientOnly;
  std::vector<std::pair<std::size_t, std::size_t>> shared;
  std::vector<std::size_t> exports;
  std::vector<std::size_t> statics;
  std::size_t mains = 0;
  // The synchronous entry the parser generates for `async main` is not
  // written source: the client keeps `main`, and its parse generates it again.
  const auto generatedEntry = [](const lang::StmtPtr &statement) {
    const auto *function = lang::stmtAs<lang::FunctionDecl>(statement.get());
    return function && function->asyncProgramEntry();
  };
  for (const lang::StmtPtr &statement : program.declarations()) {
    if (statement && generatedEntry(statement))
      continue;
    if (!statement || !statement->extent()) {
      split.unsupported = "a declaration has no source extent";
      return split;
    }
    const std::size_t start = statement->extent()->start;
    const std::size_t end = statement->extent()->end;
    if (start >= end || end > text.size()) {
      split.unsupported = "a declaration has no source extent";
      return split;
    }
    const auto *function = lang::stmtAs<lang::FunctionDecl>(statement.get());
    if (function && function->name().lexeme == "main" &&
        !function->definitionOwner()) {
      ++mains;
      clientOnly.emplace_back(start, end);
      continue;
    }
    if (statement->exportKeyword())
      continue;
    switch (statement->stmtKind()) {
    case lang::StmtKind::ConditionalStmt:
      split.unsupported = "a conditional declaration";
      return split;
    case lang::StmtKind::UsingDecl:
      // `using namespace` and using-declarations name things for this file.
      shared.emplace_back(start, end);
      continue;
    case lang::StmtKind::StaticAssertDecl:
    case lang::StmtKind::EmptyStmt:
    case lang::StmtKind::CompileErrorDirective:
      continue;
    case lang::StmtKind::FunctionDecl:
      // An out-of-class member definition is exported with its class.
      if (function->definitionOwner())
        continue;
      if (function->staticKeyword())
        statics.push_back(function->staticKeyword()->position);
      break;
    case lang::StmtKind::VariableDecl:
      if (const auto &keyword =
              static_cast<const lang::VariableDecl &>(*statement)
                  .staticKeyword())
        statics.push_back(keyword->position);
      break;
    default:
      break;
    }
    exports.push_back(start);
  }
  if (mains != 1) {
    split.unsupported = "the program has no single `main`";
    return split;
  }
  // The library: `static` becomes file-wide in a module of one file.
  std::string library = text;
  for (const std::size_t position : statics)
    if (library.compare(position, 6, "static") == 0)
      library.replace(position, 6, "      ");
  const auto blank = [](std::string &target, std::size_t from, std::size_t to) {
    for (std::size_t index = from; index < to; ++index)
      if (target[index] != '\n')
        target[index] = ' ';
  };
  for (const auto &[from, to] : clientOnly)
    blank(library, from, to);
  std::sort(exports.begin(), exports.end(), std::greater<>());
  for (const std::size_t position : exports)
    library.insert(position, "export ");
  split.library = "export module gti_test_package; " + library;
  // The client: what lies between declarations (imports, comments), main and
  // the shared using declarations.
  std::string client = text;
  std::vector<std::pair<std::size_t, std::size_t>> kept = clientOnly;
  kept.insert(kept.end(), shared.begin(), shared.end());
  for (const lang::StmtPtr &statement : program.declarations()) {
    if (generatedEntry(statement))
      continue;
    const auto [start, end] =
        std::pair(statement->extent()->start, statement->extent()->end);
    if (std::none_of(kept.begin(), kept.end(),
                     [&](const auto &range) { return range.first == start; }))
      blank(client, start, end);
  }
  split.client = "import gti_test_package; " + client;
  return split;
}

// A project names its file `src/main.gti`, and a dependency's precompiled
// code names it under an opaque package directory. Both are the test's
// `main.gti`.
std::string packagePaths(const std::string &text) {
  static const std::regex names("(<external>/[0-9a-f]+/|src/)main\\.gti");
  return std::regex_replace(text, names, "main.gti");
}

// Builds the split program with `gti build`: the library as a path
// dependency of the client, as a package's user would.
void buildPackage(Compiled &compiled, const TestFile &test,
                  const PackageSplit &split, const EngineOptions &options,
                  const fs::path &directory, double limit,
                  const Environment &environment,
                  const fs::path &standardLibrary, bool &timedOut) {
  const fs::path library = directory / "package" / "library";
  const fs::path client = directory / "package" / "client";
  std::error_code error;
  fs::remove_all(directory / "package", error);
  fs::create_directories(library / "src", error);
  fs::create_directories(client / "src", error);
  writeFile(library / "gti.toml",
            "manifest-version = 1\n\n[package]\nname = "
            "\"gti_test_package\"\nversion = \"0.1.0\"\n\n"
            "[targets.gti_test_package]\nkind = \"gti-library\"\n"
            "root = \"src/main.gti\"\nlibrary-profile = \"package\"\n");
  writeFile(library / "src" / "main.gti", split.library);
  const std::string profile = test.optimize ? "release" : "dev";
  writeFile(client / "gti.toml",
            "manifest-version = 1\n\n[package]\nname = \"client\"\n"
            "version = \"0.1.0\"\n\n[dependencies]\ngti_test_package = { "
            "path = \"../library\" }\n" +
                (test.concurrent ? "\n[profiles." + profile +
                                       "]\nexecution-profile = "
                                       "\"concurrent\"\n"
                                 : std::string()));
  writeFile(client / "src" / "main.gti", split.client);
  const std::vector<std::string> argv{
      options.gti.string(), "--color=never", "build", "--offline",
      "--verbose",          "--profile",     profile};
  const ProcessRun process = runProcess(
      argv, std::nullopt, limit + options.limits.coldAllowance,
      4 * (limit + options.limits.coldAllowance), client, environment);
  if (process.timedOut) {
    timedOut = true;
    return;
  }
  const fs::path outputs = client / "build" / "gti" / profile;
  if (process.exitCode == 0)
    for (const auto &entry : fs::directory_iterator(outputs, error))
      if (fs::exists(entry.path() / "client"))
        compiled.executable = entry.path() / "client";
  compiled.succeeded = process.exitCode == 0 && !compiled.executable.empty();
  compiled.packageReport = process.err;
  if (compiled.succeeded)
    return;
  const std::string text =
      normalizeRendered(process.err, client / "src", standardLibrary);
  const bool internal =
      process.signal != 0 || text.find("GTI-B0001") != std::string::npos ||
      text.find("nternal compiler error") != std::string::npos;
  std::string detail;
  for (const std::string &line : lines(text))
    if (!line.starts_with("gti: ") && !line.starts_with("+ "))
      detail += line + "\n";
  if (internal)
    compiled.internalFailure = "as a package:\n" + tail(detail, 20);
  else
    compiled.packageFailure = tail(detail, 20);
}

} // namespace

namespace {

// Applies the schemes of `result`'s concrete functions, constructors, classes
// and lambdas, as the borrow checker does, and reports each that is not the
// type the instance has.
std::size_t checkSchemeInstances(lang::SemanticVisitor &semantics,
                                 const lang::FrontendResult &result,
                                 std::size_t &failures,
                                 std::size_t &unverified) {
  using Kind = lang::SchemeOwner::Kind;
  std::size_t count = 0;
  lang::SchemeRegion next = 1u << 20;
  const lang::RegionSource fresh = [&] { return next++; };
  const auto &hir = result.hir;
  const lang::SemanticTypePrinter printer(semantics.model());
  const auto report = [&](const std::string &name, const std::string &reason) {
    ++failures;
    std::cout << name << "\n  " << reason << '\n';
  };
  const auto check = [&](const std::string &name,
                         const std::vector<lang::RegionType> &open,
                         const std::vector<lang::SemanticType> &expected,
                         const lang::RegionSubstitution &substitution) {
    const lang::RegionTypes types =
        semantics.substituteRegionTypes(open, substitution, {}, fresh);
    if (types.incomplete)
      return report(name, *types.incomplete);
    if (types.types.size() != expected.size())
      return report(name, "has " + std::to_string(types.types.size()) +
                              " types, not " + std::to_string(expected.size()));
    for (std::size_t index = 0; index < expected.size(); ++index)
      if (types.types[index].erased != expected[index])
        return report(name, "'" + printer.print(types.types[index].erased) +
                                "' is not '" + printer.print(expected[index]) +
                                "'");
    if (types.types.size() == open.size())
      for (std::size_t index = 0; index < open.size(); ++index)
        for (const std::string &problem : gti_test::judgeSubstitution(
                 open[index], substitution, types.types[index]))
          report(name, problem);
  };
  // An exact definition such as `Box<int&>` can come without its arguments, and
  // what a signature requires of its own regions is left in the remainder.
  const std::function<bool(const lang::RegionType &, const lang::RegionType &)>
      sameRegions = [&](const auto &left, const auto &right) {
        return left.regions == right.regions &&
               (left.arguments.empty() || right.arguments.empty() ||
                std::ranges::equal(left.arguments, right.arguments,
                                   sameRegions));
      };
  const auto bindOwner = [&](const std::string &name,
                             std::optional<lang::HirClassInstanceId> owner,
                             lang::RegionSubstitution &substitution) {
    const auto instance = std::ranges::find(
        hir.classInstances(), owner, [](const lang::HirClassInstance &value) {
          return std::optional(value.id);
        });
    if (instance == hir.classInstances().end())
      return true;
    const lang::RegionScheme &open =
        semantics.regionScheme({Kind::Class, instance->declaration});
    const lang::RegionTypes self =
        semantics.freshRegionType(instance->type, fresh);
    if (self.incomplete || open.incomplete) {
      report(name, self.incomplete ? *self.incomplete : *open.incomplete);
      return false;
    }
    lang::RegionBindingRemainder remainder;
    if (!lang::bindRegionType(*open.receiver, self.types.front(), substitution,
                              remainder))
      report(name, "the owner's type does not match its scheme");
    else {
      // The slots are fresh, so a definition that names one lifetime twice,
      // such as `Callback<R&<a>(), a>`, still has to relate them. Otherwise
      // the object's own type comes back.
      if (remainder.differing.empty()) {
        const lang::RegionTypes again = semantics.substituteRegionTypes(
            {*open.receiver}, substitution, {}, fresh);
        if (again.incomplete ||
            !sameRegions(again.types.front(), self.types.front()))
          report(name, "binding and applying the owner changed its lifetimes");
      }
      return true;
    }
    return false;
  };
  const auto bindArguments =
      [&](const std::string &name,
          const std::vector<lang::GenericParameterInfo> &parameters,
          const std::vector<lang::SemanticType> &types,
          const std::vector<lang::CompileTimeValue> &values,
          lang::RegionSubstitution &substitution) {
        std::size_t type = 0;
        std::size_t value = 0;
        for (const lang::GenericParameterInfo &parameter : parameters) {
          if (parameter.value) {
            if (value < values.size())
              substitution.values.emplace(parameter.id, values[value++]);
            continue;
          }
          lang::SemanticType actual = lang::SemanticType::Unknown;
          if (parameter.pack)
            actual = lang::SemanticType::concreteTypePack(
                parameter.id,
                {types.begin() + static_cast<std::ptrdiff_t>(type),
                 types.end()});
          else if (type < types.size())
            actual = types[type++];
          const lang::RegionTypes argument =
              semantics.freshRegionType(actual, fresh);
          if (argument.incomplete) {
            report(name, *argument.incomplete);
            return false;
          }
          substitution.types.emplace(parameter.id, argument.types.front());
        }
        return true;
      };
  for (const lang::HirFunctionInstance &instance : hir.functionInstances()) {
    const lang::RegionScheme &scheme =
        semantics.regionScheme({Kind::Function, instance.declaration});
    const lang::FunctionInfo *info =
        semantics.model().findFunction(instance.declaration);
    if (info == nullptr || scheme.incomplete)
      continue;
    ++count;
    const std::string name = "function " + info->qualifiedName;
    lang::RegionSubstitution substitution;
    if (!bindOwner(name, instance.owner, substitution) ||
        !bindArguments(name, info->genericParameters, instance.typeArguments,
                       instance.valueArguments, substitution))
      continue;
    std::vector<lang::RegionType> open = scheme.parameters;
    std::vector<lang::SemanticType> expected = instance.parameterTypes;
    open.push_back(*scheme.result);
    expected.push_back(instance.returnType);
    check(name, open, expected, substitution);
  }
  for (const lang::HirConstructorInstance &instance :
       hir.constructorInstances()) {
    if (instance.declaration == 0)
      continue;
    const lang::RegionScheme &scheme =
        semantics.regionScheme({Kind::Constructor, instance.declaration});
    if (scheme.incomplete)
      continue;
    ++count;
    const std::string name =
        "constructor " + printer.print(scheme.receiver->erased);
    lang::RegionSubstitution substitution;
    // Its own type parameters follow the class's.
    std::vector<lang::GenericParameterInfo> parameters;
    const lang::RegionScheme &owner =
        semantics.regionScheme({Kind::Class, scheme.receiver->erased.classId});
    for (std::size_t index = owner.typeParameters.size();
         index < scheme.typeParameters.size(); ++index) {
      const lang::GenericParameterId id = scheme.typeParameters[index].id;
      const std::function<bool(const lang::RegionType &)> names =
          [&](const lang::RegionType &type) {
            return type.erased.genericParameterId == id ||
                   std::ranges::any_of(type.arguments, names);
          };
      const bool pack = std::ranges::any_of(
          scheme.parameters, [&](const lang::RegionType &type) {
            return type.packExpansion && names(type);
          });
      parameters.push_back({.id = id, .pack = pack});
    }
    for (const lang::RegionType &type : scheme.parameters)
      if (const auto length = type.erased.arrayLengthParameterId;
          length != 0 && instance.valueArguments.size() == 1)
        substitution.values.emplace(length, instance.valueArguments.front());
    if (bindOwner(name, instance.owner, substitution) &&
        bindArguments(name, parameters, instance.typeArguments, {},
                      substitution))
      check(name, scheme.parameters, instance.parameterTypes, substitution);
  }
  for (const lang::HirClassInstance &instance : hir.classInstances()) {
    ++count;
    const std::string name = "class " + printer.print(instance.type);
    lang::RegionSubstitution substitution;
    if (!bindOwner(name, instance.id, substitution))
      continue;
    std::vector<lang::RegionType> open;
    std::vector<lang::SemanticType> expected;
    const lang::RegionScheme &scheme =
        semantics.regionScheme({Kind::Class, instance.declaration});
    for (const lang::SchemeMember &member : scheme.members)
      if (member.kind == lang::SchemeMember::Kind::Base)
        open.push_back(member.type);
    for (const lang::HirBaseInstance &base : instance.bases)
      expected.push_back(base.type);
    check(name, open, expected, substitution);
    open.clear();
    for (const lang::SchemeMember &member : scheme.members)
      if (member.kind == lang::SchemeMember::Kind::Field)
        open.push_back(member.type);
    const lang::RegionTypes fields =
        semantics.substituteRegionTypes(open, substitution, {}, fresh);
    if (fields.incomplete)
      report(name, *fields.incomplete);
  }
  for (const lang::HirLambda &instance : hir.lambdaInstances()) {
    ++count;
    const lang::RegionTypes type =
        semantics.freshRegionType(instance.type, fresh);
    if (type.incomplete)
      report("lambda " + printer.print(instance.type), *type.incomplete);
  }
  // Every intrinsic call must be able to say where its borrows go.
  const auto checkIntrinsics = [&](const std::string &name,
                                   const lang::HirBody &body) {
    for (const lang::HirValue &value : body.values) {
      if (value.intrinsic == lang::IntrinsicKind::None || value.constant)
        continue;
      ++count;
      lang::IntrinsicUse use{.kind = value.intrinsic};
      std::vector<lang::SemanticType> types = value.parameterTypes;
      // A move that the program does not write names no parameters.
      if (types.empty() && value.intrinsic == lang::IntrinsicKind::Move)
        for (const lang::HirValueId operand : value.operands)
          if (const lang::HirValue *found = body.findValue(operand))
            types.push_back(found->info.type);
      // A value's type leaves out the reference a call returns.
      types.push_back(
          value.borrowOrigin != lang::BorrowOriginKind::None &&
                  value.info.category == lang::ValueCategory::Place &&
                  value.info.type.kind != lang::SemanticType::Reference
              ? lang::SemanticType::referenceTo(value.info.type,
                                                value.borrowAccess)
              : value.info.type);
      std::optional<std::string> problem;
      for (const lang::SemanticType &type : types) {
        lang::RegionTypes described = semantics.freshRegionType(type, fresh);
        if (described.incomplete) {
          problem = *described.incomplete;
          break;
        }
        use.parameters.push_back(std::move(described.types.front()));
      }
      if (!problem) {
        use.result = std::move(use.parameters.back());
        use.parameters.pop_back();
        const lang::IntrinsicFlow flow =
            lang::describeIntrinsicFlow(semantics, use);
        problem = flow.incomplete;
        unverified += !flow.unverified.empty();
      }
      if (problem)
        report("an intrinsic call in " + name,
               std::to_string(static_cast<int>(value.intrinsic)) + ": " +
                   *problem);
    }
  };
  checkIntrinsics("the module", hir.module());
  for (const lang::HirFunctionInstance &instance : hir.functionInstances())
    if (const auto *info = semantics.model().findFunction(instance.declaration))
      checkIntrinsics(info->qualifiedName, instance.body);
  for (const lang::HirConstructorInstance &instance :
       hir.constructorInstances())
    checkIntrinsics("a constructor", instance.body);
  for (const lang::HirDestructorInstance &instance : hir.destructorInstances())
    checkIntrinsics("a destructor", instance.body);
  for (const lang::HirLambda &instance : hir.lambdaInstances())
    checkIntrinsics("a lambda", instance.body);
  return count;
}

} // namespace

int printRegionSchemes(const char *self,
                       const std::vector<std::string> &arguments) {
  bool library = false;
  bool incompleteOnly = false;
  bool instances = false;
  std::vector<fs::path> sources;
  for (const std::string &argument : arguments) {
    if (argument == "--all")
      library = true;
    else if (argument == "--incomplete")
      incompleteOnly = true;
    else if (argument == "--instances")
      incompleteOnly = instances = true;
    else
      sources.emplace_back(argument);
  }
  const auto layout = lang::driver::discoverToolchainLayout(self);
  const fs::path directory =
      fs::canonical(fs::temp_directory_path()) /
      ("gti-region-schemes-" + std::to_string(::getpid())) / "case";
  const auto parses = std::make_shared<lang::FrontendCache>();
  const auto preambles = std::make_shared<lang::SemanticPreambleCache>();
  std::size_t failures = 0;
  std::size_t declarations = 0;
  std::size_t incomplete = 0;
  std::size_t unverified = 0;
  // Analyzes one program with the schemes of its declarations reported.
  // `everywhere` includes those of the units it imports.
  const auto inspect = [&](const std::string &name,
                           lang::FrontendOptions options, bool everywhere,
                           const std::function<lang::FrontendResult(
                               const lang::Frontend &)> &analyze) {
    options.stopAfter =
        instances ? lang::FrontendPhase::Hir : lang::FrontendPhase::Semantics;
    options.toolingOccurrences = false;
    options.cache = parses;
    options.preambleCache = preambles;
    bool inspected = false;
    const std::size_t before = incomplete;
    options.inspectSemantics = [&](lang::SemanticVisitor &semantics,
                                   const lang::FrontendResult &program) {
      inspected = true;
      if (instances) {
        declarations +=
            checkSchemeInstances(semantics, program, incomplete, unverified);
        return;
      }
      for (const lang::SchemeOwner &owner : semantics.regionSchemeOwners(
               everywhere ? 0 : program.sourceGraph.entryUnit())) {
        const lang::RegionScheme &scheme = semantics.regionScheme(owner);
        ++declarations;
        incomplete += scheme.incomplete.has_value();
        const std::vector<std::string> problems =
            gti_test::judgeRegionChoice(scheme, semantics, semantics.model());
        incomplete += !problems.empty();
        for (const std::string &problem : problems)
          std::cout << "wrong region: " << problem << '\n';
        if (!problems.empty() && incompleteOnly)
          std::cout << lang::printRegionScheme(scheme, semantics.model());
        if (!incompleteOnly || scheme.incomplete)
          std::cout << lang::printRegionScheme(scheme, semantics.model());
      }
    };
    const lang::FrontendResult result = analyze(lang::Frontend(options));
    if (incomplete != before)
      std::cout << "in " << name << '\n';
    if (inspected)
      return;
    ++failures;
    std::cerr << name << ": not analyzed\n";
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << "  " << diagnostic.code << ": " << diagnostic.message
                << '\n';
  };
  // Every target of a project, as `gti check` resolves it. What its build
  // generates or compiles first must exist.
  const auto inspectProject = [&](const fs::path &root) {
    const auto facts = lang::driver::resolveProjectFacts(root);
    if (!facts.succeeded())
      throw std::runtime_error("the project does not resolve");
    for (const auto &target : facts.facts->targets()) {
      const std::string name = root.string() + ":" + target.name;
      const lang::driver::ProjectBuildRequest selected(
          root, target.name, facts.facts->defaultProfileName(),
          lang::TargetInfo::host(), {}, std::nullopt, {},
          lang::driver::RuntimeProfile::Hosted);
      std::optional<lang::driver::ProjectBuildPlan> plan;
      if (target.kind == lang::driver::ProjectTargetKind::Test) {
        auto tests = lang::driver::resolveProjectTests(selected);
        for (auto &candidate : tests.plans)
          if (candidate.targetName() == target.name)
            plan = std::move(candidate);
      } else {
        plan = lang::driver::resolveProjectBuild(selected).plan;
      }
      if (!plan) {
        ++failures;
        std::cerr << name << ": not analyzed\n  no build plan\n";
        continue;
      }
      const auto request =
          lang::driver::CompilationRequest(
              plan->entry(), layout.standardLibrary, plan->target(),
              plan->optimization(), plan->cppStandard(), plan->packageSources(),
              plan->configurationFlags(), {}, plan->warnings(),
              plan->debugInfo(), plan->packageWarnings(),
              plan->rawPointerAudit(), plan->programRequest(),
              plan->declaredConfigurationFlags(),
              plan->rawPointerAuditLibraryFindings())
              .withBackend(plan->backend())
              .withCompileLimits(plan->compileLimits());
      try {
        lang::driver::CompilationInputs inputs =
            plan->compiledImports().empty()
                ? lang::driver::loadCompilationInputs(request)
                : lang::driver::loadProjectLibraryInputs(
                      request, plan->compiledImports(), layout.runtimeLibrary,
                      nullptr)
                      .compilation;
        lang::FrontendOptions options{
            .target = request.target(),
            .configurationFlags = request.configurationFlags(),
            .declaredConfigurationFlags = request.declaredConfigurationFlags()};
        options.limits = request.compileLimits();
        options.program = request.program();
        inspect(name, options, true, [&](const lang::Frontend &frontend) {
          return frontend.analyzeLoaded(
              request.entry(), std::move(inputs.sourceGraph),
              std::move(inputs.sources), std::move(inputs.diagnostics),
              inputs.sourceValid);
        });
      } catch (const std::exception &error) {
        ++failures;
        std::cerr << name << ": not analyzed\n  " << error.what() << '\n';
      }
    }
  };
  for (const fs::path &source : sources) {
    std::error_code error;
    if (fs::is_directory(source, error)) {
      inspectProject(source);
      continue;
    }
    const TestFile test = parseTestFile(fs::absolute(source), source.string());
    fs::create_directories(directory, error);
    const Materialized files =
        materialize(test, directory, layout.standardLibrary);
    const lang::StandardLibraryLayout &standard =
        files.standardLibrary ? *files.standardLibrary : layout.standardLibrary;
    const auto profile = test.concurrent
                             ? lang::ExecutionProfile::Concurrent
                             : lang::ExecutionProfile::SingleThreaded;
    const lang::TargetInfo host = lang::TargetInfo::host();
    const std::optional<lang::TargetInfo> named =
        test.target.empty() ? host : lang::parseTargetTriple(test.target);
    const lang::driver::AnalysisConfiguration configuration(
        named.value_or(host), profile, lang::driver::RuntimeProfile::Hosted,
        test.defines);
    lang::FrontendOptions options{.target = configuration.target(),
                                  .configurationFlags =
                                      configuration.configurationFlags()};
    for (const auto &[name, value] : test.compileLimits)
      if (const auto *limit = lang::findCompileLimit(name))
        options.limits.*limit->field = value;
    inspect(
        source.string(), options, library, [&](const lang::Frontend &frontend) {
          return frontend.analyze(files.entry, std::nullopt,
                                  test.noPrelude
                                      ? std::vector<fs::path>{}
                                      : std::vector<fs::path>{standard.prelude},
                                  {}, {standard.root});
        });
    fs::remove_all(directory.parent_path(), error);
  }
  if (incompleteOnly)
    std::cout << "declarations " << declarations << ", incomplete "
              << incomplete << ", from untyped addresses " << unverified
              << ", judged written " << gti_test::regionChoiceCounts().written
              << " unwritten " << gti_test::regionChoiceCounts().unwritten
              << " results " << gti_test::regionChoiceCounts().results
              << " text from the receiver "
              << gti_test::regionChoiceCounts().textFromReceiver << " members "
              << gti_test::regionChoiceCounts().members << " substituted "
              << gti_test::regionChoiceCounts().substituted << '\n';
  return failures == 0 ? 0 : 1;
}

// `//@ format-stable`: the formatter reaches a fixed point in one pass and
// the formatted program checks like the original.
void Engine::checkFormatting(const TestFile &test, Outcome &outcome) {
  TestFile formatted = test;
  formatted.formatStable = false;
  // Snapshots and CHECK patterns describe the original text; the formatted
  // copy only has to check.
  formatted.snapshots.clear();
  formatted.checks.clear();
  std::string problems;
  try {
    const lang::Formatter formatter;
    for (Section &section : formatted.sections) {
      const std::string once = formatter.format(section.text);
      std::string twice = formatter.format(once);
      if (test.runnerFault == "format-drift")
        twice += "\n";
      if (once != twice)
        problems += "formatting " + section.name +
                    " is not idempotent (-first +second):\n" +
                    diff(once, twice);
      section.text = once;
    }
  } catch (const std::exception &exception) {
    problems += std::string("the formatter threw: ") + exception.what() + "\n";
  }
  if (problems.empty()) {
    // The copy is never blessed: it shares the original's path.
    const bool bless = state->options.bless;
    state->options.bless = false;
    const Outcome again = run(formatted);
    state->options.bless = bless;
    outcome.cpu += again.cpu;
    outcome.wall += again.wall;
    if (again.status != Status::Pass)
      problems += std::string("the formatted program does not check (") +
                  statusName(again.status) + "):\n" +
                  indent(again.detail, "    ");
  }
  if (!problems.empty()) {
    outcome.status = Status::Fail;
    outcome.detail = problems;
  }
}

Outcome Engine::run(const TestFile &given) {
  // --bless seeds a fail-mode test that has no `//~ ERROR` yet.
  TestFile seeded;
  if (state->options.bless && given.unannotatedFailMode) {
    seeded = given;
    std::erase_if(seeded.errors, [](const std::string &error) {
      return error.find("has no `//~ ERROR` expectation") != std::string::npos;
    });
  }
  const TestFile &test =
      state->options.bless && given.unannotatedFailMode ? seeded : given;
  Outcome outcome;
  if (!test.errors.empty()) {
    outcome.status = Status::Fail;
    for (const std::string &error : test.errors)
      outcome.detail += "invalid test: " + error + "\n";
    return outcome;
  }
  if (!hostAdmits(test)) {
    outcome.status = Status::Skip;
    return outcome;
  }
  const EngineOptions &options = state->options;
  // --package runs single-file run tests whose build options a project
  // profile can express; the others have no package form.
  PackageSplit split;
  if (options.package) {
    if (!modeRuns(test.mode) || !singleFile(test) ||
        !test.stdlibOverlay.empty() || !test.nativeArgs.empty() ||
        !test.target.empty() || !test.defines.empty() ||
        !test.compileLimits.empty() || test.rawPointerAudit != "off" ||
        test.noPrelude || !test.importDirectories.empty() ||
        !test.runnerFault.empty()) {
      outcome.status = Status::Skip;
      return outcome;
    }
    split = splitPackage(test.sections.front().text);
    if (!split.unsupported.empty()) {
      outcome.status = Status::Skip;
      return outcome;
    }
  }
  if (test.mode == Mode::Lsp || test.mode == Mode::LspTranscript)
    return runLsp(test);
  if (test.mode == Mode::Project)
    return runProject(test);
  const double limit = options.limits.forTest(test);
  const bool warm = state->warmGroups.contains(test.groupKey);

  // A stdlib overlay analyses its own library with private caches, so the
  // worker's shared preamble (and its LRU slots) stay with ordinary tests.
  lang::driver::FrontendReuse reuse =
      test.stdlibOverlay.empty()
          ? state->reuse
          : lang::driver::FrontendReuse{
                .parses = std::make_shared<lang::FrontendCache>(),
                .preambles = std::make_shared<lang::SemanticPreambleCache>()};
  // A single check has no later consumer to amortize building a semantic
  // preamble. Its normal frontend still parses and verifies the whole program.
  const bool singleCheck =
      options.preamble != EngineOptions::Preamble::Always &&
      test.singleUsePrefix && test.mode == Mode::CheckPass &&
      test.snapshots.empty() && test.stdlibOverlay.empty() &&
      !options.isolate && !options.bless;
  if (singleCheck || options.preamble == EngineOptions::Preamble::Never)
    reuse.preambles.reset();
  const auto requestFor = [&](const TestFile &file, const Materialized &files,
                              bool optimizationReport = false) {
    const lang::TargetInfo target =
        file.defines.empty() && file.target.empty()
            ? (file.concurrent ? state->concurrentTarget : state->target)
            : lang::driver::AnalysisConfiguration(
                  file.target.empty() ? lang::TargetInfo::host()
                                      : lang::parseTargetTriple(file.target)
                                            .value_or(lang::TargetInfo::host()),
                  file.concurrent ? lang::ExecutionProfile::Concurrent
                                  : lang::ExecutionProfile::SingleThreaded,
                  lang::driver::RuntimeProfile::Hosted, file.defines)
                  .target();
    lang::CompileLimitOverrides limits;
    for (const auto &[name, value] : file.compileLimits)
      limits.set(*lang::findCompileLimit(name), value);
    auto request =
        lang::driver::CompilationRequest(
            files.entry,
            files.standardLibrary.value_or(state->toolchain.standardLibrary),
            target,
            file.optimize ? lang::OptimizationLevel::O3
                          : lang::OptimizationLevel::O0,
            lang::CppStandard::Cpp23, {}, file.defines,
            lang::driver::OptimizationOutputRequest{.captureReport =
                                                        optimizationReport},
            {}, false, {},
            lang::parseRawPointerAuditMode(file.rawPointerAudit)
                .value_or(lang::RawPointerAuditMode::Off),
            {}, {}, file.rawPointerAuditLibraryFindings)
            .withCompileLimits(lang::resolveCompileLimits({}, limits))
            .withFrontendReuse(reuse);
    return file.requireFunctionDefinitions ? request.withDefinitionClosure()
                                           : request;
  };
  // The `gti` options and environment that reproduce the test's analysis.
  const auto gtiArguments = [&](const Materialized &files) {
    std::vector<std::string> argv;
    if (test.concurrent) {
      argv.push_back("--execution-profile");
      argv.push_back("concurrent");
    }
    for (const std::string &flag : test.defines) {
      argv.push_back("-D");
      argv.push_back(flag);
    }
    if (test.rawPointerAudit != "off")
      argv.push_back("--raw-pointer-audit=" + test.rawPointerAudit);
    if (test.rawPointerAuditLibraryFindings)
      argv.push_back("--raw-pointer-audit-library-findings");
    for (const auto &[name, value] : test.compileLimits) {
      argv.push_back("--" + name);
      argv.push_back(std::to_string(value));
    }
    Environment environment;
    if (files.standardLibrary)
      environment.emplace_back("GTI_STDLIB_PATH",
                               files.standardLibrary->root.string());
    return std::pair(argv, environment);
  };

  // `//@ snapshot:` outputs, after the test's other expectations passed.
  // Returns the failure text.
  const auto snapshots = [&](const Materialized &files, bool bless,
                             Outcome &result) {
    std::string problems;
    const auto compare = [&](Snapshot kind, const std::string &actual) {
      if (!test.checks.empty() &&
          (kind == Snapshot::LlvmIr || kind == Snapshot::OptimizationReport ||
           (kind == Snapshot::Mir && !hasSnapshot(test, Snapshot::LlvmIr) &&
            !hasSnapshot(test, Snapshot::OptimizationReport)))) {
        for (const std::string &problem : matchChecks(test.checks, actual))
          problems += problem + "\n";
        return;
      }
      bool blessed = false;
      problems += compareSnapshot(test, kind, actual, bless, blessed);
      if (blessed)
        result.blessed.push_back(snapshotPath(test, kind).string());
    };
    for (const Snapshot kind : test.snapshots) {
      if (kind == Snapshot::Format) {
        const lang::Formatter formatter;
        std::string formatted;
        for (const Section &section : test.sections) {
          if (test.sections.size() > 1 || section.firstLine != 1)
            formatted += "// --- " + section.name + "\n";
          formatted += section.name.ends_with(".gti")
                           ? formatter.format(section.text)
                           : section.text;
        }
        compare(kind, formatted);
      } else if (kind == Snapshot::Diagnostics) {
        const fs::path entry =
            files.entry.lexically_relative(state->caseDirectory);
        // As --isolate: --emit-mir unless the definition closure is needed.
        std::vector<std::string> argv{options.gti.string(),
                                      "--color=never",
                                      "--progress",
                                      "never",
                                      entry.string(),
                                      "-o",
                                      "snapshot"};
        if (!modeBuilds(test.mode) && !test.requireFunctionDefinitions)
          argv.push_back("--emit-mir");
        const auto [extra, environment] = gtiArguments(files);
        argv.insert(argv.end(), extra.begin(), extra.end());
        const ProcessRun process =
            runProcess(argv, std::nullopt, limit + options.limits.coldAllowance,
                       4 * (limit + options.limits.coldAllowance),
                       state->caseDirectory, environment);
        if (!process.started || process.timedOut || process.signal != 0) {
          problems += "snapshot diagnostics: gti did not finish (" +
                      std::string(process.timedOut ? "timeout" : "crash") +
                      ")\n";
          continue;
        }
        // Only the diagnostics, without the summary line.
        std::string rendered;
        for (const std::string &line : lines(process.err))
          if (line.rfind("Diagnostics: ", 0) != 0)
            rendered += line + "\n";
        if (rendered.empty())
          problems += "snapshot diagnostics: gti reported no diagnostics\n";
        else
          compare(kind,
                  normalizeRendered(rendered, state->caseDirectory,
                                    state->toolchain.standardLibrary.root));
      } else if (kind == Snapshot::Mir) {
        std::string selected;
        std::string error;
        std::set<std::string> sources;
        for (const auto &[path, name] : files.sections)
          sources.insert(path);
        CheckBackend backend;
        backend.inspect = [&](const lang::LoweredProgram &program) {
          selected = selectMir(program, test.mirFunctions, sources, error);
        };
        const lang::driver::CompilationResult mir =
            lang::driver::compileWithBackend(requestFor(test, files), backend);
        if (mir.status != lang::driver::CompilationStatus::Success)
          problems += "snapshot mir: the program did not reach verified MIR\n";
        else if (!error.empty())
          problems += "snapshot mir: " + error;
        else
          compare(kind, selected);
      } else if (kind == Snapshot::OptimizationReport) {
        // The optimizer's remarks (`gti --optimization-remarks`), the text
        // form of the --optimization-report data.
        CheckBackend backend;
        const lang::driver::CompilationResult compiled =
            lang::driver::compileWithBackend(requestFor(test, files, true),
                                             backend);
        if (compiled.status != lang::driver::CompilationStatus::Success ||
            !compiled.optimizationReport)
          problems += "snapshot optimization-report: the program did not "
                      "reach the optimizer\n";
        else
          compare(kind,
                  lang::formatOptimizationRemarks(*compiled.optimizationReport,
                                                  test.optimize ? "O3" : "O0"));
      } else if (kind == Snapshot::LlvmIr) {
        std::string ir;
        if (options.isolate) {
          std::vector<std::string> argv{options.gti.string(),
                                        "--color=never",
                                        files.entry.string(),
                                        test.optimize ? "-O3" : "-O0",
                                        "--emit-llvm",
                                        "-o",
                                        "case.ll"};
          const auto [extra, environment] = gtiArguments(files);
          argv.insert(argv.end(), extra.begin(), extra.end());
          const ProcessRun process = runProcess(
              argv, std::nullopt, limit + options.limits.coldAllowance,
              4 * (limit + options.limits.coldAllowance), state->caseDirectory,
              environment);
          if (process.exitCode == 0)
            ir = readFile(state->caseDirectory / "case.ll").value_or("");
          else
            problems += "snapshot llvm-ir: gti --emit-llvm failed\n" +
                        indent(tail(process.err, 20), "    ");
        } else {
          const lang::driver::CompilationResult emitted =
              lang::driver::compileToLlvmIr(requestFor(test, files));
          if (emitted.succeeded())
            ir = emitted.artifact->contents;
          else
            problems += "snapshot llvm-ir: LLVM IR emission failed: " +
                        emitted.backendFailureDetails.value_or(
                            emitted.diagnostics.empty()
                                ? std::string("(no detail)")
                                : emitted.diagnostics.front().message) +
                        "\n";
        }
        std::map<std::string, std::string> sources;
        for (const Section &section : test.sections)
          sources[(state->caseDirectory / section.name).string()] =
              section.text;
        if (!ir.empty())
          compare(kind, annotateLlvmIr(ir, sources,
                                       state->caseDirectory.string() + "/"));
      }
    }
    return problems;
  };

  const auto attempt = [&](bool bless) {
    Outcome result;
    const double cpuStart = totalCpu();
    const double wallStart = wallSeconds();
    const std::size_t storesBefore = state->reuse.preambles->stats().stores;
    if (!options.isolate)
      limitCpu(cpuSeconds(RUSAGE_SELF) + limit +
               (warm ? 0.0 : options.limits.coldAllowance) + 1.0);

    const Materialized files = materialize(test, state->caseDirectory,
                                           state->toolchain.standardLibrary);
    Compiled compiled;
    if (!files.failure.empty())
      compiled.internalFailure = "stdlib-overlay: " + files.failure;
    if (test.runnerFault == "crash")
      std::raise(SIGSEGV);
    if (test.runnerFault == "spin") {
      volatile unsigned long spin = 0;
      while (true)
        spin = spin + 1;
    }
    if (test.runnerFault == "hang")
      while (true)
        pause();
    if (test.runnerFault == "three-quarters") {
      // Passes, using three quarters of its limit (the --changed budget).
      volatile unsigned long spin = 0;
      while (totalCpu() - cpuStart < 0.75 * limit)
        spin = spin + 1;
    }
    try {
      if (test.runnerFault == "throw")
        throw std::runtime_error("injected runner fault");
      if (compiled.internalFailure) {
      } else if (options.package) {
        bool timedOut = false;
        buildPackage(compiled, test, split, options, state->caseDirectory,
                     limit, {}, state->toolchain.standardLibrary.root,
                     timedOut);
        if (timedOut) {
          result.status = Status::Timeout;
          result.detail = "gti build exceeded its limit\n";
        }
      } else if (test.runnerFault == "ice") {
        compiled.internalFailure =
            "GTI-B0001 at main.gti:1: Internal compiler error: injected";
      } else if (modeParses(test.mode)) {
        parseOnly(compiled, files, test);
      } else if (modeAnalyzes(test.mode)) {
        // In-process even under --isolate: `gti` has no semantic-only stop.
        const lang::driver::CompilationRequest request =
            requestFor(test, files);
        lang::FrontendOptions frontend{
            .target = request.target(),
            .configurationFlags = request.configurationFlags(),
            .declaredConfigurationFlags = request.declaredConfigurationFlags(),
            .stopAfter = lang::FrontendPhase::Semantics,
            .toolingOccurrences = false};
        frontend.rawPointerAudit = request.rawPointerAudit();
        frontend.reportLibraryAuditFindings =
            request.rawPointerAuditLibraryFindings();
        frontend.limits = request.compileLimits();
        frontend.program = request.program();
        frontend.cache = request.frontendReuse().parses;
        frontend.preambleCache = request.frontendReuse().preambles;
        const lang::StandardLibraryLayout &library = request.standardLibrary();
        const lang::FrontendResult analysis = lang::Frontend(frontend).analyze(
            files.entry, std::nullopt,
            test.noPrelude ? std::vector<fs::path>{}
                           : std::vector<fs::path>{library.prelude},
            {}, {library.root});
        collect(compiled, files, analysis.diagnostics);
        compiled.succeeded = analysis.sourceValid && analysis.syntaxValid &&
                             analysis.semanticValid;
      } else if (options.isolate && files.cSources.empty() &&
                 test.target.empty()) {
        // (Direct `gti` has no --target; target tests stay in-process.)
        // `gti main.gti -- helper.cpp ...` builds C++ sections as the command
        // line does; C sections need a project (`c-sources`), so a test with
        // them builds in-process even under --isolate.
        std::vector<std::string> argv{options.gti.string(), "--color=never",
                                      files.entry.string(),
                                      test.optimize ? "-O3" : "-O0"};
        const auto [extra, environment] = gtiArguments(files);
        argv.insert(argv.end(), extra.begin(), extra.end());
        // `gti --emit-mir` analyses without the definition closure; a test
        // that requires it builds instead.
        const bool emitMir =
            !modeBuilds(test.mode) && !test.requireFunctionDefinitions;
        const fs::path output =
            state->caseDirectory / (emitMir ? "case.mir" : "case");
        if (emitMir)
          argv.push_back("--emit-mir");
        argv.push_back("-o");
        argv.push_back(output.string());
        if (!files.cppSources.empty() || !test.nativeArgs.empty()) {
          argv.push_back("--");
          for (const fs::path &source : files.cppSources)
            argv.push_back(source.string());
          argv.insert(argv.end(), test.nativeArgs.begin(),
                      test.nativeArgs.end());
        }
        const ProcessRun process =
            runProcess(argv, std::nullopt, limit + options.limits.coldAllowance,
                       4 * (limit + options.limits.coldAllowance),
                       state->caseDirectory, environment);
        collectRendered(compiled, files, process.err);
        if (process.timedOut) {
          result.status = Status::Timeout;
          result.detail = "gti exceeded its limit\n";
        } else if (process.exitCode == 0) {
          compiled.succeeded = true;
          compiled.executable = output;
        } else if (process.exitCode != 65 && !compiled.internalFailure) {
          compiled.internalFailure =
              "gti exited with " +
              (process.signal ? "signal " + std::to_string(process.signal)
                              : "status " + std::to_string(process.exitCode)) +
              "\n" + tail(process.err, 20);
        }
      } else {
        const lang::driver::CompilationRequest request =
            requestFor(test, files);
        if (!modeBuilds(test.mode)) {
          CheckBackend backend;
          const lang::driver::CompilationResult result =
              lang::driver::compileWithBackend(request, backend);
          collectCompilation(compiled, files, result);
          compiled.succeeded =
              result.status == lang::driver::CompilationStatus::Success;
        } else {
          const fs::path output = state->caseDirectory / "case";
          // C/C++ sections are a project's native sources (`c-sources`,
          // `cpp-sources`) with the case directory as an include directory;
          // native-args are what `gti ... --` forwards.
          lang::driver::NativeInputs native;
          native.cSources = files.cSources;
          native.cppSources = files.cppSources;
          if (!files.cSources.empty() || !files.cppSources.empty())
            native.includeDirectories.push_back(state->caseDirectory);
          // A C++ file after `gti ... --` is compiled with the forwarded
          // arguments, so the C++ sections are too.
          native.compilerArguments = test.nativeArgs;
          native.trailingArguments = test.nativeArgs;
          lang::driver::ToolchainLayout toolchain = state->toolchain;
          if (files.standardLibrary)
            toolchain.standardLibrary = *files.standardLibrary;
          const lang::driver::ExecutableBuildResult build =
              lang::driver::buildExecutable(
                  lang::driver::ExecutableBuildRequest(
                      request
                          .withBackend(lang::BackendKind::Llvm)
                          // The driver admits instrumentation only with
                          // structured native inputs, so native-args tests
                          // build uninstrumented.
                          .withLlvmInstrumentation(
                              test.nativeArgs.empty()
                                  ? options.instrumentation
                                  : lang::LlvmInstrumentationMode::None),
                      toolchain, state->caseDirectory / "case.o", output,
                      lang::driver::discoverNativeCompiler(), std::move(native),
                      false, false, false, std::nullopt,
                      files.cSources.empty()
                          ? std::nullopt
                          : std::optional(lang::driver::discoverCCompiler())));
          collectCompilation(compiled, files, build.compilation);
          if (build.succeeded()) {
            compiled.succeeded = true;
            compiled.executable = output;
          } else if (build.status != lang::driver::ExecutableBuildStatus::
                                         CompilationFailure &&
                     !compiled.internalFailure) {
            std::string detail = build.driverDiagnostic.value_or("");
            for (const auto &c : build.cCompilations)
              if (c.process.exitCode != 0)
                detail += "\n" + c.source.filename().string() + ":\n" +
                          tail(c.process.output, 20);
            for (const auto &cpp : build.cppCompilations)
              if (cpp.process.exitCode != 0)
                detail += "\n" + cpp.source.filename().string() + ":\n" +
                          tail(cpp.process.output, 20);
            if (build.nativeProcess)
              detail += "\n" + tail(build.nativeProcess->output, 20);
            const bool sections =
                std::any_of(
                    build.cCompilations.begin(), build.cCompilations.end(),
                    [](const auto &c) { return c.process.exitCode != 0; }) ||
                std::any_of(
                    build.cppCompilations.begin(), build.cppCompilations.end(),
                    [](const auto &c) { return c.process.exitCode != 0; });
            if (!detail.empty() && detail.front() == '\n')
              detail.erase(0, 1);
            if (sections)
              compiled.nativeFailure =
                  normalizeRendered(detail, state->caseDirectory,
                                    state->toolchain.standardLibrary.root);
            else
              compiled.internalFailure = "native build failed: " + detail;
          }
        }
      }
    } catch (const std::exception &exception) {
      compiled.internalFailure =
          std::string("exception escaped the compiler: ") + exception.what();
    } catch (...) {
      compiled.internalFailure =
          "a non-standard exception escaped the compiler";
    }
    if (!options.isolate)
      limitCpu(0);

    if (result.status == Status::Timeout) {
      // Reported below with the time.
    } else if (compiled.nativeFailure) {
      result.status = Status::Fail;
      result.detail = "a C/C++ section did not compile:\n" +
                      indent(*compiled.nativeFailure, "    ");
    } else if (compiled.packageFailure) {
      result.status = Status::Fail;
      result.detail = "as a package, the program did not build:\n" +
                      indent(*compiled.packageFailure, "    ");
    } else if (compiled.internalFailure) {
      result.status = Status::Ice;
      result.detail = "internal compiler error (never blessable):\n" +
                      indent(*compiled.internalFailure, "    ");
    } else {
      // A package build's diagnostics name its own files; the single-file
      // run checks them.
      std::vector<std::string> problems =
          options.package ? std::vector<std::string>()
                          : compareDiagnostics(test, compiled.diagnostics);
      bool missingNote = false;
      for (const auto &needle :
           options.package ? std::vector<std::string>() : test.diagnosticNotes)
        if (std::none_of(compiled.diagnosticNotes.begin(),
                         compiled.diagnosticNotes.end(), [&](const auto &note) {
                           return note.find(needle) != std::string::npos;
                         })) {
          problems.push_back("expected: diagnostic note containing \"" +
                             needle + "\"");
          missingNote = true;
        }
      if (modeFails(test.mode) && compiled.succeeded)
        problems.insert(problems.begin(),
                        "the program compiled without errors");
      const bool errors =
          std::any_of(compiled.diagnostics.begin(), compiled.diagnostics.end(),
                      [](const LocatedDiagnostic &d) {
                        return d.severity == Severity::Error;
                      });
      // Bless never changes a test's declared proof level: an explicit
      // check-pass, build-pass or run test that now errors stays failing.
      const bool blessable = !missingNote && !(errors && test.modeExplicit &&
                                               !modeFails(test.mode));
      if (!problems.empty()) {
        const std::string text =
            bless && blessable ? blessAnnotations(test, compiled.diagnostics)
                               : std::string();
        const bool directivesKept =
            !bless || options.blessDirectives ||
            directiveLines(text) ==
                directiveLines(readFile(test.path).value_or(""));
        if (bless && blessable && directivesKept) {
          writeFile(test.path, text);
          result.blessed.push_back(test.display);
        } else if (bless && blessable) {
          result.status = Status::Fail;
          for (const std::string &problem : problems)
            result.detail += problem + "\n";
          result.detail += "not blessed: it would change `//@` lines; review "
                           "and rerun with --bless --bless-directives\n";
        } else {
          result.status = Status::Fail;
          for (const std::string &problem : problems)
            result.detail += problem + "\n";
          if (bless)
            result.detail += std::string("not blessed: a ") +
                             modeName(test.mode) +
                             " test cannot expect errors\n";
        }
      } else if (modeRuns(test.mode) && compiled.succeeded) {
        // One execution per revision (or exactly one); every failing
        // revision's problems are reported, prefixed with its name.
        for (const RunSpec &run : test.runs) {
          if (result.status == Status::Timeout)
            break;
          const std::string label =
              run.revision.empty() ? "" : "[" + run.revision + "] ";
          const double remaining =
              std::max(0.5, limit - (totalCpu() - cpuStart));
          std::vector<std::string> argv{compiled.executable.string()};
          argv.insert(argv.end(), run.args.begin(), run.args.end());
          ProcessRun program = runProcess(
              argv, run.stdinText, remaining, 4 * limit, state->caseDirectory,
              run.env, run.stdinFile, run.stdoutClosed);
          if (options.package) {
            program.out = packagePaths(program.out);
            program.err = packagePaths(program.err);
          }
          std::string expectedOut;
          if (run.stdoutFile)
            expectedOut = readFile(*run.stdoutFile).value_or("");
          else
            for (const std::string &line : run.stdoutLines)
              expectedOut += line + "\n";
          std::vector<std::string> problems;
          if (!program.started) {
            problems.push_back("could not start the program");
          } else if (program.timedOut) {
            result.status = Status::Timeout;
            result.detail = label + "the program exceeded its limit\n";
          } else if (run.exitSignal) {
            if (program.signal != *run.exitSignal) {
              problems.push_back("expected: terminated by " +
                                 signalText(*run.exitSignal));
              problems.push_back(
                  "actual:   " +
                  (program.signal != 0
                       ? "terminated by " + signalText(program.signal)
                       : "exit code " + std::to_string(program.exitCode)));
            }
          } else if (program.signal != 0) {
            problems.push_back("actual:   terminated by " +
                               signalText(program.signal));
          } else if (run.mode == Mode::RunPass && program.exitCode != 0) {
            problems.push_back("expected: exit code 0");
            problems.push_back("actual:   exit code " +
                               std::to_string(program.exitCode));
          } else if (run.mode == Mode::RunFail && run.exitCode &&
                     program.exitCode != *run.exitCode) {
            problems.push_back("expected: exit code " +
                               std::to_string(*run.exitCode));
            problems.push_back("actual:   exit code " +
                               std::to_string(program.exitCode));
          } else if (run.mode == Mode::RunFail && program.exitCode == 0) {
            problems.push_back("expected: a non-zero exit code");
            problems.push_back("actual:   exit code 0");
          }
          if (run.stderrEmpty && !program.err.empty())
            problems.push_back("expected: empty stderr");
          if (!run.stderrLines.empty()) {
            std::string expectedErr;
            for (const std::string &line : run.stderrLines)
              expectedErr += line + "\n";
            if (program.err != expectedErr)
              problems.push_back("expected: stderr exactly\n" +
                                 indent(expectedErr, "    "));
          }
          for (const std::string &needle : run.stderrContains)
            if (program.err.find(needle) == std::string::npos)
              problems.push_back("expected: stderr containing \"" + needle +
                                 "\"");
          const bool stdoutDiffers = program.started && !program.timedOut &&
                                     program.out != expectedOut;
          if (result.status == Status::Timeout) {
          } else if (stdoutDiffers && problems.empty() && bless &&
                     !options.blessDirectives) {
            // `//@ stdout:` lines are directives: without
            // --bless-directives, output goes to the sibling file, and
            // inline expectations stay as written.
            if (run.hasInlineStdout) {
              result.status = Status::Fail;
              result.detail +=
                  label + "stdout differs (-expected +actual):\n" +
                  diff(expectedOut, program.out) + label +
                  "not blessed: the expected output is `//@ stdout:` "
                  "lines; rerun with --bless --bless-directives\n";
            } else {
              const fs::path stdoutPath =
                  stdoutPathFor(test.path, run.revision);
              if (program.out.empty())
                fs::remove(stdoutPath);
              else
                writeFile(stdoutPath, program.out);
              result.blessed.push_back(stdoutPath.string());
            }
          } else if (stdoutDiffers && problems.empty() && bless) {
            // NUL, other control bytes and invalid UTF-8 cannot be written
            // as `//@ stdout:` lines; they go to the sibling file.
            const bool inlineFits =
                !run.stdoutFile && lines(program.out).size() <= 8 &&
                (program.out.empty() || program.out.back() == '\n') &&
                inlineSafe(program.out);
            const fs::path stdoutPath = stdoutPathFor(test.path, run.revision);
            bool trailingSpace = false;
            for (const std::string &line : lines(program.out))
              trailingSpace =
                  trailingSpace ||
                  (!line.empty() &&
                   std::isspace(static_cast<unsigned char>(line.back())));
            if (program.out.empty()) {
              if (run.stdoutFile)
                fs::remove(*run.stdoutFile);
              if (run.hasInlineStdout)
                writeFile(test.path, blessInlineStdout(test, "", run.revision));
            } else if (inlineFits && !trailingSpace) {
              writeFile(test.path,
                        blessInlineStdout(test, program.out, run.revision));
            } else {
              writeFile(stdoutPath, program.out);
              if (run.hasInlineStdout)
                writeFile(test.path, blessInlineStdout(test, "", run.revision));
            }
            if (std::find(result.blessed.begin(), result.blessed.end(),
                          test.display) == result.blessed.end())
              result.blessed.push_back(test.display);
          } else if (stdoutDiffers || !problems.empty()) {
            result.status = Status::Fail;
            for (const std::string &problem : problems)
              result.detail += label + problem + "\n";
            if (stdoutDiffers)
              result.detail += label + "stdout differs (-expected +actual):\n" +
                               diff(expectedOut, program.out);
            if (!problems.empty() && !program.err.empty())
              result.detail +=
                  label + "stderr:\n" + indent(tail(program.err, 20), "    ");
          }
        }
      }
    }
    // The client compiles a package's generic instances itself; any other
    // body of the library that it compiles is one the package did not
    // precompile. Their number is compared between runs (--package-compare);
    // a library compiled only as source fails.
    if (options.package && compiled.succeeded) {
      static const std::regex compiledFromSource(
          "compiled ([0-9]+) non-generic package bodies from source");
      static const std::regex sourceInterface(
          "gti: using source interface for ([^\\n]*)");
      std::smatch found;
      result.packageSourceBodies =
          std::regex_search(compiled.packageReport, found, compiledFromSource)
              ? std::stol(found[1].str())
              : 0;
      if (std::regex_search(compiled.packageReport, found, sourceInterface) &&
          result.status == Status::Pass) {
        result.status = Status::Fail;
        result.detail += "as a package, the library was not compiled (" +
                         found[1].str() +
                         "): its users compile all of it from source\n";
      }
    }
    if (result.status == Status::Pass && !compiled.internalFailure &&
        !options.package && !test.snapshots.empty()) {
      const std::string problems = snapshots(files, bless, result);
      if (!problems.empty()) {
        result.status = Status::Fail;
        result.detail += problems;
      }
    }
    result.cpu = totalCpu() - cpuStart;
    result.wall = wallSeconds() - wallStart;
    result.cold = state->reuse.preambles->stats().stores != storesBefore;
    return result;
  };

  outcome = attempt(options.bless);
  // The budget is for a warm check. If a standalone pass exceeds it, run
  // the original shared-cache path, including its warm measurement below.
  if (singleCheck && options.preamble != EngineOptions::Preamble::Never &&
      outcome.status == Status::Pass &&
      outcome.cpu > limit * options.budgetFraction) {
    reuse.preambles = state->reuse.preambles;
    outcome = attempt(false);
  }
  // Rendered snapshots quote the test's lines: once bless has rewritten the
  // file (annotations, inline stdout), they are blessed again from the new
  // text, so one --bless leaves a passing test.
  if (options.bless && !test.snapshots.empty() &&
      std::find(outcome.blessed.begin(), outcome.blessed.end(), test.display) !=
          outcome.blessed.end()) {
    TestFile rewritten = parseTestFile(test.path, test.display);
    rewritten.optimize = test.optimize;
    if (rewritten.errors.empty()) {
      Outcome second = run(rewritten);
      for (const std::string &file : outcome.blessed)
        if (std::find(second.blessed.begin(), second.blessed.end(), file) ==
            second.blessed.end())
          second.blessed.push_back(file);
      return second;
    }
  }
  // The limit applies to warm execution: a case that paid for analysing a
  // standard-library prefix is measured again once that prefix is cached.
  // The verdict stays the first run's.
  if (!options.isolate && outcome.cold &&
      outcome.cpu > limit * options.budgetFraction &&
      outcome.status != Status::Timeout) {
    const Outcome warmRun = attempt(false);
    outcome.cpu = warmRun.cpu;
    outcome.wall = warmRun.wall;
    outcome.cold = false;
  }
  outcome.inProcess =
      options.isolate &&
      (modeParses(test.mode) || modeAnalyzes(test.mode) ||
       !test.target.empty() || hasSnapshot(test, Snapshot::Mir) ||
       hasSnapshot(test, Snapshot::OptimizationReport) ||
       std::any_of(test.sections.begin(), test.sections.end(),
                   [](const Section &section) {
                     return nativeKind(section.name) == NativeKind::C;
                   }));
  if (outcome.status != Status::Skip)
    state->warmGroups.insert(test.groupKey);
  if (test.formatStable && outcome.status == Status::Pass && !options.package)
    checkFormatting(test, outcome);
  // `//@ package-fails:` records a known failure of the package form, and
  // is removed once the form passes.
  if (options.package && !test.packageFails.empty()) {
    if (outcome.status == Status::Pass) {
      outcome.status = Status::Fail;
      outcome.detail = "passes as a package now: remove `//@ package-fails: " +
                       test.packageFails + "`\n";
    } else if (outcome.status == Status::Fail ||
               outcome.status == Status::Ice) {
      outcome.status = Status::Pass;
      outcome.detail.clear();
    }
  }
  if (!options.isolate && outcome.cpu > limit &&
      (outcome.status == Status::Pass || outcome.status == Status::Fail)) {
    outcome.status = Status::Timeout;
    outcome.detail = "over the CPU limit: " + std::to_string(outcome.cpu) +
                     " s > " + std::to_string(limit) + " s\n" + outcome.detail;
  }
  return outcome;
}

} // namespace gti_test
