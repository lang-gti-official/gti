#include "../driver/procedural_worker.h"
#include "build_progress.h"
#include "compiler_heap.h"
#include "gti/background_release.h"
#include "gti/bindgen/bindgen.h"
#include "gti/build_inputs.h"
#include "gti/diagnostic.h"
#include "gti/driver/artifact.h"
#include "gti/driver/bindgen_import.h"
#include "gti/driver/build.h"
#include "gti/driver/build_memo.h"
#include "gti/driver/build_report.h"
#include "gti/driver/build_script.h"
#include "gti/driver/compilation.h"
#include "gti/driver/compiled_scalar_library.h"
#include "gti/driver/dependencies.h"
#include "gti/driver/documentation_html.h"
#include "gti/driver/install.h"
#include "gti/driver/macos_bundle.h"
#include "gti/driver/native_toolchain.h"
#include "gti/driver/package_documentation.h"
#include "gti/driver/process.h"
#include "gti/driver/project.h"
#include "gti/driver/project_facts.h"
#include "gti/driver/project_records.h"
#include "gti/driver/registry.h"
#include "gti/driver/registry_shelf.h"
#include "gti/driver/test_runner.h"
#include "gti/driver/workspace.h"
#include "gti/executable_path.h"
#include "gti/frontend.h"
#include "gti/function_contracts.h"
#include "gti/module_name.h"
#include "gti/region_check.h"
#include "gti/source_prefetch.h"
#include "gti/support.h"
#include "gti/target.h"
#include "gti/work_census.h"
#include "project_presentation.h"
#include "registry_input.h"
#include "terminal_style.h"

#include <llvm/Support/ConvertUTF.h>
#include <llvm/Support/Unicode.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace {

#if !defined(GTI_VERSION)
#define GTI_VERSION "0.1.0"
#endif

constexpr std::string_view version = GTI_VERSION;
lang::cli::TerminalStyle terminalStyle;
using lang::cli::Style;
std::optional<std::string> runtimeColorOverride;
lang::cli::ProgressMode progressMode = lang::cli::ProgressMode::Auto;
bool progressSelected = false;

lang::driver::ToolchainLayout cliToolchainLayout(const char *driver) {
  auto layout = lang::driver::discoverToolchainLayout(driver);
  layout.standardLibrary.useInstalledBundles = true;
  return layout;
}

volatile std::sig_atomic_t testInterruptSignal = 0;
void recordTestInterrupt(int signal) { testInterruptSignal = signal; }
class TestInterruptScope {
  using Handler = void (*)(int);
  Handler previousInterrupt;
  Handler previousTerminate;
#if defined(SIGPIPE)
  Handler previousPipe;
#endif
public:
  TestInterruptScope() {
    testInterruptSignal = 0;
    previousInterrupt = std::signal(SIGINT, recordTestInterrupt);
    previousTerminate = std::signal(SIGTERM, recordTestInterrupt);
#if defined(SIGPIPE)
    previousPipe = std::signal(SIGPIPE, recordTestInterrupt);
#endif
  }
  ~TestInterruptScope() {
    if (previousInterrupt != SIG_ERR)
      std::signal(SIGINT, previousInterrupt);
    if (previousTerminate != SIG_ERR)
      std::signal(SIGTERM, previousTerminate);
#if defined(SIGPIPE)
    if (previousPipe != SIG_ERR)
      std::signal(SIGPIPE, previousPipe);
#endif
  }
};

std::vector<std::pair<std::string, std::string>> programColorEnvironment() {
  if (runtimeColorOverride) {
    return {{"GTI_COLOR", *runtimeColorOverride}};
  }
  return {};
}

// Called only at option boundaries, never for another option's operand or
// arguments following '--'. Explicit CLI policy overrides NO_COLOR.
enum class ColorArgument { NotColor, Accepted, Invalid };
ColorArgument parseColorArgument(int argc, char *argv[], int &index) {
  const std::string_view argument = argv[index];
  std::string_view value;
  if (argument == "--color") {
    if (++index >= argc) {
      std::cerr << "gti: --color requires auto, always, or never\n";
      return ColorArgument::Invalid;
    }
    value = argv[index];
  } else if (argument.starts_with("--color=")) {
    value = argument.substr(8);
  } else {
    return ColorArgument::NotColor;
  }
  if (!terminalStyle.setMode(value)) {
    std::cerr << "gti: invalid --color value '" << value
              << "'; expected auto, always, or never\n";
    return ColorArgument::Invalid;
  }
  runtimeColorOverride = value;
  return ColorArgument::Accepted;
}

ColorArgument parseProgressArgument(int argc, char *argv[], int &index) {
  const std::string_view argument = argv[index];
  std::string_view value;
  if (argument == "--progress") {
    if (++index >= argc) {
      std::cerr << "gti: --progress requires auto, plain, or never\n";
      return ColorArgument::Invalid;
    }
    value = argv[index];
  } else if (argument.starts_with("--progress=")) {
    value = argument.substr(11);
  } else {
    return ColorArgument::NotColor;
  }
  if (value == "auto") {
    progressMode = lang::cli::ProgressMode::Auto;
  } else if (value == "plain") {
    progressMode = lang::cli::ProgressMode::Plain;
  } else if (value == "never") {
    progressMode = lang::cli::ProgressMode::Never;
  } else {
    std::cerr << "gti: invalid --progress value '" << value
              << "'; expected auto, plain, or never\n";
    return ColorArgument::Invalid;
  }
  progressSelected = true;
  return ColorArgument::Accepted;
}

// `--<limit> <n>` or `--<limit>=<n>` for every CompileLimits entry. Each limit
// may be given once; a value outside its range is rejected, never clamped.
enum class LimitArgument { NotLimit, Accepted, Invalid };
LimitArgument parseLimitArgument(int argc, char *argv[], int &index,
                                 lang::CompileLimitOverrides &overrides) {
  const std::string_view argument = argv[index];
  if (!argument.starts_with("--"))
    return LimitArgument::NotLimit;
  const std::string_view spelling = argument.substr(2);
  const std::size_t equals = spelling.find('=');
  const lang::CompileLimitInfo *limit =
      lang::findCompileLimit(spelling.substr(0, equals));
  if (limit == nullptr)
    return LimitArgument::NotLimit;
  const std::string flag = "--" + std::string(limit->key);
  std::string_view value;
  if (equals != std::string_view::npos) {
    value = spelling.substr(equals + 1);
  } else if (++index >= argc) {
    std::cerr << "gti: missing count after " << flag << '\n';
    return LimitArgument::Invalid;
  } else {
    value = argv[index];
  }
  if (overrides.find(*limit)) {
    std::cerr << "gti: " << flag << " may be specified only once\n";
    return LimitArgument::Invalid;
  }
  std::string error;
  const auto parsed = lang::parseCompileLimitValue(*limit, value, error);
  if (!parsed) {
    std::cerr << "gti: invalid " << flag << ": " << error << '\n';
    return LimitArgument::Invalid;
  }
  overrides.set(*limit, *parsed);
  return LimitArgument::Accepted;
}

struct Options {
  std::optional<unsigned> codegenUnits;
  std::optional<unsigned> codegenThreads;

  lang::LlvmCodegenUnits codegenPolicy() const {
    return {codegenUnits.value_or(1), codegenThreads.value_or(0)};
  }

  std::optional<lang::RawPointerAuditMode> rawPointerAudit;
  lang::CompileLimitOverrides compileLimits;
  std::optional<bool> rawPointerAuditLibraryFindings;
  std::filesystem::path input;
  std::filesystem::path output;
  std::optional<std::string> cxx;
  std::optional<std::filesystem::path> timeTrace;
  std::optional<std::filesystem::path> dumpMirBefore;
  std::optional<std::filesystem::path> dumpMirAfter;
  std::optional<std::filesystem::path> optimizationReport;
  std::optional<std::filesystem::path> buildReport;
  std::vector<std::string> compilerArguments;
  lang::ConfigurationFlags configurationFlags;
  std::vector<std::string> disabledWarnings;
  lang::BackendKind backend = lang::BackendKind::Cpp;
  lang::CppStandard standard = lang::CppStandard::Cpp23;
  lang::OptimizationLevel optimization = lang::OptimizationLevel::O0;
  lang::ExecutionProfile executionProfile =
      lang::ExecutionProfile::SingleThreaded;
  bool executionProfileSelected = false;
  bool backendSelected = false;
  bool standardSelected = false;
  bool emitCpp = false;
  bool emitMir = false;
  bool emitLlvm = false;
  bool emitBorrowDependencies = false;
  bool mirNormalizeLoans = false;
  bool mirNormalizeBorrowDependencies = false;
  bool emitNativeHeader = false;
  bool keepCpp = false;
  bool debugInfo = false;
  bool optimizationRemarks = false;
  bool verbose = false;
};

struct BindgenCliOptions {
  std::filesystem::path header;
  std::filesystem::path output;
  std::optional<std::string> targetTriple;
  std::optional<std::string> clang;
  std::optional<std::string> sysroot;
  std::vector<std::filesystem::path> includeDirectories;
  std::vector<std::string> macroArguments;
  lang::bindgen::BindingOptions bindings;
  bool explicitModuleName = false;
  bool verbose = false;
};

enum class ProjectCommand {
  Build,
  Check,
  Run,
  Test,
  Verify,
  Install,
};

struct ProjectOptions {
  std::optional<bool> incremental;
  std::optional<unsigned> codegenUnits;
  std::optional<unsigned> codegenThreads;

  lang::LlvmCodegenUnits
  codegenPolicy(const lang::driver::ProjectBuildPlan *plan = nullptr) const {
    // Apply the default after resolving the target. Library producers and
    // provenance reports retain their own artifact/publication contracts.
    const bool eligible =
        plan && !buildReport && plan->backend() == lang::BackendKind::Llvm &&
        (plan->targetKind() == lang::driver::ProjectTargetKind::Executable ||
         plan->targetKind() == lang::driver::ProjectTargetKind::Test);
    const bool enabled = incremental.value_or(eligible && !codegenUnits);
    // Optimizing a unit takes long enough to make more of them worthwhile.
    const bool optimized =
        plan && (plan->optimization() == lang::OptimizationLevel::O2 ||
                 plan->optimization() == lang::OptimizationLevel::O3);
    const unsigned units = !enabled ? 1 : optimized ? 16 : 8;
    return {codegenUnits.value_or(units), codegenThreads.value_or(0), enabled,
            !codegenUnits};
  }

  std::optional<lang::RawPointerAuditMode> rawPointerAudit;
  lang::CompileLimitOverrides compileLimits;
  std::optional<bool> rawPointerAuditLibraryFindings;
  ProjectCommand command = ProjectCommand::Build;
  std::optional<std::string> package;
  std::optional<std::string> target;
  // The `--target <triple>` cross-compilation selection, distinct from the
  // manifest build target named by `target`.
  std::optional<std::string> targetTriple;
  std::string profile = "dev";
  bool profileSelected = false;
  std::optional<std::string> cxx;
  std::optional<std::string> cc;
  std::optional<lang::CppStandard> standard;
  std::optional<lang::BackendKind> backend;
  std::optional<lang::OptimizationLevel> optimization;
  std::optional<lang::ExecutionProfile> executionProfile;
  std::optional<bool> keepCpp;
  std::optional<bool> debugInfo;
  std::optional<std::filesystem::path> buildReport;
  std::optional<std::filesystem::path> timeTrace;
  bool emitMir = false;
  bool buildAll = false;
  bool allEnvironments = false;
  bool planJson = false;
  lang::driver::ProjectSelection selection;
  std::optional<int> jobs;
  std::vector<std::string> programArguments;
  lang::ConfigurationFlags configurationFlags;
  std::vector<std::string> disabledWarnings;
  bool verbose = false;
  bool useCache = true;
  bool noBuild = false;
  bool bundleMacos = false;
  bool offline = false;
  bool locked = false;
  // gti install only.
  std::optional<std::filesystem::path> projectPath;
  std::optional<std::filesystem::path> installRoot;
  bool force = false;
  bool list = false;
  lang::driver::TestRunOptions test;
  bool testJson = false;
};

struct UninstallOptions {
  std::vector<std::string> names;
  std::optional<std::filesystem::path> installRoot;
};

struct FetchOptions {
  std::string dependency;
  bool offline = false;
  bool locked = false;
};

struct RegistryOptions {
  std::string publisher, alias;
  bool explicitRegistry = false, yes = false;
  std::optional<bool> publicVisibility;
  std::vector<std::string> tags;
  std::string package;
  std::string requirement;
  std::string registry = "official";
  bool dryRun = false;
};

struct RegistryAuthenticationOptions {
  std::string action;
  std::string registry = "official";
  bool tokenStdin = false;
  bool token = false;
  bool publish = false;
};

struct ScaffoldOptions {
  lang::driver::ProjectScaffoldMode mode =
      lang::driver::ProjectScaffoldMode::NewPackage;
  std::filesystem::path destination;
  std::optional<std::string> packageName;
  bool initializeGit = false;
};

struct MetadataOptions {
  std::optional<std::string> package;
};

struct FormatConfigInitOptions {
  std::filesystem::path destination = ".";
};

struct SourceFormatOptions {
  bool initialize = false;
  FormatConfigInitOptions init;
  lang::driver::SourceFormatRequest request;
};

enum class ArgumentResult {
  Run,
  ExitSuccess,
  ExitFailure,
};

enum class ExitStatus : int {
  Success = 0,
  Usage = 64,
  Compilation = 65,
  // A rebuild succeeded but no longer matches the recorded provenance. The
  // distinct code lets a script separate "this tree drifted" from a usage,
  // build, or I/O failure.
  Verification = 70,
  Io = 74,
  ToolchainConfiguration = 78,
};

constexpr int exitCode(ExitStatus status) { return static_cast<int>(status); }

constexpr std::string_view documentationOptions =
    "Doc options (gti doc only):\n"
    "      --package <name> Select a package from the active workspace.\n"
    "      --format <mode>  html (default) writes a site; json writes the "
    "index.\n"
    "      --output <path>  Site directory (default: build/doc in the "
    "package), or the\n"
    "                       JSON file (default: build/doc/index.json; - writes "
    "stdout).\n"
    "      --include-private\n"
    "                       Include the package's private declarations and "
    "modules.\n"
    "      --no-deps        Omit dependency declarations.\n"
    "      --open           Open the generated site in a browser.\n";

void printDocumentationUsage(std::ostream &stream) {
  stream << "Usage: gti doc [path] [options]\n"
            "\n"
            "Generate reference documentation for the package at path "
            "(default: the current\n"
            "directory).\n"
            "\n"
         << documentationOptions << "  -h, --help           Show this help.\n";
}

void printUsage(std::ostream &stream) {
  stream
      << "Usage: gti <source.gti> [options] [-- <native compiler arguments>]\n"
         "       gti build [target] [options]\n"
         "       gti check [target] [--profile <name> | --release]\n"
         "       gti run [target] [options] [-- <program arguments>]\n"
         "       gti test [target] [options]\n"
         "       gti verify --build-report <path> [options]\n"
         "       gti install [target] [--path <dir>] [--root <dir>] "
         "[--force] [options]\n"
         "       gti install --list [--root <dir>]\n"
         "       gti uninstall <name>... [--root <dir>]\n"
         "       gti new <path> [--name <name>]\n"
         "       gti init [path] [--name <name>] [--git]\n"
         "       gti login [--no-browser] | logout | whoami\n"
         "       gti add <[publisher/]package[@requirement]> [--as <alias>] "
         "[--registry <name>]\n"
         "       gti fetch [dependency] [--offline] [--locked]\n"
         "       gti publish --publisher <organization> [--public|--private] "
         "[--yes] "
         "[--dry-run]\n"
         "       gti publish [--registry <name>] [--name <name>] [--tag "
         "<tag>]... [--dry-run]\n"
         "       gti package [--output <path>]\n"
         "       gti package inspect <archive.gtipkg>\n"
         "       gti package verify <archive.gtipkg>\n"
         "       gti tag add <package>@<version> <tag> [--registry <name>]\n"
         "       gti tag list <package> [--registry <name>]\n"
         "       gti registry login [name] [--publish | --token | "
         "--token-stdin]\n"
         "       gti registry logout [name]\n"
         "       gti registry status [name]\n"
         "       gti clean\n"
         "       gti metadata [--format json] [--package <name>]\n"
         "       gti output <build-directory> <plan-key> <relative-name>\n"
         "       gti contracts <target | --environment preset> --module name "
         "--attribute module:name\n"
         "       gti doc [path] [--package <name>] [--format html|json] "
         "[--output <path>] [--open]\n"
         "       gti format [--check] [path...]\n"
         "       gti format init [directory]\n"
         "       gti bindgen <header.h> [-o <out.gti>] [--module <name>] "
         "[--namespace <name>] "
         "[--target <triple>] [--sysroot <path>] [-I <dir>] [-D <macro>] "
         "[-U <macro>] [--allow <pattern>] [--deny <pattern>] "
         "[--rename <from>=<to>] [--array-return <fn>=<count>]\n"
         "\n"
         "Global presentation options:\n"
         "      --color=auto|always|never\n"
         "                       Terminal colour (default auto; honours "
         "NO_COLOR).\n"
         "\n"
         "Direct compiler options:\n"
         "  -o, --output <path>  Set the executable or emitted artifact path.\n"
         "      --emit-cpp       Emit the backend representation without "
         "building an executable.\n"
         "      --emit-mir       Emit the deterministic verified-MIR "
         "serialization.\n"
         "      --mir-normalize-loans\n"
         "                       With --emit-mir, erase loan bookkeeping "
         "(RFC 0004 erasure gate).\n"
         "      --mir-normalize-borrow-dependencies\n"
         "                       With --emit-mir, also erase borrow-dependency "
         "metadata.\n"
         "      --emit-llvm      Emit the optimized LLVM IR the LLVM backend "
         "would compile.\n"
         "      --emit-borrow-dependencies\n"
         "                       Emit call-result borrow dependencies as JSON "
         "(RFC 0004 gate).\n"
         "      --emit-native-header\n"
         "                       Emit a C17 and C++20/C++23 compatible C ABI "
         "header.\n"
         "      --keep-cpp       Keep the backend representation beside the "
         "executable.\n"
         "  -g, --debug-info     Emit GTI source line mappings and native "
         "debug symbols.\n"
         "      --no-debug-info  Disable source-level debug info.\n"
         "      --cxx <path>     Select the native compiler.\n"
         "      --backend <name> Select llvm (the default) or cpp. The frozen "
         "cpp backend exists only in toolchains built with it; --std and "
         "--keep-cpp select it. The LLVM backend has partial language "
         "support; unsupported features report GTI-B0003.\n"
         "      --std <version>  Select c++20 or c++23 (default: c++23).\n"
         "      --execution-profile <name>\n"
         "                       Select single-threaded (default) or "
         "concurrent semantics.\n"
         "      --raw-pointer-audit=off|warn|strict\n"
         "                       Audit unsafe pointer obligations (default: "
         "off).\n"
         "      --raw-pointer-audit-library-findings\n"
         "                       Also report audit findings located inside "
         "the standard library.\n"
         "  -O0, -O1, -O2, -O3  Select the optimization level (default: -O0).\n"
         "  -D <name>            Define a valueless configuration flag.\n"
         "  -Wno-<group>         Disable a warning group (for example, "
         "-Wno-unused-mut).\n"
         "      --disable-warning <group>\n"
         "                       Disable a warning group; may be repeated.\n"
         "      --codegen-units <N>  Split LLVM machine-code generation "
         "(default 1).\n"
         "      --codegen-threads <N>  Bound workers independently of unit "
         "count.\n"
         "      --time-trace <path>  Write a compile-time profile as Chrome "
         "Trace JSON (direct or single-target project build).\n"
         "      --dump-mir-before <path>\n"
         "                       Write canonical MIR before GTI optimization.\n"
         "      --dump-mir-after <path>\n"
         "                       Write verified MIR after GTI optimization.\n"
         "      --optimization-remarks\n"
         "                       Print GTI MIR optimization decisions.\n"
         "      --optimization-report <path>\n"
         "                       Write versioned deterministic optimizer "
         "JSON.\n"
         "      --build-report <path>\n"
         "                       Write a versioned executable-build provenance "
         "sidecar.\n"
         "  -v, --verbose        Print the native compiler command and "
         "output.\n"
         "      --progress <mode>\n"
         "                       Build progress: auto (default), plain, "
         "never.\n"
         "\n"
         "Analysis and compile-time limits (direct and project commands; each "
         "overrides "
         "the\n"
         "root package's gti.toml [limits] entry of the same name):\n";
  const lang::CompileLimits defaults;
  for (const lang::CompileLimitInfo &limit : lang::compileLimitTable()) {
    stream << "      --" << limit.key << " <n>\n"
           << "                       " << limit.summary
           << " (default: " << defaults.*limit.field << ").\n";
  }
  stream
      << "\n"
         "Project build options:\n"
         "      --package <name> Select a package from the active workspace.\n"
         "      --feature <name> Add a project feature (repeatable).\n"
         "      --environment <name> Select a project preset.\n"
         "      --all-environments Build each declared preset independently.\n"
         "      --plan-json Inspect the resolved selection without building.\n"
         "      --profile <name> Select a manifest profile (default: dev).\n"
         "      --target <triple>\n"
         "                       Build for a target triple (default: host).\n"
         "                       A non-host triple requires a matching\n"
         "                       [toolchains.<triple>] manifest table.\n"
         "      --release        Shorthand for --profile release.\n"
         "      --all            Build every declared target (gti build "
         "only).\n"
         "      --jobs <count>   Bound MIR lowering, native builds, --all, "
         "and test jobs.\n"
         "      --cxx <path>     Override the native compiler.\n"
         "      --cc <path>      Override the native C compiler.\n"
         "      --std <version>  Override c++20 or c++23.\n"
         "      --codegen-units <N>  Split LLVM machine-code generation "
         "(explicit count overrides the default).\n"
         "      --incremental    Reuse unchanged build work (default for "
         "hosted "
         "project executables and tests, 8 units or 16 with -O2 and -O3).\n"
         "      --no-incremental Disable incremental project compilation.\n"
         "      --codegen-threads <N>  Bound code generation workers.\n"
         "      --backend <name> Select llvm or cpp for executable builds "
         "(default: llvm on arm64 macOS and x86_64 Linux, cpp elsewhere).\n"
         "      --execution-profile <name>\n"
         "                       Override single-threaded or concurrent "
         "semantics.\n"
         "      --raw-pointer-audit=off|warn|strict\n"
         "                       Override the profile's raw pointer audit "
         "policy.\n"
         "      --[no-]raw-pointer-audit-library-findings\n"
         "                       Override whether audit findings inside the "
         "standard library are reported.\n"
         "  -O0, -O1, -O2, -O3  Override the profile optimization level.\n"
         "  -D <name>            Add a valueless project configuration flag.\n"
         "  -Wno-<group>         Disable an additional warning group.\n"
         "      --disable-warning <group>\n"
         "                       Disable an additional warning group.\n"
         "      --build-report <path>\n"
         "                       Write a build provenance sidecar (gti build); "
         "select the record to reproduce (gti verify).\n"
         "      --emit-mir       Emit the deterministic verified-MIR "
         "serialization instead of building.\n"
         "      --keep-cpp       Retain the backend representation in the "
         "intermediate "
         "directory.\n"
         "      --no-keep-cpp    Remove the backend representation after a "
         "successful "
         "build.\n"
         "  -g, --debug-info     Emit GTI source line mappings and native "
         "debug symbols.\n"
         "      --no-debug-info  Disable the profile's debug-info setting.\n"
         "      --no-cache       Build without reading or updating the "
         "project cache.\n"
         "      --bundle macos   Package a macOS executable target as an "
         "application bundle.\n"
         "      --no-build       Run an existing managed executable without "
         "checking or rebuilding it (gti run only).\n"
         "      --offline        Never run git; only already fetched "
         "dependencies resolve.\n"
         "      --locked         Require gti.lock coverage without acquiring "
         "anything.\n"
         "  -v, --verbose        Print the native compiler command and "
         "output.\n"
         "\nTest options (gti test only):\n"
         "      --filter <name> Select test names containing this text.\n"
         "      --exact         Match the --filter name exactly.\n"
         "      --skip <name>   Exclude names containing this text "
         "(repeatable).\n"
         "      --list          List selected tests without executing them.\n"
         "      --allow-empty   Accept an empty test selection.\n"
         "      --timeout <d>   Per-test deadline: Nms, Ns, Nm; default 5m; 0 "
         "disables.\n"
         "      --format <mode> Test results: human (default), json (JSON "
         "Lines).\n"
      << "\n"
      << documentationOptions
      << "\n"
         "Install options (macOS and Linux):\n"
         "      --path <dir>     Install from the project at <dir> (default: "
         "the current one).\n"
         "      --root <dir>     Install into <dir>/bin (default: "
         "GTI_INSTALL_ROOT, then ~/.local).\n"
         "      --force          Replace a program gti install did not "
         "place, or one from another package.\n"
         "      --list           List programs installed in the root.\n"
         "  gti install builds with --profile release unless a profile is "
         "selected,\n"
         "  and accepts the project build options above.\n"
         "\n"
         "Bindgen options:\n"
         "  -o, --output <path>  Write generated GTI declarations to a file.\n"
         "      --module <name>  Set the exported module name (default: "
         "output/header stem).\n"
         "      --namespace <name>\n"
         "                       Wrap generated source names in a GTI "
         "namespace.\n"
         "      --target <triple>\n"
         "                       Select the C ABI target (default: host).\n"
         "      --clang <path>   Select the Clang preprocessor executable.\n"
         "      --sysroot <path>\n"
         "                       Select the platform SDK the preprocessor\n"
         "                       resolves system includes against.\n"
         "      --allow <name|prefix*>\n"
         "                       Import only matching declarations.\n"
         "      --deny <name|prefix*>\n"
         "                       Never import matching declarations.\n"
         "      --rename <c-name>=<gti-name>\n"
         "                       Select a different GTI source name; renamed\n"
         "                       functions retain their C link symbol.\n"
         "      --array-return <function>=<count>\n"
         "                       Annotate a pointer-plus-count result with\n"
         "                       [[c_array(count)]].\n"
         "  -I <dir>             Add a C header search directory.\n"
         "  -D <macro[=value]>   Define a C preprocessor macro.\n"
         "  -U <macro>           Undefine a C preprocessor macro.\n"
         "  -v, --verbose        Print the Clang preprocessing command.\n"
         "\n"
         "Project commands:\n"
         "  new                  Create a new executable package.\n"
         "  init                 Initialize an existing directory as a "
         "package; --git also creates a repository and .gitignore.\n"
         "  check                Analyze a target without backend emission or "
         "native compilation.\n"
         "  run                  Build and run a target, or use --no-build to "
         "launch its existing artifact; arguments after -- belong to the "
         "program.\n"
         "  test                 Build and run all test targets, or one named "
         "test target.\n"
         "  verify               Rebuild a recorded --build-report and report "
         "every recorded fact that no longer matches.\n"
         "  install              Build an executable target and install it "
         "into <root>/bin.\n"
         "  uninstall            Remove a program that gti install "
         "installed.\n"
         "  add                  Add a registry dependency and update the "
         "exact lock.\n"
         "  publish              Publish a validated immutable source "
         "package.\n"
         "  package              Build, inspect, or verify a local source "
         "archive.\n"
         "  fetch                Acquire declared dependencies and write "
         "gti.lock.\n"
         "  clean                Remove the active workspace's build/gti "
         "subtree.\n"
         "  metadata             Print deterministic project metadata as "
         "JSON.\n"
         "  format               Format .gti files in place, or the current "
         "directory's; --check writes nothing, lists the files that would "
         "change and exits 1 if any would.\n"
         "  format init          Create the default .gti-format in an "
         "existing directory.\n"
         "\n"
         "General options:\n"
         "  -h, --help           Show this help text.\n"
         "      --version        Print the GTI compiler version.\n";
}

std::optional<lang::CppStandard> parseStandard(std::string_view value) {
  if (value == "c++20") {
    return lang::CppStandard::Cpp20;
  }
  if (value == "c++23") {
    return lang::CppStandard::Cpp23;
  }
  return std::nullopt;
}

std::optional<lang::OptimizationLevel>
parseOptimization(std::string_view value) {
  if (value == "-O0") {
    return lang::OptimizationLevel::O0;
  }
  if (value == "-O1") {
    return lang::OptimizationLevel::O1;
  }
  if (value == "-O2") {
    return lang::OptimizationLevel::O2;
  }
  if (value == "-O3") {
    return lang::OptimizationLevel::O3;
  }
  return std::nullopt;
}

std::string_view optimizationLevelName(lang::OptimizationLevel level) {
  switch (level) {
  case lang::OptimizationLevel::O0:
    return "O0";
  case lang::OptimizationLevel::O1:
    return "O1";
  case lang::OptimizationLevel::O2:
    return "O2";
  case lang::OptimizationLevel::O3:
    return "O3";
  }
  return "invalid";
}

bool parseExecutionProfileOption(std::string_view value,
                                 lang::ExecutionProfile &profile) {
  const std::optional<lang::ExecutionProfile> parsed =
      lang::parseExecutionProfile(value);
  if (!parsed) {
    return false;
  }
  profile = *parsed;
  return true;
}

bool addDisabledWarning(std::string_view group,
                        std::vector<std::string> &disabledWarnings,
                        std::string_view option) {
  if (group.empty()) {
    std::cerr << "gti: " << option << " requires a warning group\n";
    return false;
  }
  if (!lang::isKnownWarningGroup(group)) {
    std::cerr << "gti: unknown warning group '" << group << "'\n";
    return false;
  }
  disabledWarnings.emplace_back(group);
  return true;
}

std::filesystem::path
defaultExecutablePath(const std::filesystem::path &input) {
  std::string filename = input.stem().string();
#if defined(_WIN32)
  filename += ".exe";
#endif
  return input.parent_path() / filename;
}

std::filesystem::path defaultCppPath(const std::filesystem::path &input) {
  return input.parent_path() / (input.stem().string() + ".cpp");
}

std::filesystem::path defaultMirPath(const std::filesystem::path &input) {
  return input.parent_path() / (input.stem().string() + ".mir");
}

std::filesystem::path defaultLlvmIrPath(const std::filesystem::path &input) {
  return input.parent_path() / (input.stem().string() + ".ll");
}

std::filesystem::path
defaultNativeHeaderPath(const std::filesystem::path &input) {
  return input.parent_path() / (input.stem().string() + ".native.h");
}

bool parseCodegenCount(std::string_view flag, int argc, char *argv[],
                       int &index, std::optional<unsigned> &count) {
  if (count || ++index >= argc) {
    std::cerr << "gti: " << flag << " requires exactly one count\n";
    return false;
  }
  const std::string_view text = argv[index];
  unsigned value = 0;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 0 ||
      value > lang::maxLlvmCodegenUnits) {
    std::cerr << "gti: " << flag << " requires a whole number from 1 to "
              << lang::maxLlvmCodegenUnits << '\n';
    return false;
  }
  count = value;
  return true;
}

ArgumentResult parseArguments(int argc, char *argv[], Options &options) {
  for (int index = 1; index < argc; ++index) {
    const auto progress = parseProgressArgument(argc, argv, index);
    if (progress == ColorArgument::Invalid)
      return ArgumentResult::ExitFailure;
    if (progress == ColorArgument::Accepted)
      continue;
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const auto limit =
        parseLimitArgument(argc, argv, index, options.compileLimits);
    if (limit == LimitArgument::Invalid)
      return ArgumentResult::ExitFailure;
    if (limit == LimitArgument::Accepted)
      continue;
    const std::string argument = argv[index];

    if (argument == "--") {
      for (++index; index < argc; ++index) {
        options.compilerArguments.emplace_back(argv[index]);
      }
      break;
    }
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (argument == "--version") {
      std::cout << "gti " << version << '\n';
      return ArgumentResult::ExitSuccess;
    }
    if (argument == "-o" || argument == "--output") {
      if (++index >= argc) {
        std::cerr << "gti: missing path after " << argument << '\n';
        return ArgumentResult::ExitFailure;
      }
      options.output = argv[index];
      continue;
    }
    if (argument == "--cxx") {
      if (++index >= argc) {
        std::cerr << "gti: missing compiler path after --cxx\n";
        return ArgumentResult::ExitFailure;
      }
      options.cxx = argv[index];
      continue;
    }
    if (argument == "--codegen-units" || argument == "--codegen-threads") {
      auto &count = argument == "--codegen-units" ? options.codegenUnits
                                                  : options.codegenThreads;
      if (!parseCodegenCount(argument, argc, argv, index, count))
        return ArgumentResult::ExitFailure;
      continue;
    }
    if (argument == "--backend") {
      if (++index >= argc) {
        std::cerr << "gti: missing name after --backend\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.backendSelected) {
        std::cerr << "gti: --backend may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      const std::optional<lang::BackendKind> backend =
          lang::parseBackendKind(argv[index]);
      if (!backend) {
        std::cerr << "gti: --backend must be cpp or llvm\n";
        return ArgumentResult::ExitFailure;
      }
      options.backend = *backend;
      options.backendSelected = true;
      continue;
    }
    if (argument == "--std") {
      if (++index >= argc) {
        std::cerr << "gti: missing version after --std\n";
        return ArgumentResult::ExitFailure;
      }
      const std::optional<lang::CppStandard> standard =
          parseStandard(argv[index]);
      if (!standard) {
        std::cerr << "gti: --std must be c++20 or c++23\n";
        return ArgumentResult::ExitFailure;
      }
      options.standard = *standard;
      options.standardSelected = true;
      continue;
    }
    if (argument == "--execution-profile") {
      if (++index >= argc) {
        std::cerr << "gti: missing name after --execution-profile\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.executionProfileSelected) {
        std::cerr << "gti: --execution-profile may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      if (!parseExecutionProfileOption(argv[index], options.executionProfile)) {
        std::cerr << "gti: --execution-profile must be single-threaded or "
                     "concurrent\n";
        return ArgumentResult::ExitFailure;
      }
      options.executionProfileSelected = true;
      continue;
    }
    if (argument == "--raw-pointer-audit-library-findings" ||
        argument == "--no-raw-pointer-audit-library-findings") {
      if (options.rawPointerAuditLibraryFindings) {
        std::cerr << "gti: --raw-pointer-audit-library-findings may be "
                     "specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.rawPointerAuditLibraryFindings =
          argument == "--raw-pointer-audit-library-findings";
      continue;
    }
    if (argument == "--raw-pointer-audit" ||
        argument.starts_with("--raw-pointer-audit=")) {
      std::string_view value;
      if (argument == "--raw-pointer-audit") {
        if (++index >= argc) {
          std::cerr
              << "gti: --raw-pointer-audit requires off, warn, or strict\n";
          return ArgumentResult::ExitFailure;
        }
        value = argv[index];
      } else {
        value = std::string_view(argument).substr(
            std::string_view("--raw-pointer-audit=").size());
      }
      if (options.rawPointerAudit ||
          !(options.rawPointerAudit = lang::parseRawPointerAuditMode(value))) {
        std::cerr << "gti: --raw-pointer-audit must be off, warn, or strict "
                     "and specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument == "-D") {
      if (++index >= argc) {
        std::cerr << "gti: missing configuration flag name after -D\n";
        return ArgumentResult::ExitFailure;
      }
      if (!lang::isConfigurationFlagName(argv[index])) {
        std::cerr << "gti: configuration flag '" << argv[index]
                  << "' is not an ordinary GTI identifier\n";
        return ArgumentResult::ExitFailure;
      }
      options.configurationFlags.emplace_back(argv[index]);
      continue;
    }
    if (argument == "--disable-warning") {
      if (++index >= argc) {
        std::cerr << "gti: missing warning group after --disable-warning\n";
        return ArgumentResult::ExitFailure;
      }
      if (!addDisabledWarning(argv[index], options.disabledWarnings,
                              "--disable-warning")) {
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument.starts_with("-Wno-")) {
      if (!addDisabledWarning(std::string_view(argument).substr(5),
                              options.disabledWarnings, "-Wno-<group>")) {
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument == "--emit-mir") {
      options.emitMir = true;
      continue;
    }
    if (argument == "--mir-normalize-loans") {
      options.mirNormalizeLoans = true;
      continue;
    }
    if (argument == "--emit-llvm") {
      options.emitLlvm = true;
      continue;
    }
    if (argument == "--mir-normalize-borrow-dependencies") {
      options.mirNormalizeBorrowDependencies = true;
      continue;
    }
    if (argument == "--emit-borrow-dependencies") {
      options.emitBorrowDependencies = true;
      continue;
    }
    if (argument == "--emit-cpp") {
      options.emitCpp = true;
      continue;
    }
    if (argument == "--emit-native-header") {
      options.emitNativeHeader = true;
      continue;
    }
    if (argument == "--time-trace") {
      if (++index >= argc) {
        std::cerr << "gti: missing path after --time-trace\n";
        return ArgumentResult::ExitFailure;
      }
      options.timeTrace = argv[index];
      continue;
    }
    if (argument == "--dump-mir-before" || argument == "--dump-mir-after" ||
        argument == "--optimization-report" || argument == "--build-report") {
      if (++index >= argc) {
        std::cerr << "gti: missing path after " << argument << '\n';
        return ArgumentResult::ExitFailure;
      }
      std::optional<std::filesystem::path> *destination = nullptr;
      if (argument == "--dump-mir-before") {
        destination = &options.dumpMirBefore;
      } else if (argument == "--dump-mir-after") {
        destination = &options.dumpMirAfter;
      } else if (argument == "--optimization-report") {
        destination = &options.optimizationReport;
      } else {
        destination = &options.buildReport;
      }
      if (*destination) {
        std::cerr << "gti: " << argument << " may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      *destination = std::filesystem::path(argv[index]);
      continue;
    }
    if (argument == "--optimization-remarks") {
      options.optimizationRemarks = true;
      continue;
    }
    if (argument == "-O0" || argument == "-O1" || argument == "-O2" ||
        argument == "-O3") {
      options.optimization = *parseOptimization(argument);
      continue;
    }
    if (argument.starts_with("-O")) {
      std::cerr << "gti: optimization level must be -O0, -O1, -O2, or -O3\n";
      return ArgumentResult::ExitFailure;
    }
    if (argument == "--keep-cpp") {
      options.keepCpp = true;
      continue;
    }
    if (argument == "-g" || argument == "--debug-info" ||
        argument == "--no-debug-info") {
      options.debugInfo = argument != "--no-debug-info";
      continue;
    }
    if (argument == "-v" || argument == "--verbose") {
      options.verbose = true;
      continue;
    }
    if (!argument.empty() && argument.front() == '-') {
      std::cerr << "gti: unknown option '" << argument << "'\n";
      return ArgumentResult::ExitFailure;
    }
    if (!options.input.empty()) {
      std::cerr << "gti: only one input file is supported\n";
      return ArgumentResult::ExitFailure;
    }
    options.input = argument;
  }

  if (options.input.empty()) {
    std::cerr << "gti: no input file\n";
    printUsage(std::cerr);
    return ArgumentResult::ExitFailure;
  }
  if (options.input.extension() != ".gti") {
    std::cerr << "gti: input file must use the .gti extension\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.mirNormalizeLoans && !options.emitMir) {
    std::cerr << "gti: --mir-normalize-loans requires --emit-mir\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.mirNormalizeBorrowDependencies && !options.emitMir) {
    std::cerr << "gti: --mir-normalize-borrow-dependencies requires "
                 "--emit-mir\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.debugInfo &&
      (options.emitMir || options.emitLlvm || options.emitBorrowDependencies ||
       options.emitNativeHeader)) {
    std::cerr << "gti: debug info requires executable or backend "
                 "representation output\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.backendSelected &&
      (options.emitCpp || options.emitNativeHeader || options.emitMir ||
       options.emitLlvm || options.emitBorrowDependencies)) {
    std::cerr << "gti: --backend selects executable generation and cannot be "
                 "combined with an explicit emission mode\n";
    return ArgumentResult::ExitFailure;
  }
  if ((options.codegenUnits || options.codegenThreads) &&
      ((options.backendSelected && options.backend == lang::BackendKind::Cpp) ||
       options.emitCpp || options.emitMir || options.emitNativeHeader ||
       options.emitBorrowDependencies) &&
      !options.emitLlvm) {
    std::cerr << "gti: code generation units require LLVM output\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.backend == lang::BackendKind::Llvm && options.keepCpp) {
    std::cerr << "gti: --keep-cpp is available only with --backend cpp\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.backend == lang::BackendKind::Llvm && options.standardSelected) {
    std::cerr << "gti: --std configures only the C++ backend\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.emitLlvm && options.standardSelected) {
    std::cerr << "gti: --std configures only the C++ backend\n";
    return ArgumentResult::ExitFailure;
  }
  if ((options.emitCpp || options.emitNativeHeader || options.emitMir ||
       options.emitLlvm || options.emitBorrowDependencies) &&
      options.keepCpp) {
    std::cerr << "gti: emission modes and --keep-cpp cannot be used "
                 "together\n";
    return ArgumentResult::ExitFailure;
  }
  if (static_cast<int>(options.emitCpp) +
          static_cast<int>(options.emitNativeHeader) +
          static_cast<int>(options.emitMir) +
          static_cast<int>(options.emitLlvm) +
          static_cast<int>(options.emitBorrowDependencies) >
      1) {
    std::cerr << "gti: --emit-cpp, --emit-mir, --emit-llvm, "
                 "--emit-borrow-dependencies, and --emit-native-header cannot "
                 "be used together\n";
    return ArgumentResult::ExitFailure;
  }
  if ((options.emitCpp || options.emitNativeHeader || options.emitMir ||
       options.emitLlvm || options.emitBorrowDependencies) &&
      !options.compilerArguments.empty()) {
    std::cerr << "gti: native compiler arguments require executable output\n";
    return ArgumentResult::ExitFailure;
  }
  if ((options.emitCpp || options.emitNativeHeader || options.emitMir ||
       options.emitLlvm || options.emitBorrowDependencies) &&
      options.buildReport) {
    std::cerr << "gti: --build-report requires executable output\n";
    return ArgumentResult::ExitFailure;
  }
  for (const std::string &argument : options.compilerArguments) {
    if (!lang::driver::isReservedNativeBuildArgument(argument)) {
      continue;
    }
    std::cerr << "gti: native compiler argument '" << argument
              << "' cannot override the resolved language standard, "
                 "optimization, target/data layout, output, response-file "
                 "inputs, or executable build mode\n";
    return ArgumentResult::ExitFailure;
  }

  if (options.output.empty()) {
    if (options.emitCpp) {
      options.output = defaultCppPath(options.input);
    } else if (options.emitMir) {
      options.output = defaultMirPath(options.input);
    } else if (options.emitLlvm) {
      options.output = defaultLlvmIrPath(options.input);
    } else if (options.emitBorrowDependencies) {
      options.output = options.input.parent_path() /
                       (options.input.stem().string() + ".borrows.json");
    } else if (options.emitNativeHeader) {
      options.output = defaultNativeHeaderPath(options.input);
    } else {
      options.output = defaultExecutablePath(options.input);
    }
  }
  std::vector<std::pair<std::filesystem::path, std::string_view>> outputPaths{
      {options.output, "primary output"}};
  if (options.dumpMirBefore) {
    outputPaths.emplace_back(*options.dumpMirBefore, "--dump-mir-before");
  }
  if (options.dumpMirAfter) {
    outputPaths.emplace_back(*options.dumpMirAfter, "--dump-mir-after");
  }
  if (options.optimizationReport) {
    outputPaths.emplace_back(*options.optimizationReport,
                             "--optimization-report");
  }
  if (options.buildReport) {
    outputPaths.emplace_back(*options.buildReport, "--build-report");
  }
  for (std::size_t left = 0; left < outputPaths.size(); ++left) {
    std::error_code leftError;
    const std::filesystem::path leftPath =
        std::filesystem::absolute(outputPaths[left].first, leftError)
            .lexically_normal();
    for (std::size_t right = left + 1; right < outputPaths.size(); ++right) {
      std::error_code rightError;
      const std::filesystem::path rightPath =
          std::filesystem::absolute(outputPaths[right].first, rightError)
              .lexically_normal();
      if (!leftError && !rightError && leftPath == rightPath) {
        std::cerr << "gti: " << outputPaths[left].second << " and "
                  << outputPaths[right].second
                  << " must use different output paths\n";
        return ArgumentResult::ExitFailure;
      }
    }
  }
  return ArgumentResult::Run;
}

std::string_view projectCommandName(ProjectCommand command) {
  switch (command) {
  case ProjectCommand::Build:
    return "build";
  case ProjectCommand::Check:
    return "check";
  case ProjectCommand::Run:
    return "run";
  case ProjectCommand::Test:
    return "test";
  case ProjectCommand::Verify:
    return "verify";
  case ProjectCommand::Install:
    return "install";
  }
  return "build";
}

bool buildsExecutable(ProjectCommand command) {
  return command == ProjectCommand::Build || command == ProjectCommand::Run ||
         command == ProjectCommand::Test || command == ProjectCommand::Verify ||
         command == ProjectCommand::Install;
}

ArgumentResult parseProjectArguments(int argc, char *argv[],
                                     ProjectOptions &options) {
  for (int index = 2; index < argc; ++index) {
    const auto progress = parseProgressArgument(argc, argv, index);
    if (progress == ColorArgument::Invalid)
      return ArgumentResult::ExitFailure;
    if (progress == ColorArgument::Accepted)
      continue;
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const auto limit =
        parseLimitArgument(argc, argv, index, options.compileLimits);
    if (limit == LimitArgument::Invalid)
      return ArgumentResult::ExitFailure;
    if (limit == LimitArgument::Accepted)
      continue;
    const std::string argument = argv[index];
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (options.command == ProjectCommand::Install &&
        (argument == "--path" || argument == "--root")) {
      std::optional<std::filesystem::path> &destination =
          argument == "--path" ? options.projectPath : options.installRoot;
      if (++index >= argc) {
        std::cerr << "gti: missing directory after " << argument << '\n';
        return ArgumentResult::ExitFailure;
      }
      if (destination) {
        std::cerr << "gti: " << argument << " may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      destination = std::filesystem::path(argv[index]);
      continue;
    }
    if (options.command == ProjectCommand::Install && argument == "--force") {
      options.force = true;
      continue;
    }
    if (options.command == ProjectCommand::Install && argument == "--list") {
      options.list = true;
      continue;
    }
    if (options.command == ProjectCommand::Test) {
      if (argument == "--list" || argument == "--exact" ||
          argument == "--allow-empty") {
        if (argument == "--list")
          options.test.listOnly = true;
        if (argument == "--exact")
          options.test.exact = true;
        if (argument == "--allow-empty")
          options.test.allowEmpty = true;
        continue;
      }
      if (argument == "--filter" || argument == "--skip" ||
          argument == "--timeout" || argument == "--format") {
        if (++index >= argc) {
          std::cerr << "gti: missing value after " << argument << '\n';
          return ArgumentResult::ExitFailure;
        }
        const std::string value = argv[index];
        if (argument == "--filter" || argument == "--skip") {
          if (value.empty() ||
              (argument == "--filter" && options.test.filter)) {
            std::cerr
                << "gti: " << argument
                << " requires nonempty text; --filter may occur only once\n";
            return ArgumentResult::ExitFailure;
          }
          if (argument == "--filter")
            options.test.filter = value;
          else
            options.test.skips.push_back(value);
        } else if (argument == "--format") {
          if (value != "human" && value != "json") {
            std::cerr << "gti: --format requires human or json\n";
            return ArgumentResult::ExitFailure;
          }
          options.testJson = value == "json";
        } else {
          std::string_view digits = value;
          std::int64_t multiplier = 0;
          if (digits == "0")
            multiplier = 1;
          else if (digits.ends_with("ms")) {
            multiplier = 1;
            digits.remove_suffix(2);
          } else if (digits.ends_with("s")) {
            multiplier = 1000;
            digits.remove_suffix(1);
          } else if (digits.ends_with("m")) {
            multiplier = 60000;
            digits.remove_suffix(1);
          }
          std::int64_t count = 0;
          const auto [end, error] = std::from_chars(
              digits.data(), digits.data() + digits.size(), count);
          const auto maximum =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::duration::max() / 2)
                  .count();
          if (!multiplier || error != std::errc{} ||
              end != digits.data() + digits.size() || count < 0 ||
              count > maximum / multiplier) {
            std::cerr << "gti: --timeout requires Nms, Ns, Nm, or 0, within "
                         "the clock range\n";
            return ArgumentResult::ExitFailure;
          }
          options.test.timeout = std::chrono::milliseconds(count * multiplier);
        }
        continue;
      }
    }
    if (argument == "--feature" || argument == "--environment") {
      if (options.command == ProjectCommand::Install ||
          options.command == ProjectCommand::Verify || ++index >= argc ||
          !lang::driver::isPortableProjectName(argv[index])) {
        std::cerr << "gti: expected a valid project name after " << argument
                  << '\n';
        return ArgumentResult::ExitFailure;
      }
      if (argument == "--feature") {
        options.selection.features.emplace_back(argv[index]);
      } else if (options.selection.environment) {
        std::cerr << "gti: --environment may be specified only once\n";
        return ArgumentResult::ExitFailure;
      } else {
        options.selection.environment = argv[index];
      }
      continue;
    }
    if (argument == "--plan-json") {
      if (options.command != ProjectCommand::Build || options.planJson) {
        std::cerr << "gti: --plan-json requires a single build selection\n";
        return ArgumentResult::ExitFailure;
      }
      options.planJson = true;
      continue;
    }
    if (argument == "--profile") {
      if (++index >= argc) {
        std::cerr << "gti: missing profile name after --profile\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.profileSelected) {
        std::cerr << "gti: --profile cannot be combined with --release or "
                     "another --profile\n";
        return ArgumentResult::ExitFailure;
      }
      options.profile = argv[index];
      options.profileSelected = true;
      continue;
    }
    if (argument == "--package") {
      if (++index >= argc) {
        std::cerr << "gti: missing package name after --package\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.package) {
        std::cerr << "gti: --package may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.package = argv[index];
      continue;
    }
    if (argument == "--target") {
      if (++index >= argc) {
        std::cerr << "gti: missing target triple after --target\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.targetTriple) {
        std::cerr << "gti: --target may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.targetTriple = argv[index];
      continue;
    }
    if (argument == "--release") {
      if (options.profileSelected) {
        std::cerr << "gti: --release cannot be combined with --profile or "
                     "another --release\n";
        return ArgumentResult::ExitFailure;
      }
      options.profile = "release";
      options.profileSelected = true;
      continue;
    }
    if (argument == "--build-report") {
      if (options.command != ProjectCommand::Build &&
          options.command != ProjectCommand::Verify) {
        std::cerr << "gti: --build-report is not supported by gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      if (++index >= argc) {
        std::cerr << "gti: missing report path after --build-report\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.buildReport) {
        std::cerr << "gti: --build-report may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.buildReport = std::filesystem::path(argv[index]);
      continue;
    }
    if (argument == "--time-trace") {
      if (options.command != ProjectCommand::Build) {
        std::cerr << "gti: --time-trace is supported by gti build only\n";
        return ArgumentResult::ExitFailure;
      }
      if (++index >= argc || std::string_view(argv[index]).starts_with("--")) {
        std::cerr << "gti: missing path after --time-trace\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.timeTrace) {
        std::cerr << "gti: --time-trace may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.timeTrace = std::filesystem::path(argv[index]);
      if (options.timeTrace->extension() != ".json") {
        std::cerr << "gti: --time-trace requires a .json file\n";
        return ArgumentResult::ExitFailure;
      }
      std::error_code pathError;
      const auto destination =
          std::filesystem::symlink_status(*options.timeTrace, pathError);
      if ((pathError && pathError != std::errc::no_such_file_or_directory) ||
          std::filesystem::exists(destination)) {
        std::cerr << "gti: --time-trace destination already exists or cannot "
                     "be inspected\n";
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument == "--emit-mir") {
      if (options.command != ProjectCommand::Build) {
        std::cerr << "gti: --emit-mir is not supported by gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      options.emitMir = true;
      continue;
    }
    if (argument == "--all" || argument == "--all-environments") {
      if (options.buildAll) {
        std::cerr << "gti: choose one multi-build selector\n";
        return ArgumentResult::ExitFailure;
      }
      options.allEnvironments = argument == "--all-environments";
      if (options.command != ProjectCommand::Build) {
        std::cerr << "gti: --all is not supported by gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      options.buildAll = true;
      continue;
    }
    if (argument == "--jobs") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: --jobs is not supported by gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      if (++index >= argc) {
        std::cerr << "gti: missing job count after --jobs\n";
        return ArgumentResult::ExitFailure;
      }
      const std::string_view value = argv[index];
      int jobs = 0;
      const auto [parsedEnd, parseError] =
          std::from_chars(value.data(), value.data() + value.size(), jobs);
      if (parseError != std::errc{} ||
          parsedEnd != value.data() + value.size() || jobs < 1) {
        std::cerr << "gti: --jobs requires a positive whole number\n";
        return ArgumentResult::ExitFailure;
      }
      options.jobs = jobs;
      continue;
    }
    if (argument == "--cxx") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: --cxx is not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      if (++index >= argc) {
        std::cerr << "gti: missing compiler path after --cxx\n";
        return ArgumentResult::ExitFailure;
      }
      options.cxx = argv[index];
      continue;
    }
    if (argument == "--cc") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: --cc is not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      if (++index >= argc) {
        std::cerr << "gti: missing compiler path after --cc\n";
        return ArgumentResult::ExitFailure;
      }
      options.cc = argv[index];
      continue;
    }
    if (argument == "--incremental" || argument == "--no-incremental") {
      options.incremental = argument == "--incremental";
      continue;
    }
    if (argument == "--codegen-units" || argument == "--codegen-threads") {
      auto &count = argument == "--codegen-units" ? options.codegenUnits
                                                  : options.codegenThreads;
      if (!parseCodegenCount(argument, argc, argv, index, count))
        return ArgumentResult::ExitFailure;
      continue;
    }
    if (argument == "--backend") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: --backend is not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      if (++index >= argc) {
        std::cerr << "gti: missing name after --backend\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.backend) {
        std::cerr << "gti: --backend may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.backend = lang::parseBackendKind(argv[index]);
      if (!options.backend) {
        std::cerr << "gti: --backend must be cpp or llvm\n";
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument == "--std") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: --std is not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      if (++index >= argc) {
        std::cerr << "gti: missing version after --std\n";
        return ArgumentResult::ExitFailure;
      }
      options.standard = parseStandard(argv[index]);
      if (!options.standard) {
        std::cerr << "gti: --std must be c++20 or c++23\n";
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument == "--execution-profile") {
      if (++index >= argc) {
        std::cerr << "gti: missing name after --execution-profile\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.executionProfile) {
        std::cerr << "gti: --execution-profile may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      lang::ExecutionProfile profile;
      if (!parseExecutionProfileOption(argv[index], profile)) {
        std::cerr << "gti: --execution-profile must be single-threaded or "
                     "concurrent\n";
        return ArgumentResult::ExitFailure;
      }
      options.executionProfile = profile;
      continue;
    }
    if (argument == "--raw-pointer-audit-library-findings" ||
        argument == "--no-raw-pointer-audit-library-findings") {
      if (options.rawPointerAuditLibraryFindings) {
        std::cerr << "gti: --raw-pointer-audit-library-findings may be "
                     "specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.rawPointerAuditLibraryFindings =
          argument == "--raw-pointer-audit-library-findings";
      continue;
    }
    if (argument == "--raw-pointer-audit" ||
        argument.starts_with("--raw-pointer-audit=")) {
      std::string_view value;
      if (argument == "--raw-pointer-audit") {
        if (++index >= argc) {
          std::cerr
              << "gti: --raw-pointer-audit requires off, warn, or strict\n";
          return ArgumentResult::ExitFailure;
        }
        value = argv[index];
      } else {
        value = std::string_view(argument).substr(
            std::string_view("--raw-pointer-audit=").size());
      }
      if (options.rawPointerAudit ||
          !(options.rawPointerAudit = lang::parseRawPointerAuditMode(value))) {
        std::cerr << "gti: --raw-pointer-audit must be off, warn, or strict "
                     "and specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument == "-D") {
      if (++index >= argc) {
        std::cerr << "gti: missing configuration flag name after -D\n";
        return ArgumentResult::ExitFailure;
      }
      if (!lang::isConfigurationFlagName(argv[index])) {
        std::cerr << "gti: configuration flag '" << argv[index]
                  << "' is not an ordinary GTI identifier\n";
        return ArgumentResult::ExitFailure;
      }
      options.configurationFlags.emplace_back(argv[index]);
      continue;
    }
    if (argument == "--disable-warning") {
      if (++index >= argc) {
        std::cerr << "gti: missing warning group after --disable-warning\n";
        return ArgumentResult::ExitFailure;
      }
      if (!addDisabledWarning(argv[index], options.disabledWarnings,
                              "--disable-warning")) {
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument.starts_with("-Wno-")) {
      if (!addDisabledWarning(std::string_view(argument).substr(5),
                              options.disabledWarnings, "-Wno-<group>")) {
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument == "-O0" || argument == "-O1" || argument == "-O2" ||
        argument == "-O3") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: optimization overrides are not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      options.optimization = parseOptimization(argument);
      continue;
    }
    if (argument.starts_with("-O")) {
      std::cerr << "gti: optimization level must be -O0, -O1, -O2, or -O3\n";
      return ArgumentResult::ExitFailure;
    }
    if (argument == "--keep-cpp") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: --keep-cpp is not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      options.keepCpp = true;
      continue;
    }
    if (argument == "--no-keep-cpp") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: --no-keep-cpp is not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      options.keepCpp = false;
      continue;
    }
    if (argument == "-g" || argument == "--debug-info" ||
        argument == "--no-debug-info") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: debug-info overrides are not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      options.debugInfo = argument != "--no-debug-info";
      continue;
    }
    if (argument == "--no-cache") {
      if (!buildsExecutable(options.command)) {
        std::cerr << "gti: --no-cache is not valid for gti "
                  << projectCommandName(options.command) << '\n';
        return ArgumentResult::ExitFailure;
      }
      options.useCache = false;
      continue;
    }
    if (argument == "--bundle") {
      if (options.command != ProjectCommand::Build || options.bundleMacos ||
          ++index >= argc || std::string_view(argv[index]) != "macos") {
        std::cerr << "gti: expected a single --bundle macos on gti build\n";
        return ArgumentResult::ExitFailure;
      }
      options.bundleMacos = true;
      continue;
    }
    if (argument == "--no-build") {
      if (options.command != ProjectCommand::Run) {
        std::cerr << "gti: --no-build is supported only by gti run\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.noBuild) {
        std::cerr << "gti: --no-build may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.noBuild = true;
      continue;
    }
    if (argument == "--offline") {
      options.offline = true;
      continue;
    }
    if (argument == "--locked") {
      options.locked = true;
      continue;
    }
    if (argument == "-v" || argument == "--verbose") {
      options.verbose = true;
      continue;
    }
    if (argument == "--") {
      if (options.command != ProjectCommand::Run) {
        std::cerr << "gti: gti " << projectCommandName(options.command)
                  << " does not accept arguments after --\n";
        return ArgumentResult::ExitFailure;
      }
      for (++index; index < argc; ++index) {
        options.programArguments.emplace_back(argv[index]);
      }
      break;
    }
    if (!argument.empty() && argument.front() == '-') {
      std::cerr << "gti: unknown " << projectCommandName(options.command)
                << " option '" << argument << "'\n";
      return ArgumentResult::ExitFailure;
    }
    if (options.target) {
      std::cerr << "gti: only one project target may be selected\n";
      return ArgumentResult::ExitFailure;
    }
    options.target = argument;
  }
  if (options.incremental.value_or(false)) {
    if (options.codegenUnits == 1) {
      std::cerr
          << "gti: --incremental requires at least two code generation units\n";
      return ArgumentResult::ExitFailure;
    }
  }
  if ((options.codegenUnits || options.codegenThreads ||
       options.incremental.value_or(false)) &&
      (!buildsExecutable(options.command) || options.emitMir ||
       options.noBuild || options.backend == lang::BackendKind::Cpp)) {
    std::cerr << "gti: code generation units require an LLVM build\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.emitMir && options.keepCpp.value_or(false)) {
    std::cerr << "gti: --emit-mir and --keep-cpp cannot be used together\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.emitMir && options.backend) {
    std::cerr
        << "gti: --backend requires executable generation, not --emit-mir\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.command == ProjectCommand::Test && options.test.exact &&
      !options.test.filter) {
    std::cerr << "gti: --exact requires --filter\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.emitMir && options.debugInfo.value_or(false)) {
    std::cerr << "gti: --emit-mir and debug info cannot be used together\n";
    return ArgumentResult::ExitFailure;
  }
  if ((options.selection.environment && (options.target || options.buildAll)) ||
      (options.planJson &&
       (options.buildAll || options.emitMir || options.bundleMacos ||
        options.timeTrace || options.buildReport))) {
    std::cerr << "gti: conflicting target, environment or plan selectors\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.buildAll && options.target) {
    std::cerr << "gti: --all cannot be combined with a target selection\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.buildAll && options.emitMir) {
    std::cerr << "gti: --all and --emit-mir cannot be used together\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.buildAll && options.timeTrace) {
    std::cerr << "gti: --time-trace requires a single target; select one "
                 "without --all\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.timeTrace && options.buildReport &&
      lang::driver::artifactPathsAlias(*options.timeTrace,
                                       *options.buildReport)) {
    std::cerr
        << "gti: --time-trace and --build-report must use different paths\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.buildReport && options.emitMir) {
    std::cerr << "gti: --build-report requires an executable build\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.buildReport && options.buildAll) {
    std::cerr << "gti: --build-report describes one target and cannot be "
                 "combined with --all\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.bundleMacos && (options.emitMir || options.buildAll)) {
    std::cerr << "gti: --bundle macos requires a single executable build\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.noBuild &&
      (options.cxx || options.cc || options.standard || options.backend ||
       options.optimization || options.executionProfile ||
       options.rawPointerAudit || options.rawPointerAuditLibraryFindings ||
       options.keepCpp || options.debugInfo || options.jobs ||
       !options.configurationFlags.empty() ||
       !options.disabledWarnings.empty() || !options.useCache)) {
    std::cerr << "gti: --no-build cannot be combined with compiler, build, "
                 "cache, or configuration overrides\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.command == ProjectCommand::Install) {
    if (options.list &&
        (options.target || options.package || options.projectPath ||
         options.profileSelected || options.targetTriple || options.force ||
         options.backend)) {
      std::cerr << "gti: gti install --list accepts only --root\n";
      return ArgumentResult::ExitFailure;
    }
    // Installed programs are for use, not debugging, like `cargo install`.
    if (!options.profileSelected) {
      options.profile = "release";
    }
  }
  if (options.command == ProjectCommand::Verify) {
    if (!options.buildReport) {
      std::cerr << "gti: gti verify requires --build-report <path>\n";
      return ArgumentResult::ExitFailure;
    }
    // The record names the package, target, and profile it describes.
    // Accepting a contradicting selection here would verify a different
    // build than the one that was recorded.
    if (options.target || options.package || options.profileSelected ||
        options.targetTriple) {
      std::cerr << "gti: gti verify takes its package, target, profile, and "
                   "target triple from the recorded report\n";
      return ArgumentResult::ExitFailure;
    }
  }
  return ArgumentResult::Run;
}

ArgumentResult parseFetchArguments(int argc, char *argv[],
                                   FetchOptions &options) {
  for (int index = 2; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string argument = argv[index];
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (argument == "--offline") {
      options.offline = true;
      continue;
    }
    if (argument == "--locked") {
      options.locked = true;
      continue;
    }
    if (!argument.starts_with('-') && !argument.empty() &&
        options.dependency.empty()) {
      options.dependency = argument;
      continue;
    }
    std::cerr << "gti: unknown fetch option '" << argument << "'\n";
    return ArgumentResult::ExitFailure;
  }
  return ArgumentResult::Run;
}

ArgumentResult parseRegistryArguments(int argc, char *argv[],
                                      RegistryOptions &options, bool publish) {
  for (int index = 2; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string argument = argv[index];
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (publish && (argument == "--public" || argument == "--private")) {
      const bool visible = argument == "--public";
      if (options.publicVisibility && *options.publicVisibility != visible) {
        std::cerr << "gti: --public and --private cannot be combined.\n";
        return ArgumentResult::ExitFailure;
      }
      options.publicVisibility = visible;
      continue;
    }
    if (publish && argument == "--yes") {
      options.yes = true;
      continue;
    }
    if ((publish && argument == "--publisher") ||
        (!publish && argument == "--as")) {
      if (++index >= argc || !argv[index][0])
        return ArgumentResult::ExitFailure;
      (publish ? options.publisher : options.alias) = argv[index];
      continue;
    }
    if (publish && argument == "--tag") {
      if (++index >= argc) {
        std::cerr << "gti: --tag needs a name\n";
        return ArgumentResult::ExitFailure;
      }
      options.tags.emplace_back(argv[index]);
      continue;
    }
    if (publish && argument == "--dry-run") {
      options.dryRun = true;
      continue;
    }
    if (argument == "--registry" || (publish && argument == "--name")) {
      if (++index >= argc) {
        std::cerr << "gti: " << argument << " needs a value\n";
        return ArgumentResult::ExitFailure;
      }
      if (argument == "--registry") {
        options.explicitRegistry = true;
        options.registry = argv[index];
      } else {
        options.package = argv[index];
      }
      continue;
    }
    if (!publish && !argument.starts_with('-') && options.package.empty()) {
      const auto at = argument.find('@');
      options.package = argument.substr(0, at);
      if (at != argument.npos) {
        options.requirement = argument.substr(at + 1);
        if (options.requirement.empty()) {
          std::cerr << "gti: missing package version requirement after '@'\n";
          return ArgumentResult::ExitFailure;
        }
      }
      continue;
    }
    std::cerr << "gti: unknown " << (publish ? "publish" : "add")
              << " argument '" << argument << "'\n";
    return ArgumentResult::ExitFailure;
  }
  if (publish && !options.explicitRegistry && options.publisher.empty() &&
      options.package.empty())
    if (const char *publisher = std::getenv("GTI_SHELF_PUBLISHER"))
      options.publisher = publisher;
  if (options.package.find('/') != std::string::npos ||
      !options.publisher.empty() || options.publicVisibility || options.yes) {
    if (options.explicitRegistry && options.registry != "shelf") {
      std::cerr << "gti: Shelf options require the shelf registry.\n";
      return ArgumentResult::ExitFailure;
    }
    options.registry = "shelf";
  }
  if (!publish && options.package.empty()) {
    std::cerr << "gti: add requires one package name\n";
    return ArgumentResult::ExitFailure;
  }
  return ArgumentResult::Run;
}

ArgumentResult
parseRegistryAuthenticationArguments(int argc, char *argv[],
                                     RegistryAuthenticationOptions &options) {
  if (argc < 3) {
    std::cerr << "gti: registry requires login, logout, or status\n";
    return ArgumentResult::ExitFailure;
  }
  options.action = argv[2];
  if (options.action == "--help" || options.action == "-h") {
    printUsage(std::cout);
    return ArgumentResult::ExitSuccess;
  }
  if (options.action != "login" && options.action != "logout" &&
      options.action != "status") {
    std::cerr << "gti: registry requires login, logout, or status\n";
    return ArgumentResult::ExitFailure;
  }
  bool nameSelected = false;
  for (int index = 3; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string_view argument = argv[index];
    if (argument == "--help" || argument == "-h") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (argument == "--token-stdin" && options.action == "login" &&
        !options.tokenStdin) {
      options.tokenStdin = true;
    } else if (argument == "--token" && options.action == "login" &&
               !options.token) {
      options.token = true;
    } else if (argument == "--publish" && options.action == "login" &&
               !options.publish) {
      options.publish = true;
    } else if (!argument.starts_with('-') && !nameSelected &&
               lang::driver::validRegistryName(argument)) {
      options.registry = argument;
      nameSelected = true;
    } else {
      // Unknown operands may be mistakenly supplied secrets; never echo them.
      std::cerr << "gti: invalid registry argument; tokens are accepted only "
                   "through hidden input or --token-stdin\n";
      return ArgumentResult::ExitFailure;
    }
  }
  if ((options.token && options.tokenStdin) ||
      (options.publish && (options.token || options.tokenStdin))) {
    std::cerr << "gti: choose password login (optionally --publish), --token, "
                 "or --token-stdin\n";
    return ArgumentResult::ExitFailure;
  }
  return ArgumentResult::Run;
}

ArgumentResult parseCleanArguments(int argc, char *argv[]) {
  for (int index = 2; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string argument = argv[index];
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    std::cerr << "gti: unknown clean option '" << argument << "'\n";
    return ArgumentResult::ExitFailure;
  }
  return ArgumentResult::Run;
}

ArgumentResult parseUninstallArguments(int argc, char *argv[],
                                       UninstallOptions &options) {
  for (int index = 2; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string argument = argv[index];
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (argument == "--root") {
      if (++index >= argc) {
        std::cerr << "gti: missing directory after --root\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.installRoot) {
        std::cerr << "gti: --root may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.installRoot = std::filesystem::path(argv[index]);
      continue;
    }
    if (!argument.empty() && argument.front() == '-') {
      std::cerr << "gti: unknown uninstall option '" << argument << "'\n";
      return ArgumentResult::ExitFailure;
    }
    options.names.push_back(argument);
  }
  if (options.names.empty()) {
    std::cerr << "gti: gti uninstall requires a program name\n";
    return ArgumentResult::ExitFailure;
  }
  return ArgumentResult::Run;
}

ArgumentResult parseMetadataArguments(int argc, char *argv[],
                                      MetadataOptions &options) {
  for (int index = 2; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string argument = argv[index];
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (argument == "--format") {
      if (++index >= argc) {
        std::cerr << "gti: missing format name after --format\n";
        return ArgumentResult::ExitFailure;
      }
      if (std::string_view(argv[index]) != "json") {
        std::cerr << "gti: metadata format must be json\n";
        return ArgumentResult::ExitFailure;
      }
      continue;
    }
    if (argument == "--package") {
      if (++index >= argc) {
        std::cerr << "gti: missing package name after --package\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.package) {
        std::cerr << "gti: --package may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.package = argv[index];
      continue;
    }
    std::cerr << "gti: unknown metadata option '" << argument << "'\n";
    return ArgumentResult::ExitFailure;
  }
  return ArgumentResult::Run;
}

ArgumentResult
parseFormatConfigInitArguments(int argc, char *argv[],
                               FormatConfigInitOptions &options) {
  bool destinationSelected = false;
  for (int index = 3; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string argument = argv[index];
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (!argument.empty() && argument.front() == '-') {
      std::cerr << "gti: unknown format init option '" << argument << "'\n";
      return ArgumentResult::ExitFailure;
    }
    if (destinationSelected) {
      std::cerr << "gti: only one format configuration destination may be "
                   "specified\n";
      return ArgumentResult::ExitFailure;
    }
    options.destination = argument;
    destinationSelected = true;
  }
  return ArgumentResult::Run;
}

// `gti format [--check] [path...]` or `gti format init [directory]`. A path
// spelled `init` is written `./init`; `--` ends the options.
ArgumentResult parseSourceFormatArguments(int argc, char *argv[],
                                          SourceFormatOptions &options) {
  if (argc >= 3 && std::string_view(argv[2]) == "init") {
    options.initialize = true;
    return parseFormatConfigInitArguments(argc, argv, options.init);
  }

  bool optionsEnded = false;
  for (int index = 2; index < argc; ++index) {
    const std::string argument = argv[index];
    if (!optionsEnded) {
      const auto color = parseColorArgument(argc, argv, index);
      if (color == ColorArgument::Invalid) {
        return ArgumentResult::ExitFailure;
      }
      if (color == ColorArgument::Accepted) {
        continue;
      }
      if (argument == "-h" || argument == "--help") {
        printUsage(std::cout);
        return ArgumentResult::ExitSuccess;
      }
      if (argument == "--check") {
        options.request.mode = lang::driver::SourceFormatMode::Check;
        continue;
      }
      if (argument == "--") {
        optionsEnded = true;
        continue;
      }
      if (!argument.empty() && argument.front() == '-') {
        std::cerr << "gti: unknown format option '" << argument << "'\n";
        return ArgumentResult::ExitFailure;
      }
    }
    if (argument.empty()) {
      std::cerr << "gti: format paths cannot be empty\n";
      return ArgumentResult::ExitFailure;
    }
    options.request.paths.emplace_back(argument);
  }
  return ArgumentResult::Run;
}

ArgumentResult parseScaffoldArguments(int argc, char *argv[],
                                      ScaffoldOptions &options) {
  for (int index = 2; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return ArgumentResult::ExitFailure;
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string argument = argv[index];
    if (argument == "-h" || argument == "--help") {
      printUsage(std::cout);
      return ArgumentResult::ExitSuccess;
    }
    if (argument == "--name") {
      if (++index >= argc) {
        std::cerr << "gti: missing package name after --name\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.packageName) {
        std::cerr << "gti: --name may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.packageName = argv[index];
      continue;
    }
    if (argument == "--git") {
      if (options.mode !=
          lang::driver::ProjectScaffoldMode::ExistingDirectory) {
        std::cerr << "gti: --git is supported only by gti init\n";
        return ArgumentResult::ExitFailure;
      }
      if (options.initializeGit) {
        std::cerr << "gti: --git may be specified only once\n";
        return ArgumentResult::ExitFailure;
      }
      options.initializeGit = true;
      continue;
    }
    if (!argument.empty() && argument.front() == '-') {
      std::cerr << "gti: unknown "
                << (options.mode ==
                            lang::driver::ProjectScaffoldMode::NewPackage
                        ? "new"
                        : "init")
                << " option '" << argument << "'\n";
      return ArgumentResult::ExitFailure;
    }
    if (!options.destination.empty()) {
      std::cerr << "gti: only one project destination may be specified\n";
      return ArgumentResult::ExitFailure;
    }
    options.destination = argument;
  }

  if (options.mode == lang::driver::ProjectScaffoldMode::NewPackage &&
      options.destination.empty()) {
    std::cerr << "gti: gti new requires a destination path\n";
    return ArgumentResult::ExitFailure;
  }
  if (options.destination.empty()) {
    options.destination = ".";
  }
  return ArgumentResult::Run;
}

std::string_view severityName(lang::DiagnosticSeverity severity) {
  switch (severity) {
  case lang::DiagnosticSeverity::Error:
    return "error";
  case lang::DiagnosticSeverity::Warning:
    return "warning";
  case lang::DiagnosticSeverity::Information:
    return "info";
  case lang::DiagnosticSeverity::Hint:
    return "hint";
  }
  return "error";
}

// Render source bytes as terminal text while retaining the compiler's byte
// spans. Tabs have a fixed four-column stop; control bytes cannot inject ANSI
// commands into a diagnostic. LLVM supplies Unicode column widths.
void reportSourceExcerpt(const lang::SourceSpan &span,
                         const lang::SourceManager &sources, Style style) {
  const auto location = sources.locate(span);
  const auto line = sources.line(span);
  if (line.find_first_not_of(" \t\r") == std::string_view::npos)
    return;
  const auto begin =
      std::clamp(span.start, location.lineStart, location.lineEnd) -
      location.lineStart;
  const auto end = std::clamp(span.end, location.lineStart, location.lineEnd) -
                   location.lineStart;
  std::string display;
  std::size_t columns = 0, markerStart = 0, markerEnd = 0;
  for (std::size_t offset = 0; offset < line.size();) {
    const auto start = offset;
    const auto *cursor =
        reinterpret_cast<const llvm::UTF8 *>(line.data() + offset);
    const auto *limit =
        reinterpret_cast<const llvm::UTF8 *>(line.data() + line.size());
    // On malformed UTF-8, escape one byte at a time. An illegal continuation
    // must not absorb an adjacent ASCII character or misplace the underline.
    offset += std::max(1U, llvm::getUTF8SequenceSize(cursor, limit));
    const auto bytes = line.substr(start, offset - start);
    const auto before = columns;
    if (bytes == "\t") {
      const auto width = 4 - columns % 4;
      display.append(width, ' ');
      columns += width;
    } else {
      const int width = llvm::sys::unicode::columnWidthUTF8(
          llvm::StringRef(bytes.data(), bytes.size()));
      if (width < 0) {
        constexpr char hex[] = "0123456789abcdef";
        for (const unsigned char byte : bytes) {
          display += "\\x";
          display += hex[byte >> 4];
          display += hex[byte & 15];
          columns += 4;
        }
      } else {
        display.append(bytes);
        columns += static_cast<std::size_t>(width);
      }
    }
    if (offset <= begin)
      markerStart = columns;
    else if (start <= begin)
      markerStart = before;
    if (start < end)
      markerEnd = columns;
  }
  const auto number = std::to_string(location.line);
  std::cerr << ' ' << number << " | " << display << '\n'
            << std::string(number.size() + 2, ' ') << "| "
            << std::string(markerStart, ' ')
            << terminalStyle.code(std::cerr, style) << '^';
  if (markerEnd > markerStart + 1)
    std::cerr << std::string(markerEnd - markerStart - 1, '~');
  std::cerr << terminalStyle.code(std::cerr, Style::Reset) << '\n';
}

// A file in a downloaded package is named by the package, not by the cache's
// content-addressed directories.
std::string displaySource(const std::string &source) {
  if (source.empty())
    return "<source>";
  if (auto shown = lang::driver::registrySourceDisplayPath(source))
    return std::move(*shown);
  return source;
}

void reportLocation(const lang::SourceSpan &span, std::string_view level,
                    std::string_view message,
                    const lang::SourceManager &sources) {
  const lang::SourceLocation location = sources.locate(span);
  std::cerr << displaySource(span.source) << ':' << location.line << ':'
            << location.column << ": "
            << terminalStyle.code(std::cerr, Style::Note) << level
            << terminalStyle.code(std::cerr, Style::Reset) << ": " << message
            << '\n';

  reportSourceExcerpt(span, sources, Style::Note);
}

void reportDiagnostic(const lang::Diagnostic &diagnostic,
                      const lang::SourceManager &sources) {
  const Style style = diagnostic.severity == lang::DiagnosticSeverity::Error
                          ? Style::Error
                      : diagnostic.severity == lang::DiagnosticSeverity::Warning
                          ? Style::Warning
                          : Style::Note;
  const lang::SourceLocation location = sources.locate(diagnostic.primary);
  std::cerr << displaySource(diagnostic.primary.source) << ':' << location.line
            << ':' << location.column << ": "
            << terminalStyle.code(std::cerr, style)
            << severityName(diagnostic.severity);
  if (!diagnostic.code.empty()) {
    std::cerr << '[' << diagnostic.code << ']';
  }
  std::cerr << terminalStyle.code(std::cerr, Style::Reset) << ": "
            << diagnostic.message << '\n';

  reportSourceExcerpt(diagnostic.primary, sources, style);

  for (const lang::RelatedDiagnostic &related : diagnostic.related) {
    reportLocation(related.span, "note", related.message, sources);
  }
  for (const std::string &hint : diagnostic.hints) {
    std::cerr << terminalStyle.code(std::cerr, Style::Note)
              << "help:" << terminalStyle.code(std::cerr, Style::Reset) << ' '
              << hint << '\n';
  }
  for (const lang::FixIt &fix : diagnostic.fixes) {
    std::cerr << terminalStyle.code(std::cerr, Style::Note)
              << "help:" << terminalStyle.code(std::cerr, Style::Reset) << ' '
              << fix.message << '\n';
  }
}

void reportDiagnostics(const std::vector<lang::Diagnostic> &diagnostics,
                       const lang::SourceManager &sources) {
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    reportDiagnostic(diagnostic, sources);
  }
}

int runRegistryAuthentication(const RegistryAuthenticationOptions &options) {
  if (options.registry == "shelf") {
    std::cerr << "gti: Shelf uses gti login, gti whoami and gti logout. "
                 "For automation set GTI_SHELF_TOKEN.\n";
    return exitCode(ExitStatus::Usage);
  }
  using namespace lang::driver;
  try {
    auto store = systemRegistryCredentialStore();
    auto providers = configuredRegistries(store);
    auto &registry = providers->get(options.registry);
    const auto info = registry.authentication();
    if (!info) {
      throw RegistryError("GTI-B1725",
                          "This registry backend does not support login.");
    }
    if (options.action == "login") {
      if (!store->available()) {
        throw RegistryError("GTI-B1724",
                            "Secure registry credential storage is "
                            "not available on this host; use "
                            "the configured token-env variable.");
      }
      if (!options.tokenStdin) {
        std::cerr << "Logging in to " << info->target.endpoint << " ("
                  << info->target.realm << ")\n";
      }
      if (options.token || options.tokenStdin) {
        loginRegistry(
            registry, *store,
            {.secret = lang::cli::readRegistryToken(options.tokenStdin)});
      } else {
        if (!info->passwordLogin) {
          throw RegistryError("GTI-B1725",
                              "This registry does not support "
                              "username/password login; use --token instead.");
        }
        RegistryPasswordLogin login;
        login.username = lang::cli::readRegistryUsername();
        login.password =
            lang::cli::readRegistrySecret("Password (input hidden): ");
        login.oneTimeCode = lang::cli::readRegistrySecret(
            "2FA code (input hidden; leave empty if disabled): ", true);
        login.permission = options.publish ? RegistryLoginPermission::Publish
                                           : RegistryLoginPermission::Read;
        loginRegistryWithPassword(registry, *store, login);
      }
      std::cout << "Saved " << options.registry << " credential in "
                << store->name() << ".\n";
    } else if (options.action == "logout") {
      logoutRegistry(registry, *store);
      std::cout << "Removed stored " << options.registry
                << " credential. "
                   "The server token has not been revoked.\n";
    } else {
      const auto selected = resolveRegistryCredential(*info, *store);
      std::cout << options.registry << ": " << info->target.endpoint << " ("
                << info->target.realm << ")\nCredential: ";
      if (selected.source == RegistryCredentialSource::Environment) {
        std::cout << "environment (" << info->tokenEnvironment << ")"
                  << (selected.credential ? "" : " — empty; anonymous");
      } else if (selected.source == RegistryCredentialSource::Stored) {
        std::cout << store->name();
      } else {
        std::cout << "anonymous"
                  << (store->available() ? ""
                                         : " (secure storage unavailable)");
      }
      std::cout << '\n';
    }
    if (options.action != "status" &&
        std::getenv(info->tokenEnvironment.c_str())) {
      std::cout << "Environment override " << info->tokenEnvironment
                << " remains set; unset it to use stored credentials.\n";
    }
    return exitCode(ExitStatus::Success);
  } catch (const RegistryError &error) {
    const auto diagnostic =
        lang::makeDiagnostic(error.code, lang::DiagnosticPhase::Driver,
                             lang::SourceSpan{}, error.what());
    reportDiagnostics({diagnostic}, {});
    return exitCode(ExitStatus::Compilation);
  }
}

struct DiagnosticSummary {
  std::size_t errors = 0;
  std::size_t warnings = 0;
};

DiagnosticSummary
summarizeDiagnostics(const std::vector<lang::Diagnostic> &diagnostics) {
  DiagnosticSummary summary;
  for (const lang::Diagnostic &diagnostic : diagnostics) {
    if (diagnostic.severity == lang::DiagnosticSeverity::Error) {
      ++summary.errors;
    } else if (diagnostic.severity == lang::DiagnosticSeverity::Warning) {
      ++summary.warnings;
    }
  }
  return summary;
}

void addDiagnosticSummary(DiagnosticSummary &destination,
                          const DiagnosticSummary &source) {
  destination.errors += source.errors;
  destination.warnings += source.warnings;
}

void reportDiagnosticSummary(std::ostream &stream,
                             const DiagnosticSummary &summary) {
  // Keep the summary payload contiguous: build --all reads child counts.
  const Style style = summary.errors     ? Style::Error
                      : summary.warnings ? Style::Warning
                                         : Style::Success;
  stream << terminalStyle.code(stream, style)
         << "Diagnostics: " << summary.errors
         << (summary.errors == 1 ? " error, " : " errors, ") << summary.warnings
         << (summary.warnings == 1 ? " warning" : " warnings")
         << terminalStyle.code(stream, Style::Reset) << '\n';
}

std::optional<DiagnosticSummary>
parseDiagnosticSummary(std::string_view output) {
  constexpr std::string_view prefix = "Diagnostics: ";
  const std::size_t start = output.rfind(prefix);
  if (start == std::string_view::npos) {
    return std::nullopt;
  }
  std::string_view fields = output.substr(start + prefix.size());
  DiagnosticSummary summary;
  const auto parseCount = [&](std::size_t &value) {
    const char *begin = fields.data();
    const char *end = begin + fields.size();
    const auto [next, error] = std::from_chars(begin, end, value);
    if (error != std::errc{} || next == begin) {
      return false;
    }
    fields.remove_prefix(static_cast<std::size_t>(next - begin));
    return true;
  };
  if (!parseCount(summary.errors) ||
      !(fields.starts_with(" error, ") || fields.starts_with(" errors, "))) {
    return std::nullopt;
  }
  fields.remove_prefix(fields.starts_with(" errors, ") ? 9 : 8);
  if (!parseCount(summary.warnings) ||
      !(fields.starts_with(" warning") || fields.starts_with(" warnings"))) {
    return std::nullopt;
  }
  return summary;
}

bool writeFile(const std::filesystem::path &path, std::string_view contents) {
  const lang::driver::ArtifactWriteStatus status =
      lang::driver::writeArtifact(path, contents);
  if (status == lang::driver::ArtifactWriteStatus::Success) {
    return true;
  }
  std::cerr << (status == lang::driver::ArtifactWriteStatus::OpenFailure
                    ? "gti: failed to open output file: "
                    : "gti: failed to write output file: ")
            << path << '\n';
  return false;
}

bool writeFileAtomically(const std::filesystem::path &path,
                         std::string_view contents,
                         std::string_view description = "build report") {
  const std::filesystem::path staged = lang::driver::stagedArtifactPath(path);
  lang::driver::TemporaryArtifact cleanup(staged, true);
  const lang::driver::ArtifactWriteStatus written =
      lang::driver::writeArtifact(staged, contents);
  if (written != lang::driver::ArtifactWriteStatus::Success) {
    std::cerr << "gti: failed to write staged " << description << " '"
              << staged.string() << "'\n";
    return false;
  }
  const lang::driver::ArtifactPublishResult published =
      lang::driver::publishArtifact(staged, path);
  if (!published.succeeded()) {
    std::cerr << "gti: failed to publish " << description << " '"
              << path.string() << "': " << published.error.message() << '\n';
    return false;
  }
  return true;
}

lang::driver::OptimizationOutputRequest
optimizationOutputRequest(const Options &options) {
  return {.capturePreMir = options.dumpMirBefore.has_value(),
          .capturePostMir = options.dumpMirAfter.has_value(),
          .captureReport = options.optimizationRemarks ||
                           options.optimizationReport.has_value()};
}

int publishOptimizationOutputs(
    const Options &options,
    const lang::driver::CompilationResult &compilation) {
  const auto publish = [&](const std::optional<std::filesystem::path> &path,
                           const std::optional<std::string> &contents,
                           std::string_view description) {
    if (!path) {
      return exitCode(ExitStatus::Success);
    }
    if (!contents) {
      std::cerr << "gti: internal compiler error: requested " << description
                << " was not captured\n";
      return exitCode(ExitStatus::Compilation);
    }
    if (const std::optional<std::filesystem::path> collision =
            lang::driver::findLoadedSourceCollision(*path,
                                                    compilation.sources)) {
      std::cerr << "gti: refusing to overwrite loaded source '"
                << collision->string() << "' with " << description << " '"
                << path->string() << "'\n";
      return exitCode(ExitStatus::Usage);
    }
    return writeFile(*path, *contents) ? exitCode(ExitStatus::Success)
                                       : exitCode(ExitStatus::Io);
  };

  int status = publish(options.dumpMirBefore, compilation.preOptimizationMir,
                       "pre-optimization MIR");
  if (status != exitCode(ExitStatus::Success)) {
    return status;
  }
  status = publish(options.dumpMirAfter, compilation.postOptimizationMir,
                   "post-optimization MIR");
  if (status != exitCode(ExitStatus::Success)) {
    return status;
  }
  if (options.optimizationReport) {
    if (!compilation.optimizationReport) {
      std::cerr << "gti: internal compiler error: requested optimization "
                   "report was not captured\n";
      return exitCode(ExitStatus::Compilation);
    }
    const std::optional<std::string> report = serializeOptimizationReportJson(
        *compilation.optimizationReport,
        optimizationLevelName(options.optimization));
    status = publish(options.optimizationReport, report, "optimization report");
    if (status != exitCode(ExitStatus::Success)) {
      return status;
    }
  }
  if (options.optimizationRemarks) {
    if (!compilation.optimizationReport) {
      std::cerr << "gti: internal compiler error: requested optimization "
                   "remarks were not captured\n";
      return exitCode(ExitStatus::Compilation);
    }
    std::cerr << formatOptimizationRemarks(
        *compilation.optimizationReport,
        optimizationLevelName(options.optimization));
  }
  return exitCode(ExitStatus::Success);
}

void reportCapturedOutput(std::string_view output, std::string_view heading) {
  if (output.empty()) {
    return;
  }
  std::cerr << heading << output;
  if (output.back() != '\n') {
    std::cerr << '\n';
  }
}

void reportBackendDiagnosticLog(const lang::driver::DiagnosticLogResult &log) {
  if (log.succeeded()) {
    std::cerr << "gti: backend diagnostics saved at " << log.path.string()
              << '\n';
  } else {
    std::cerr << "gti: failed to save backend diagnostics: "
              << log.error.message() << '\n';
  }
}

void reportSavedRepresentation(
    const lang::driver::ExecutableBuildResult &result) {
  if (result.generatedSourceRetained) {
    const bool object =
        result.compilation.artifact &&
        result.compilation.artifact->kind == lang::BackendArtifactKind::Object;
    std::cerr << "gti: backend '" << (object ? "llvm" : "c++")
              << "' representation saved at " << result.generatedSource.string()
              << '\n';
  }
}

int reportCompilationFailure(
    const lang::driver::CompilationResult &compilation, bool verbose,
    const lang::driver::DiagnosticLogResult *savedLog = nullptr,
    std::ostream &summaryOutput = std::cout) {
  if (!compilation.succeeded()) {
    switch (compilation.status) {
    case lang::driver::CompilationStatus::FrontendFailure:
    case lang::driver::CompilationStatus::BackendFailure:
      reportDiagnostics(compilation.diagnostics, compilation.sources);
      break;
    case lang::driver::CompilationStatus::MirVerificationFailure:
      std::cerr << "gti: internal compiler error: MIR verification failed";
      if (!compilation.mirErrors.empty()) {
        std::cerr << ": " << compilation.mirErrors.front().message;
      }
      std::cerr << '\n';
      break;
    case lang::driver::CompilationStatus::Success:
      break;
    }
  }
  if (compilation.backendFailureDetails) {
    const auto log = savedLog == nullptr
                         ? lang::driver::writeDiagnosticLog(
                               *compilation.backendFailureDetails)
                         : *savedLog;
    reportBackendDiagnosticLog(log);
    // If preservation fails, never hide the only remaining developer evidence.
    if (verbose || !log.succeeded()) {
      reportCapturedOutput(*compilation.backendFailureDetails,
                           "gti: backend diagnostics:\n");
    }
  }
  DiagnosticSummary summary = summarizeDiagnostics(compilation.diagnostics);
  summary.errors = std::max<std::size_t>(summary.errors, 1);
  std::cerr.flush();
  reportDiagnosticSummary(summaryOutput, summary);
  return exitCode(ExitStatus::Compilation);
}

int reportBuildResult(const lang::driver::ExecutableBuildResult &result,
                      bool verbose, std::ostream &summaryOutput = std::cout) {
  const DiagnosticSummary diagnosticSummary =
      summarizeDiagnostics(result.compilation.diagnostics);
  const auto finishFailure = [&](int status) {
    DiagnosticSummary summary = diagnosticSummary;
    summary.errors = std::max<std::size_t>(summary.errors, 1);
    std::cerr.flush();
    reportDiagnosticSummary(summaryOutput, summary);
    return status;
  };
  if (result.compilation.succeeded() &&
      !result.compilation.diagnostics.empty()) {
    reportDiagnostics(result.compilation.diagnostics,
                      result.compilation.sources);
  }
  if (result.publication && result.succeeded()) {
    const auto &p = *result.publication;
    std::cerr << "gti: outputs " << p.plan.key
              << (p.cacheHit ? " reused" : " published") << '\n';
    if (verbose)
      for (const auto &file : p.files)
        std::cerr << "  " << file.name << " (" << file.owner << ", "
                  << file.size << " bytes)\n";
  }
  if (result.cache.warning) {
    std::cerr << *result.cache.warning << '\n';
  }
  if (verbose &&
      result.cache.status != lang::driver::BuildCacheStatus::NotConfigured) {
    std::cerr << "gti: cache ";
    switch (result.cache.status) {
    case lang::driver::BuildCacheStatus::NotConfigured:
      break;
    case lang::driver::BuildCacheStatus::Hit:
      std::cerr << "hit";
      break;
    case lang::driver::BuildCacheStatus::Miss:
      std::cerr << "miss";
      break;
    case lang::driver::BuildCacheStatus::RecoveredCorruption:
      std::cerr << "recovered";
      break;
    case lang::driver::BuildCacheStatus::Bypassed:
      std::cerr << "bypassed";
      break;
    }
    if (!result.cache.key.empty()) {
      std::cerr << ' ' << result.cache.key;
    }
    if (result.cache.detail) {
      std::cerr << " (" << *result.cache.detail << ')';
    }
    if (!result.cache.edit.empty())
      std::cerr << "; " << result.cache.edit;
    if (result.cache.codegenUnits)
      std::cerr << "; reused " << result.cache.reusedCodegenUnits << "/"
                << result.cache.codegenUnits << " LLVM code generation units";
    if (result.cache.nativeSources)
      std::cerr << "; reused " << result.cache.reusedNativeSources << "/"
                << result.cache.nativeSources << " native source objects";
    if (result.cache.packageCalls)
      std::cerr << "; reused compiled package code at "
                << result.cache.packageCalls << " call sites";
    if (result.cache.packageObjectUnits)
      std::cerr << "; reused " << result.cache.reusedPackageObjectUnits << "/"
                << result.cache.packageObjectUnits
                << " package specialization objects";
    if (result.cache.importedPackageInstances)
      std::cerr << "; imported " << result.cache.importedPackageInstances
                << " checked package instances before body lowering";
    if (result.cache.toolchainFunctions)
      std::cerr << "; bound " << result.cache.toolchainFunctions
                << " precompiled standard-library functions";
    if (const auto &bodies = result.cache.sourceCompiledPackageBodies;
        !bodies.empty()) {
      std::cerr << "; compiled " << bodies.size()
                << " non-generic package bodies from source (";
      for (std::size_t index = 0; index < bodies.size(); ++index)
        std::cerr << (index ? ", " : "") << bodies[index];
      std::cerr << ')';
    }
    if (!result.cache.unusedToolchainPackage.empty())
      std::cerr << "; did not use the precompiled standard library: "
                << result.cache.unusedToolchainPackage;
    if (result.cache.verifiedPackageUnits)
      std::cerr << "; reused package body verification for "
                << result.cache.verifiedPackageUnits << " source units";
    if (result.cache.checkedPackageFunctions)
      std::cerr << "; loaded checked body contracts for "
                << result.cache.checkedPackageFunctions << " package functions";
    if (result.cache.reusedParsedUnits)
      std::cerr << "; restored parsed bodies in "
                << result.cache.reusedParsedUnits << " source units";
    if (result.cache.reusedHirExpressions)
      std::cerr << "; restored HIR full-expression assignments for "
                << result.cache.reusedHirExpressions << " bodies";
    if (result.cache.restoredMirBoundaryChecks)
      std::cerr << "; " << result.cache.restoredMirBoundaryChecks
                << " restored MIR boundary checks";
    if (result.cache.reusedMirRoundBodies)
      std::cerr << "; " << result.cache.reusedMirRoundBodies
                << " MIR bodies reused between lowering rounds";
    if (result.cache.reusedVerifiedFunctions)
      std::cerr << "; reused " << result.cache.reusedVerifiedFunctions
                << " verified function bodies";
    if (result.cache.reusedProceduralBodies)
      std::cerr << "; reused " << result.cache.reusedProceduralBodies
                << " procedural macro body proofs";
    if (result.cache.restoredStagedConstantPrograms)
      std::cerr << "; restored " << result.cache.restoredStagedConstantPrograms
                << " compiled package constexpr programs";
    if (result.cache.restoredStagedMacroPrograms)
      std::cerr << "; restored " << result.cache.restoredStagedMacroPrograms
                << " compiled procedural macro programs";
    if (result.cache.rerunDependencyPrograms)
      std::cerr << "; reran " << result.cache.rerunDependencyPrograms
                << " dependency macro program"
                << (result.cache.rerunDependencyPrograms == 1 ? "" : "s");
    if (result.cache.preferredPackageSources)
      std::cerr << "; preferred previously required package sources";
    if (result.cache.restoredExpansions)
      std::cerr << "; reused " << result.cache.restoredExpansions
                << " dependency macro expansion"
                << (result.cache.restoredExpansions == 1 ? "" : "s");
    if (result.cache.restoredEvaluations)
      std::cerr << "; reused " << result.cache.restoredEvaluations
                << " dependency constant evaluation"
                << (result.cache.restoredEvaluations == 1 ? "" : "s");
    if (result.cache.reusedVerifiedLoanChecks)
      std::cerr << "; reused " << result.cache.reusedVerifiedLoanChecks
                << " function borrow checks";
    std::cerr << '\n';
  }
  for (const lang::driver::NativeCCompilationResult &compilation :
       result.cCompilations) {
    if (verbose && !compilation.command.empty()) {
      std::cerr << lang::driver::renderCommand(compilation.command) << '\n';
    }
    if (compilation.process.driverDiagnostic) {
      std::cerr << *compilation.process.driverDiagnostic << '\n';
    }
    if (verbose || !compilation.process.succeeded()) {
      const std::string prefix = compilation.process.succeeded()
                                     ? std::string{}
                                     : "gti: native source diagnostics for '" +
                                           compilation.source.string() + "':\n";
      reportCapturedOutput(compilation.process.output, prefix);
    }
  }
  for (const lang::driver::NativeCppCompilationResult &compilation :
       result.cppCompilations) {
    if (verbose && !compilation.command.empty()) {
      std::cerr << lang::driver::renderCommand(compilation.command) << '\n';
    }
    if (compilation.process.driverDiagnostic) {
      std::cerr << *compilation.process.driverDiagnostic << '\n';
    }
    if (verbose || !compilation.process.succeeded()) {
      const std::string prefix = compilation.process.succeeded()
                                     ? std::string{}
                                     : "gti: native source diagnostics for '" +
                                           compilation.source.string() + "':\n";
      reportCapturedOutput(compilation.process.output, prefix);
    }
  }
  if (verbose && !result.nativeCommand.empty()) {
    std::cerr << lang::driver::renderCommand(result.nativeCommand) << '\n';
  }
  if (result.driverDiagnostic) {
    std::cerr << *result.driverDiagnostic << '\n';
  }
  if (result.nativeProcess &&
      (verbose || (result.backendDiagnosticLog &&
                   !result.backendDiagnosticLog->succeeded()))) {
    reportCapturedOutput(result.nativeProcess->output,
                         result.nativeProcess->succeeded()
                             ? std::string_view{}
                             : "gti: backend diagnostics:\n");
  }

  switch (result.status) {
  case lang::driver::ExecutableBuildStatus::Success:
    return exitCode(ExitStatus::Success);
  case lang::driver::ExecutableBuildStatus::CompilationFailure:
    return reportCompilationFailure(
        result.compilation, verbose,
        result.backendDiagnosticLog ? &*result.backendDiagnosticLog : nullptr,
        summaryOutput);
  case lang::driver::ExecutableBuildStatus::OutputDirectoryFailure:
    return finishFailure(exitCode(ExitStatus::Io));
  case lang::driver::ExecutableBuildStatus::GeneratedArtifactFailure:
    std::cerr << (result.artifactWriteStatus ==
                          lang::driver::ArtifactWriteStatus::OpenFailure
                      ? "gti: failed to open backend representation file: "
                      : "gti: failed to write backend representation file: ")
              << result.generatedSource << '\n';
    return finishFailure(exitCode(ExitStatus::Io));
  case lang::driver::ExecutableBuildStatus::ToolchainConfigurationFailure:
    if (result.resourceError) {
      std::cerr << "gti: native runtime files were not found\n";
    }
    return finishFailure(exitCode(ExitStatus::ToolchainConfiguration));
  case lang::driver::ExecutableBuildStatus::NativeCCompilerFailure: {
    const lang::driver::NativeCCompilationResult &compilation =
        result.cCompilations.back();
    std::cerr << "gti: native source compiler failed for "
              << compilation.source.string() << " with exit code "
              << compilation.process.exitCode << '\n';
    reportSavedRepresentation(result);
    return finishFailure(compilation.process.exitCode);
  }
  case lang::driver::ExecutableBuildStatus::NativeCppCompilerFailure: {
    const lang::driver::NativeCppCompilationResult &compilation =
        result.cppCompilations.back();
    std::cerr << "gti: native source compiler failed for "
              << compilation.source.string() << " with exit code "
              << compilation.process.exitCode << '\n';
    reportSavedRepresentation(result);
    return finishFailure(compilation.process.exitCode);
  }
  case lang::driver::ExecutableBuildStatus::NativeObjectPublicationFailure:
    reportSavedRepresentation(result);
    return finishFailure(exitCode(ExitStatus::Io));
  case lang::driver::ExecutableBuildStatus::NativeCompilerFailure:
    std::cerr
        << terminalStyle.code(std::cerr, Style::Error)
        << "gti: backend failed while compiling and linking the executable "
        << "(exit code " << result.nativeProcess->exitCode << ')'
        << terminalStyle.code(std::cerr, Style::Reset) << '\n';
    reportSavedRepresentation(result);
    if (result.backendDiagnosticLog) {
      reportBackendDiagnosticLog(*result.backendDiagnosticLog);
    }
    return finishFailure(result.nativeProcess->exitCode);
  case lang::driver::ExecutableBuildStatus::ArtifactPublicationFailure:
    reportSavedRepresentation(result);
    return finishFailure(exitCode(ExitStatus::Io));
  case lang::driver::ExecutableBuildStatus::ArtifactPathConflict:
    return finishFailure(exitCode(ExitStatus::Usage));
  case lang::driver::ExecutableBuildStatus::BuildReportCaptureFailure:
    return finishFailure(exitCode(ExitStatus::Io));
  }
  return finishFailure(exitCode(ExitStatus::Compilation));
}

int runDirect(const Options &options, const char *driver) {
  const auto toolchain = cliToolchainLayout(driver);
  const lang::driver::AnalysisConfiguration configuration(
      lang::TargetInfo::host(), options.executionProfile,
      lang::driver::RuntimeProfile::Hosted, options.configurationFlags);
  const lang::TargetInfo &target = configuration.target();

  if (options.emitCpp && !lang::driver::cppBackendAvailable()) {
    std::cerr << "gti: --emit-cpp: "
              << lang::driver::cppBackendUnavailableMessage() << '\n';
    return exitCode(ExitStatus::Usage);
  }
  // Keep emit-only direct invocations silent by default for existing tooling.
  // Explicit --progress also enables observation for these modes.
  lang::cli::BuildProgress progress(
      terminalStyle, progressMode, options.input.filename().string(),
      "direct, " + lang::driver::targetTriple(target),
      lang::cli::optimizationNumber(options.optimization), options.verbose,
      progressSelected ||
          !(options.emitCpp || options.emitMir || options.emitLlvm ||
            options.emitBorrowDependencies || options.emitNativeHeader));

  if (options.emitCpp || options.emitNativeHeader || options.emitMir ||
      options.emitLlvm || options.emitBorrowDependencies) {
    // Direct mode is manifest-independent: command-line limits over defaults.
    const lang::driver::CompilationRequest request =
        lang::driver::CompilationRequest(
            options.input, toolchain.standardLibrary, target,
            options.optimization, options.standard, {},
            configuration.configurationFlags(),
            optimizationOutputRequest(options),
            lang::WarningPolicy(options.disabledWarnings), options.debugInfo,
            {},
            options.rawPointerAudit.value_or(lang::RawPointerAuditMode::Off),
            {}, {}, options.rawPointerAuditLibraryFindings.value_or(false))
            .withCompileLimits(
                lang::resolveCompileLimits({}, options.compileLimits));
    if (options.emitMir)
      lang::keepCheckedMir();
    const lang::driver::CompilationResult compilation =
        options.emitNativeHeader
            ? lang::driver::compileToNativeHeader(request, progress.observer())
        : options.emitMir
            ? lang::driver::compileToMir(
                  request,
                  {.normalizeLoanBookkeeping = options.mirNormalizeLoans,
                   .normalizeBorrowDependencies =
                       options.mirNormalizeBorrowDependencies},
                  progress.observer())
        : options.emitLlvm
            ? lang::driver::compileToLlvmIr(request, progress.observer())
        : options.emitBorrowDependencies
            ? lang::driver::compileToBorrowDependencies(request,
                                                        progress.observer())
            : lang::driver::compileToCpp(request, progress.observer());
    progress.suspend();
    if (!compilation.succeeded()) {
      // For compiler developers: the program the RFC 0021 check judged.
      if (options.emitMir && !lang::checkedMirText().empty() &&
          !lang::driver::findLoadedSourceCollision(options.output,
                                                   compilation.sources) &&
          !writeFile(options.output, lang::checkedMirText()))
        return exitCode(ExitStatus::Io);
      return reportCompilationFailure(compilation, options.verbose);
    }
    reportDiagnostics(compilation.diagnostics, compilation.sources);
    const int optimizationOutputStatus =
        publishOptimizationOutputs(options, compilation);
    if (optimizationOutputStatus != exitCode(ExitStatus::Success)) {
      return optimizationOutputStatus;
    }
    const lang::BackendArtifact &artifact = *compilation.artifact;
    if (const std::optional<std::filesystem::path> collision =
            lang::driver::findLoadedSourceCollision(options.output,
                                                    compilation.sources)) {
      std::cerr << "gti: refusing to overwrite loaded source '"
                << collision->string() << "' with emitted "
                << (options.emitNativeHeader ? "native header"
                    : options.emitMir        ? "MIR output"
                    : options.emitLlvm       ? "LLVM IR output"
                    : options.emitBorrowDependencies
                        ? "borrow-dependency output"
                        : "backend representation output")
                << " '" << options.output.string() << "'\n";
      return exitCode(ExitStatus::Usage);
    }
    if (!writeFile(options.output, artifact.contents)) {
      return exitCode(ExitStatus::Io);
    }
    std::cout << terminalStyle.code(std::cout, Style::Success) << "Emitted"
              << terminalStyle.code(std::cout, Style::Reset) << ' '
              << options.output << '\n';
    reportDiagnosticSummary(std::cout,
                            summarizeDiagnostics(compilation.diagnostics));
    progress.finish(true);
    return exitCode(ExitStatus::Success);
  }

  // An unselected backend is the target's default; --std and --keep-cpp
  // keep selecting the C++ backend they configure.
  const lang::BackendKind backend =
      options.backendSelected ? options.backend
      : options.keepCpp || options.standardSelected
          ? lang::BackendKind::Cpp
          : lang::defaultBackend(target);
  if (backend == lang::BackendKind::Cpp &&
      !lang::driver::cppBackendAvailable()) {
    std::cerr << "gti: "
              << (options.backendSelected ? "--backend cpp"
                  : options.keepCpp       ? "--keep-cpp"
                                          : "--std")
              << ": " << lang::driver::cppBackendUnavailableMessage() << '\n';
    return exitCode(ExitStatus::Usage);
  }
  const std::filesystem::path generatedSource =
      options.keepCpp
          ? std::filesystem::path(options.output.string() + ".gti.cpp")
      : backend == lang::BackendKind::Cpp
          ? lang::driver::temporaryCppPath(options.input)
          : lang::driver::temporaryArtifactPath(options.input, ".o");
  lang::driver::NativeInputs nativeInputs;
  nativeInputs.trailingArguments = options.compilerArguments;
  const lang::driver::ExecutableBuildResult result =
      lang::driver::buildExecutable(
          lang::driver::ExecutableBuildRequest(
              lang::driver::CompilationRequest(
                  options.input, toolchain.standardLibrary, target,
                  options.optimization, options.standard, {},
                  configuration.configurationFlags(),
                  optimizationOutputRequest(options),
                  lang::WarningPolicy(options.disabledWarnings),
                  options.debugInfo, {},
                  options.rawPointerAudit.value_or(
                      lang::RawPointerAuditMode::Off),
                  {}, {},
                  options.rawPointerAuditLibraryFindings.value_or(false))
                  .withBackend(backend)
                  .withLlvmCodegenUnits(options.codegenPolicy())
                  .withCompileLimits(
                      lang::resolveCompileLimits({}, options.compileLimits)),
              toolchain, generatedSource, options.output,
              lang::driver::discoverNativeCompiler(options.cxx),
              std::move(nativeInputs), options.keepCpp, false, options.verbose,
              std::nullopt, std::nullopt, std::nullopt,
              options.buildReport
                  ? std::optional<lang::driver::BuildReportRequest>(
                        {.output = *options.buildReport,
                         .producerExecutable = lang::executablePath(driver)})
                  : std::nullopt),
          progress.observer());
  progress.suspend();
  const int status = reportBuildResult(result, options.verbose);
  if (status != exitCode(ExitStatus::Success)) {
    return status;
  }
  const int optimizationOutputStatus =
      publishOptimizationOutputs(options, result.compilation);
  if (optimizationOutputStatus != exitCode(ExitStatus::Success)) {
    return optimizationOutputStatus;
  }
  if (options.buildReport) {
    if (!result.provenance) {
      std::cerr << "gti: internal compiler error: requested build report was "
                   "not captured\n";
      return exitCode(ExitStatus::Compilation);
    }
    if (!writeFileAtomically(
            *options.buildReport,
            lang::driver::serializeBuildProvenanceJson(*result.provenance))) {
      return exitCode(ExitStatus::Io);
    }
  }

  std::cout << terminalStyle.code(std::cout, Style::Success) << "Built"
            << terminalStyle.code(std::cout, Style::Reset) << ' '
            << options.output << '\n';
  if (options.buildReport) {
    std::cout << "Build report " << *options.buildReport << '\n';
  }
  if (options.keepCpp) {
    std::cout << "Kept backend representation " << generatedSource << '\n';
  }
  reportDiagnosticSummary(std::cout,
                          summarizeDiagnostics(result.compilation.diagnostics));
  progress.finish(true);
  return exitCode(ExitStatus::Success);
}

std::optional<std::filesystem::path> workingDirectory() {
  std::error_code error;
  const std::filesystem::path currentDirectory =
      std::filesystem::current_path(error);
  if (error) {
    std::cerr << "gti: failed to resolve the current directory: "
              << error.message() << '\n';
    return std::nullopt;
  }
  return currentDirectory;
}

void reportProjectPlan(const lang::driver::ProjectBuildPlan &plan,
                       ProjectCommand command) {
  std::cerr << "gti: package " << plan.packageName() << "@"
            << plan.packageVersion() << ", target " << plan.targetName() << " ["
            << plan.profileName() << ", "
            << lang::driver::targetTriple(plan.target()) << "]\n"
            << "gti: configuration -O"
            << lang::cli::optimizationNumber(plan.optimization());
  if (command != ProjectCommand::Check) {
    std::cerr << ", backend=" << lang::backendKindName(plan.backend());
  }
  std::cerr << ", execution-profile="
            << lang::executionProfileName(plan.target().executionProfile)
            << ", keep-representation=" << (plan.keepCpp() ? "true" : "false")
            << ", debug-info=" << (plan.debugInfo() ? "true" : "false") << '\n';
  if (!plan.configurationFlags().empty()) {
    std::cerr << "gti: defines";
    for (const std::string &flag : plan.configurationFlags()) {
      std::cerr << ' ' << flag;
    }
    std::cerr << '\n';
  }
  if (command == ProjectCommand::Check) {
    std::cerr << "gti: source " << plan.entry().string() << '\n';
  } else {
    std::cerr << "gti: output " << plan.output().string() << '\n';
  }
}

void reportProjectSuccess(std::ostream &stream, std::string_view action,
                          const lang::driver::ProjectBuildPlan &plan) {
  stream << terminalStyle.code(stream, Style::Success) << action
         << terminalStyle.code(stream, Style::Reset) << ' ' << plan.targetName()
         << " [" << plan.profileName() << ", "
         << lang::driver::targetTriple(plan.target()) << "] -> "
         << plan.output().string() << '\n';
}

int invokeProjectProgram(const lang::driver::ProjectBuildPlan &plan,
                         const ProjectOptions &options, bool skippedBuild) {
  std::vector<std::string> command{plan.output().string()};
  command.insert(command.end(), options.programArguments.begin(),
                 options.programArguments.end());
  std::cerr << terminalStyle.code(std::cerr, Style::Note)
            << (skippedBuild ? "Running existing" : "Running")
            << terminalStyle.code(std::cerr, Style::Reset) << ' '
            << plan.output().string();
  if (skippedBuild) {
    std::cerr << " (--no-build)";
  }
  std::cerr << '\n';
  const lang::driver::ProcessResult process = lang::driver::invokeProcess(
      command, {.outputMode = lang::driver::ProcessOutputMode::Inherit,
                .captureSuccessfulOutput = false,
                .description = "program",
                .environment = programColorEnvironment()});
  if (process.driverDiagnostic) {
    std::cerr << *process.driverDiagnostic << '\n';
  }
  return process.exitCode;
}

// Resolves the project command's selected target. Omitting `--target`
// keeps the build host, so an existing manifest needs no change. An
// explicit triple is parsed with the compiler's own vocabulary; a malformed
// or unsupported spelling is a usage error, and a triple GTI can name but
// cannot lay out is a toolchain-configuration error.
struct ProjectTargetSelection {
  std::optional<lang::TargetInfo> target;
  int failure = 0;
};

ProjectTargetSelection selectProjectTarget(const ProjectOptions &options) {
  if (!options.targetTriple) {
    return {.target = lang::TargetInfo::host()};
  }
  // `run` and `test` execute the produced program on this machine. GTI
  // models no runner or emulator, so a foreign target is refused here
  // rather than left to fail as an exec-format error after a full build.
  if (options.command == ProjectCommand::Run ||
      options.command == ProjectCommand::Test ||
      options.command == ProjectCommand::Install) {
    const lang::TargetTripleParseResult requested =
        lang::parseTargetTripleResult(*options.targetTriple);
    const lang::TargetInfo host = lang::TargetInfo::host();
    if (requested.succeeded() &&
        lang::driver::targetTriple(*requested.target) !=
            lang::driver::targetTriple(host)) {
      std::cerr << "gti: " << projectCommandName(options.command)
                << (options.command == ProjectCommand::Install
                        ? " places the built program on this machine"
                        : " executes the built program on this machine")
                << " and cannot select target '" << *options.targetTriple
                << "'\n"
                << "gti: build it with gti build --target "
                << *options.targetTriple << '\n';
      return {.failure = exitCode(ExitStatus::Usage)};
    }
  }
  const lang::TargetTripleParseResult parsed =
      lang::parseTargetTripleResult(*options.targetTriple);
  if (!parsed.succeeded()) {
    std::cerr << "gti: invalid --target '" << *options.targetTriple
              << "': " << lang::targetTripleErrorMessage(parsed.error) << '\n';
    return {.failure = exitCode(ExitStatus::Usage)};
  }
  if (!parsed.target->supported()) {
    std::cerr << "gti: target '" << *options.targetTriple
              << "' has no supported GTI data layout\n";
    return {.failure = exitCode(ExitStatus::ToolchainConfiguration)};
  }
  return {.target = *parsed.target};
}

// `gti check` performs no native compilation, so it analyzes any supported
// target without a declared toolchain. Every command that publishes a native
// artifact fails closed instead of reusing host tools.
lang::driver::ToolchainSelectionPolicy
projectToolchainPolicy(const ProjectOptions &options) {
  return options.command == ProjectCommand::Check
             ? lang::driver::ToolchainSelectionPolicy::HostTools
             : lang::driver::ToolchainSelectionPolicy::DeclaredForNonHostTarget;
}

// The project facts a direct compilation has no concept of. They let a
// recorded report name the exact package, target, profile, and resolved
// project model that produced it.
lang::driver::BuildProjectProvenance
projectProvenance(const lang::driver::ProjectBuildPlan &plan) {
  return {.packageName = plan.packageName(),
          .packageVersion = plan.packageVersion(),
          .targetName = plan.targetName(),
          .targetKind = std::string(
              lang::driver::projectTargetKindName(plan.targetKind())),
          .profileName = plan.profileName(),
          .targetTriple = lang::driver::targetTriple(plan.target()),
          .modelIdentity = plan.projectModelIdentity(),
          .features = plan.features()};
}

lang::driver::CompilationRequest
projectBuildCompilation(const lang::driver::ProjectBuildPlan &plan,
                        const lang::driver::ToolchainLayout &toolchain) {
  return lang::driver::CompilationRequest(
             plan.entry(), toolchain.standardLibrary, plan.target(),
             plan.optimization(), plan.cppStandard(), plan.packageSources(),
             plan.configurationFlags(), {}, plan.warnings(), plan.debugInfo(),
             plan.packageWarnings(), plan.rawPointerAudit(),
             plan.programRequest(), plan.declaredConfigurationFlags(),
             plan.rawPointerAuditLibraryFindings())
      .withBackend(plan.backend())
      .withDeclarationGeneration(plan.generationPlan(), plan.targetName(),
                                 plan.profileName())
      .withCompileLimits(plan.compileLimits());
}

void reportUncompiledBuildScripts(const lang::driver::ProjectBuildPlan &plan) {
  for (const lang::driver::BuildScriptPlan &script : plan.buildScripts())
    if (script.source)
      lang::printUncompiledBuildScript(*script.source);
}

// Reports the targets a stopped build never analysed, unless it starts again
// from source.
class UnreachedTargets {
public:
  UnreachedTargets(const lang::driver::ProjectBuildPlan &plan,
                   const std::filesystem::path *startsAgain)
      : plan(plan), startsAgain(startsAgain) {}
  UnreachedTargets(const UnreachedTargets &) = delete;
  UnreachedTargets &operator=(const UnreachedTargets &) = delete;
  ~UnreachedTargets() {
    if (reached || (startsAgain && !startsAgain->empty()))
      return;
    const auto &dependencies = plan.compiledBuildDependencies();
    for (std::size_t i = started; i < dependencies.size(); ++i)
      lang::printUnreachedTarget(dependencies[i].targetName());
    lang::printUnreachedTarget(plan.targetName());
  }

  std::size_t started = 0; // Of the plan's dependencies.
  bool reached = false;    // The plan's own target.

private:
  const lang::driver::ProjectBuildPlan &plan;
  const std::filesystem::path *startsAgain;
};

int buildProjectPlan(
    const lang::driver::ProjectBuildPlan &plan, const ProjectOptions &options,
    const lang::driver::ToolchainLayout &toolchain,
    const lang::SourceManager *diagnosticSources = nullptr,
    const char *driver = nullptr,
    std::optional<lang::driver::BuildProvenance> *capturedProvenance = nullptr,
    DiagnosticSummary *capturedDiagnostics = nullptr,
    std::vector<std::string> *capturedTestCases = nullptr,
    lang::driver::CompiledLibrarySnapshots *selectedLibraries = nullptr,
    lang::driver::ProjectLibrarySnapshot *capturedLibrary = nullptr,
    std::filesystem::path *unsupportedLibrary = nullptr) {
  const lang::PhaseTimeScope buildTime("gti-build-target", plan.targetName());
  lang::driver::CompiledLibrarySnapshots localLibraries;
  auto &libraries = selectedLibraries ? *selectedLibraries : localLibraries;
  if (options.useCache)
    lang::driver::ProjectRecords::open(plan.workspaceRoot() /
                                       "build/gti/cache");
  if (options.useCache && !capturedLibrary) {
    lang::driver::BuildMemo::open(plan.workspaceRoot() /
                                  "build/gti/cache/memo");
    if (const auto loaded = lang::driver::BuildMemo::find(
            "sources " + plan.output().string())) {
      std::vector<std::filesystem::path> files;
      for (const auto name : std::views::split(*loaded, '\x1e'))
        if (const std::filesystem::path file(
                std::string(name.begin(), name.end()));
            file.extension() == ".gti")
          files.push_back(file);
      lang::SourcePrefetch::start(std::move(files));
    }
  }
  // Configuration precedence: an explicit command-line option, then the
  // manifest's declared toolchain for the selected target, then the existing
  // environment/default discovery order. A declared toolchain deliberately
  // outranks GTI_CXX/CXX, because those describe the host.
  const lang::driver::ResolvedProjectToolchain &declaredToolchain =
      plan.toolchain();
  const std::optional<std::string> selectedCxx =
      options.cxx ? options.cxx
      : declaredToolchain.declared()
          ? std::optional<std::string>(declaredToolchain.cxx)
          : std::nullopt;
  const std::optional<std::string> selectedCc =
      options.cc ? options.cc
      : declaredToolchain.declared() && !declaredToolchain.cc.empty()
          ? std::optional<std::string>(declaredToolchain.cc)
          : std::nullopt;
  std::optional<std::string> cCompiler;
  const bool dependencyCSources =
      std::any_of(plan.nativeInputs().dependencyGroups.begin(),
                  plan.nativeInputs().dependencyGroups.end(),
                  [](const lang::driver::NativeDependencyGroup &group) {
                    return !group.cSources.empty();
                  });
  if (!plan.buildScripts().empty() || !plan.nativeInputs().cSources.empty() ||
      dependencyCSources) {
    cCompiler = lang::driver::discoverCCompiler(selectedCc);
  }
  const std::string cppCompiler =
      lang::driver::discoverNativeCompiler(selectedCxx);
  std::vector<std::string> compilers{cppCompiler};
  if (cCompiler)
    compilers.push_back(*cCompiler);
  const auto identified = lang::driver::identifyCompilers(std::move(compilers));
  lang::driver::NativeInputs nativeInputs = plan.nativeInputs();
  const unsigned nativeJobs = options.jobs.value_or(
      std::min(4u, std::max(1u, std::thread::hardware_concurrency())));
  const unsigned bodyJobs = options.jobs.value_or(
      std::min(8u, std::max(1u, std::thread::hardware_concurrency())));
  const bool runsScripts =
      !plan.buildScripts().empty() && !plan.compiledLibrary();
  // The plan that a library is built for has its scripts, too.
  if (!runsScripts && !capturedLibrary)
    reportUncompiledBuildScripts(plan);
  const auto startScripts = [&] {
    const std::string hostCppCompiler =
        lang::driver::targetTriple(plan.target()) ==
                lang::driver::targetTriple(lang::TargetInfo::host())
            ? cppCompiler
            : lang::driver::discoverNativeCompiler();
    return lang::driver::startBuildScripts(
        plan, {.cCompiler = cCompiler.value_or("cc"),
               .cppCompiler = cppCompiler,
               .hostCppCompiler = hostCppCompiler,
               .compilerIdentity = std::string(version),
               .hostToolchain = toolchain,
               .jobs = nativeJobs,
               .verbose = options.verbose});
  };
  // Scripts run while the libraries are built.
  std::future<lang::driver::BuildScriptExecutionResult> buildScripts;
  if (runsScripts && !plan.compiledBuildDependencies().empty())
    buildScripts = startScripts();
  UnreachedTargets unreached(plan, unsupportedLibrary);
  for (const auto &dependency : plan.compiledBuildDependencies()) {
    ++unreached.started;
    lang::driver::ProjectLibrarySnapshot artifact;
    const bool optional = std::any_of(
        plan.compiledImports().begin(), plan.compiledImports().end(),
        [&](const auto &edge) {
          return edge.artifact == dependency.output() && edge.automatic;
        });
    const int status =
        buildProjectPlan(dependency, options, toolchain, diagnosticSources,
                         driver, nullptr, nullptr, nullptr, &libraries,
                         &artifact, optional ? unsupportedLibrary : nullptr);
    if (status != exitCode(ExitStatus::Success))
      return status;
    try {
      libraries.retain(dependency.output(), std::move(artifact.bytes),
                       std::move(artifact.sourceFiles),
                       std::move(artifact.packageProof));
    } catch (const std::exception &error) {
      std::cerr << "gti: compiled library: " << error.what() << '\n';
      return exitCode(ExitStatus::Compilation);
    }
  }
  if (plan.compiledLibrary() &&
      ((!plan.compiledLibrary()->packageCode && !plan.buildScripts().empty()) ||
       !plan.bindgenImports().empty())) {
    if (unsupportedLibrary && capturedLibrary) {
      *unsupportedLibrary = plan.manifestPath();
      return exitCode(ExitStatus::Usage);
    }
    std::cerr << "gti: compiled library producers do not support native build "
                 "scripts or bindgen imports in this profile\n";
    return exitCode(ExitStatus::Usage);
  }
  lang::cli::BuildProgress progress(
      terminalStyle, progressMode, plan.targetName(),
      plan.profileName() + ", " + lang::driver::targetTriple(plan.target()),
      lang::cli::optimizationNumber(plan.optimization()), options.verbose);
  if (runsScripts) {
    const lang::driver::BuildScriptExecutionResult scripts = [&] {
      const lang::ProgressScope scriptProgress(
          progress.observer(), lang::ProgressPhase::NativeDependency);
      return (buildScripts.valid() ? std::move(buildScripts) : startScripts())
          .get();
    }();
    if (!scripts.succeeded()) {
      progress.suspend();
      const lang::SourceManager emptySources;
      const lang::SourceManager &sources =
          scripts.diagnosticSources      ? *scripts.diagnosticSources
          : diagnosticSources == nullptr ? emptySources
                                         : *diagnosticSources;
      reportDiagnostics(scripts.diagnostics, sources);
      DiagnosticSummary summary = summarizeDiagnostics(scripts.diagnostics);
      summary.errors = std::max<std::size_t>(summary.errors, 1);
      if (capturedDiagnostics != nullptr) {
        *capturedDiagnostics = summary;
      }
      std::cerr.flush();
      reportDiagnosticSummary(options.testJson ? std::cerr : std::cout,
                              summary);
      return exitCode(ExitStatus::Compilation);
    }
    nativeInputs = *scripts.nativeInputs;
    for (const lang::driver::BuildScriptOutcome &outcome : scripts.outcomes) {
      if (options.verbose && !outcome.output.empty()) {
        progress.writeMessage(outcome.output);
      }
      std::ostringstream summary;
      summary << terminalStyle.code(std::cerr, Style::Success)
              << (outcome.reused ? "Reused" : "Built")
              << terminalStyle.code(std::cerr, Style::Reset)
              << " native dependency " << outcome.packageIdentity << '\n';
      progress.writeMessage(summary.str());
    }
  }
  std::optional<lang::driver::BuildCachePolicy> cache;
  if (options.useCache) {
    cache = lang::driver::BuildCachePolicy{
        .root = plan.workspaceRoot() / "build" / "gti" / "cache",
        .sourceRoot = plan.workspaceRoot(),
        .compilerIdentity = std::string(version),
        .projectModelIdentity = plan.projectModelIdentity(),
    };
  } else if (options.verbose) {
    std::cerr << "gti: cache disabled by --no-cache\n";
  }

  // Provenance capture is only requested when the caller asked for it; the
  // driver then bypasses whole-program cache reuse so the record always
  // describes a performed native invocation.
  std::optional<lang::driver::BuildReportRequest> buildReport;
  if (options.buildReport && driver != nullptr) {
    buildReport = lang::driver::BuildReportRequest{
        .output = *options.buildReport,
        .producerExecutable = lang::executablePath(driver),
        .project = projectProvenance(plan),
        .verifyOnly = options.command == ProjectCommand::Verify};
  }

  std::vector<lang::driver::CompiledLibraryImport> imports;
  try {
    imports = libraries.select(plan.compiledImports());
  } catch (const std::exception &error) {
    progress.suspend();
    std::cerr << "gti: compiled library: " << error.what() << '\n';
    progress.finish(false);
    return exitCode(ExitStatus::Compilation);
  }
  // Unit flags describe the requested target. A recursively built dependency
  // keeps its single-unit producer contract even for an incremental consumer.
  const auto codegen =
      capturedLibrary ? lang::LlvmCodegenUnits{} : options.codegenPolicy(&plan);
  auto library = plan.compiledLibrary();
  if (library && capturedLibrary && unsupportedLibrary)
    library->automatic = true;
  unreached.reached = true;
  const lang::driver::ExecutableBuildResult result =
      lang::driver::buildExecutable(
          lang::driver::ExecutableBuildRequest(
              projectBuildCompilation(plan, toolchain)
                  .withMirLoweringJobs(bodyJobs)
                  .withLlvmCodegenUnits(codegen),
              toolchain, plan.generatedSource(), plan.output(), cppCompiler,
              nativeInputs, plan.keepCpp(), true, options.verbose,
              lang::driver::ManagedOutputPolicy{
                  .trustedRoot = plan.workspaceRoot(),
                  .outputRoot = plan.workspaceRoot() / "build" / "gti"},
              std::move(cCompiler), std::move(cache), std::move(buildReport),
              std::move(library), std::nullopt, std::move(imports), nativeJobs),
          progress.observer());
  progress.suspend();
  if (unsupportedLibrary && !result.sourceFallbackManifest.empty()) {
    *unsupportedLibrary = result.sourceFallbackManifest;
    return exitCode(ExitStatus::Compilation);
  }
  if (unsupportedLibrary && capturedLibrary &&
      result.libraryInterfaceNeedsSource) {
    *unsupportedLibrary = plan.manifestPath();
    return exitCode(ExitStatus::Compilation);
  }
  const int status = reportBuildResult(
      result, options.verbose, options.testJson ? std::cerr : std::cout);
  if (capturedDiagnostics != nullptr) {
    *capturedDiagnostics = summarizeDiagnostics(result.compilation.diagnostics);
  }
  if (capturedProvenance != nullptr) {
    *capturedProvenance = result.provenance;
  }
  if (capturedTestCases != nullptr) {
    *capturedTestCases = result.compilation.testCases;
  }
  if (capturedLibrary != nullptr && result.succeeded())
    *capturedLibrary = {result.compiledLibrarySnapshot,
                        result.compiledSourceFiles,
                        result.compiledPackageProof};
  if (options.useCache && !capturedLibrary)
    lang::driver::BuildMemo::save();
  progress.finish(status == exitCode(ExitStatus::Success),
                  result.cache.status == lang::driver::BuildCacheStatus::Hit);
  return status;
}

// Builds every declared target by delegating each one to a child `gti build
// <target>` invocation. Children are isolated whole-program builds, so a
// bounded number may run concurrently; the parent replays each child's
// captured output in deterministic target-name order and reports the first
// failing target's status regardless of scheduling.
int runProjectBuildAll(const ProjectOptions &options, const char *driver) {
  const std::optional<std::filesystem::path> currentDirectory =
      workingDirectory();
  if (!currentDirectory) {
    return exitCode(ExitStatus::Io);
  }

  lang::driver::ProjectBuildOverrides overrides;
  overrides.selection = options.selection;
  overrides.inspectSelection = options.planJson;
  overrides.optimization = options.optimization;
  overrides.cppStandard = options.standard;
  overrides.backend = options.backend;
  overrides.compileLimits = options.compileLimits;
  overrides.executionProfile = options.executionProfile;
  overrides.rawPointerAudit = options.rawPointerAudit;
  overrides.rawPointerAuditLibraryFindings =
      options.rawPointerAuditLibraryFindings;
  overrides.keepCpp = options.keepCpp;
  overrides.debugInfo = options.debugInfo;
  overrides.configurationFlags = options.configurationFlags;
  overrides.warningPolicy = lang::WarningPolicy(options.disabledWarnings);
  const ProjectTargetSelection selection = selectProjectTarget(options);
  if (!selection.target) {
    return selection.failure;
  }
  lang::driver::ProjectTargetSetResolutionResult resolution;
  std::vector<std::string> presets;
  if (options.allEnvironments) {
    using namespace lang::driver;
    const auto catalog = resolveProjectWorkspace(
        *currentDirectory, options.package, {.allowAcquisition = false},
        std::nullopt, {}, {.enumerateOnly = true});
    if (!catalog.succeeded()) {
      reportDiagnostics(catalog.diagnostics, catalog.sources);
      return exitCode(ExitStatus::Compilation);
    }
    for (const auto &preset :
         catalog.workspace->selectedPackage().manifest.environments())
      presets.push_back(preset.name);
    if (presets.empty()) {
      std::cerr << "gti: no environments declared\n";
      return exitCode(ExitStatus::Compilation);
    }
    std::sort(presets.begin(), presets.end());
    // Validate every graph before starting any child or package build script.
    std::vector<std::string> distinct;
    std::set<std::filesystem::path> outputs;
    for (const auto &preset : presets) {
      overrides.selection.environment = preset;
      auto child = resolveProjectBuild(ProjectBuildRequest(
          *currentDirectory, std::nullopt, options.profile, *selection.target,
          overrides, options.package,
          {.allowAcquisition = !(options.offline || options.locked)},
          RuntimeProfile::Hosted, projectToolchainPolicy(options),
          {.cCompiler = options.cc.has_value()}));
      if (!child.succeeded()) {
        reportDiagnostics(child.diagnostics, child.sources);
        return exitCode(ExitStatus::Compilation);
      }
      if (outputs.insert(child.plan->output()).second) {
        resolution.plans.push_back(std::move(*child.plan));
        distinct.push_back(preset);
      }
    }
    presets = std::move(distinct);
  } else {
    resolution = lang::driver::resolveAllProjectTargets(
        lang::driver::ProjectBuildRequest(
            *currentDirectory, std::nullopt, options.profile, *selection.target,
            std::move(overrides), options.package,
            {.allowAcquisition = !(options.offline || options.locked)},
            lang::driver::RuntimeProfile::Hosted,
            projectToolchainPolicy(options),
            {.cCompiler = options.cc.has_value()}));
    if (!resolution.succeeded()) {
      reportDiagnostics(resolution.diagnostics, resolution.sources);
      return exitCode(ExitStatus::Compilation);
    }
  }
  const std::size_t targetCount = resolution.plans.size();
  const unsigned hardwareJobs =
      std::max(1u, std::thread::hardware_concurrency());
  const unsigned requestedJobs =
      options.jobs ? static_cast<unsigned>(*options.jobs) : hardwareJobs;
  const bool parallelCodegen = std::any_of(
      resolution.plans.begin(), resolution.plans.end(),
      [&](const auto &plan) { return options.codegenPolicy(&plan).units > 1; });
  const unsigned jobBudget =
      parallelCodegen ? std::min(requestedJobs, hardwareJobs) : requestedJobs;
  const std::size_t boundedJobs = std::min<std::size_t>(targetCount, jobBudget);
  if (options.verbose) {
    std::cerr << "gti: building " << targetCount << " targets with "
              << boundedJobs << " parallel jobs\n";
  }

  const bool childColor =
      terminalStyle.enabled(std::cout) || terminalStyle.enabled(std::cerr);
  lang::cli::BuildProgress progress(terminalStyle, progressMode, "all targets",
                                    options.profile, 0, options.verbose);
  const auto childCommand = [&](const lang::driver::ProjectBuildPlan &plan,
                                std::size_t index) {
    std::vector<std::string> command{
        driver,   "build", plan.targetName(), "--profile", options.profile,
        "--jobs", "1"};
    if (options.allEnvironments) {
      command[2] = "--environment";
      command.insert(command.begin() + 3, presets[index]);
    }
    for (const auto &feature : options.selection.features) {
      command.emplace_back("--feature");
      command.push_back(feature);
    }
    // Children are captured, so resolve auto against the parent's destinations.
    command.emplace_back(childColor ? "--color=always" : "--color=never");
    // Captured child telemetry would not be live and would make replay depend
    // on elapsed times. The parent reports the actual target wait instead.
    command.emplace_back("--progress=never");
    if (options.package) {
      command.emplace_back("--package");
      command.push_back(*options.package);
    }
    if (options.targetTriple) {
      command.emplace_back("--target");
      command.push_back(*options.targetTriple);
    }
    if (options.cxx) {
      command.emplace_back("--cxx");
      command.push_back(*options.cxx);
    }
    if (options.cc) {
      command.emplace_back("--cc");
      command.push_back(*options.cc);
    }
    if (options.standard) {
      command.emplace_back("--std");
      command.emplace_back(lang::cli::cppStandardName(*options.standard));
    }
    const auto codegen = options.codegenPolicy(&plan);
    if (options.incremental.value_or(false))
      command.emplace_back("--incremental");
    else if (options.incremental == false)
      command.emplace_back("--no-incremental");
    if (codegen.units > 1 || options.codegenUnits || options.codegenThreads) {
      const unsigned budget =
          std::max(1u, hardwareJobs / static_cast<unsigned>(boundedJobs));
      if (options.codegenUnits) {
        command.emplace_back("--codegen-units");
        command.push_back(std::to_string(*options.codegenUnits));
      }
      command.emplace_back("--codegen-threads");
      command.push_back(std::to_string(
          codegen.threads == 0 ? std::min(budget, codegen.units)
                               : std::min(budget, codegen.threads)));
    }
    if (options.backend) {
      command.emplace_back("--backend");
      command.emplace_back(lang::backendKindName(*options.backend));
    }
    if (options.optimization) {
      command.emplace_back("-O" + std::to_string(lang::cli::optimizationNumber(
                                      *options.optimization)));
    }
    if (options.executionProfile) {
      command.emplace_back("--execution-profile");
      command.emplace_back(
          lang::executionProfileName(*options.executionProfile));
    }
    if (options.rawPointerAudit) {
      command.emplace_back(
          "--raw-pointer-audit=" +
          std::string(lang::rawPointerAuditModeName(*options.rawPointerAudit)));
    }
    if (options.rawPointerAuditLibraryFindings) {
      command.emplace_back(*options.rawPointerAuditLibraryFindings
                               ? "--raw-pointer-audit-library-findings"
                               : "--no-raw-pointer-audit-library-findings");
    }
    if (options.keepCpp) {
      command.emplace_back(*options.keepCpp ? "--keep-cpp" : "--no-keep-cpp");
    }
    if (options.debugInfo) {
      command.emplace_back(*options.debugInfo ? "--debug-info"
                                              : "--no-debug-info");
    }
    for (const std::string &flag : options.configurationFlags) {
      command.emplace_back("-D");
      command.push_back(flag);
    }
    for (const std::string &group : options.disabledWarnings) {
      command.emplace_back("-Wno-" + group);
    }
    if (options.offline) {
      command.emplace_back("--offline");
    }
    if (options.locked) {
      command.emplace_back("--locked");
    }
    if (!options.useCache) {
      command.emplace_back("--no-cache");
    }
    if (options.verbose) {
      command.emplace_back("--verbose");
    }
    return command;
  };

  std::vector<lang::driver::StartedProcess> running;
  running.reserve(targetCount);
  std::size_t nextToStart = 0;
  const auto startNext = [&]() {
    const lang::driver::ProjectBuildPlan &plan = resolution.plans[nextToStart];
    running.push_back(lang::driver::startProcess(
        childCommand(plan, nextToStart),
        {.captureSuccessfulOutput = true,
         .description = "build of target '" + plan.targetName() + "'"}));
    ++nextToStart;
  };
  while (nextToStart < std::min(boundedJobs, targetCount)) {
    startNext();
  }

  int firstFailure = exitCode(ExitStatus::Success);
  DiagnosticSummary diagnosticSummary;
  for (std::size_t index = 0; index < targetCount; ++index) {
    lang::ProgressScope targetProgress(
        progress.observer(), lang::ProgressPhase::Targets,
        "waiting for " + resolution.plans[index].targetName() + " [" +
            std::to_string(index + 1) + "/" + std::to_string(targetCount) +
            "]");
    const lang::driver::ProcessResult result = running[index].wait();
    targetProgress.finish();
    if (nextToStart < targetCount) {
      startNext();
    }
    const lang::driver::ProjectBuildPlan &plan = resolution.plans[index];
    if (const std::optional<DiagnosticSummary> childSummary =
            parseDiagnosticSummary(result.output)) {
      addDiagnosticSummary(diagnosticSummary, *childSummary);
    } else if (!result.succeeded()) {
      ++diagnosticSummary.errors;
    }
    if (result.succeeded()) {
      std::cout << (!childColor || terminalStyle.enabled(std::cout)
                        ? result.output
                        : lang::cli::withoutStyles(result.output));
      continue;
    }
    std::cerr << (!childColor || terminalStyle.enabled(std::cerr)
                      ? result.output
                      : lang::cli::withoutStyles(result.output));
    if (result.driverDiagnostic) {
      std::cerr << *result.driverDiagnostic << '\n';
    }
    std::cerr << "gti: build --all: target '" << plan.targetName() << "' "
              << terminalStyle.code(std::cerr, Style::Error) << "failed"
              << terminalStyle.code(std::cerr, Style::Reset)
              << " with exit code " << result.exitCode << '\n';
    if (firstFailure == exitCode(ExitStatus::Success)) {
      firstFailure = result.exitCode;
    }
  }
  if (firstFailure == exitCode(ExitStatus::Success)) {
    std::cout << terminalStyle.code(std::cout, Style::Success) << "Built"
              << terminalStyle.code(std::cout, Style::Reset) << ' '
              << targetCount << (targetCount == 1 ? " target" : " targets")
              << " [" << options.profile << "]\n";
  }
  std::cerr.flush();
  reportDiagnosticSummary(std::cout, diagnosticSummary);
  progress.finish(firstFailure == exitCode(ExitStatus::Success));
  return firstFailure;
}

// Generates manifest-declared bindgen imports into the plan's synthetic
// package source roots before source loading. Notes (native preprocessor
// output, importer skip reports) print on failure or under --verbose; the
// generated file itself carries the full skip report.
int generateProjectBindgenImports(const lang::driver::ProjectBuildPlan &plan,
                                  const lang::SourceManager &sources,
                                  bool verbose, std::ostream &statusStream) {
  if (plan.compiledLibrary() && !plan.bindgenImports().empty()) {
    std::cerr
        << "gti: compiled library producers do not support bindgen imports "
           "in this profile\n";
    return exitCode(ExitStatus::Usage);
  }
  if (plan.bindgenImports().empty()) {
    return exitCode(ExitStatus::Success);
  }
  const lang::driver::BindgenImportGenerationResult generation =
      lang::driver::generateBindgenImports(
          plan, lang::driver::discoverBindgenClang(), version);
  for (const lang::driver::BindgenImportOutcome &outcome :
       generation.outcomes) {
    if (verbose || !outcome.succeeded()) {
      for (const std::string &note : outcome.notes) {
        std::cerr << note << '\n';
      }
    }
    switch (outcome.status) {
    case lang::driver::BindgenImportStatus::Generated:
      statusStream << "Generated bindings " << outcome.alias << " ("
                   << outcome.importedCount << " imported, "
                   << outcome.skippedCount << " skipped) -> "
                   << outcome.output.string() << '\n';
      break;
    case lang::driver::BindgenImportStatus::Reused:
      if (verbose) {
        statusStream << "Reused bindings " << outcome.alias << " -> "
                     << outcome.output.string() << '\n';
      }
      break;
    case lang::driver::BindgenImportStatus::PreprocessingFailure:
    case lang::driver::BindgenImportStatus::GenerationFailure:
    case lang::driver::BindgenImportStatus::PublicationFailure:
      break;
    }
    reportDiagnostics(outcome.diagnostics, sources);
  }
  return generation.succeeded() ? exitCode(ExitStatus::Success)
                                : exitCode(ExitStatus::Compilation);
}

// `gti install --path <dir>` resolves the project from that directory instead
// of the current one.
std::optional<std::filesystem::path>
projectDirectory(const ProjectOptions &options) {
  if (!options.projectPath) {
    return workingDirectory();
  }
  std::error_code error;
  const std::filesystem::path directory =
      std::filesystem::absolute(*options.projectPath, error);
  if (error || !std::filesystem::is_directory(directory, error)) {
    std::cerr << "gti: --path '" << options.projectPath->string()
              << "' is not a directory\n";
    return std::nullopt;
  }
  return directory;
}

lang::driver::InstalledProgram
installedProgram(const lang::driver::ProjectBuildPlan &plan) {
  return {.name = plan.output().filename().string(),
          .package = plan.packageName(),
          .version = plan.packageVersion(),
          .target = plan.targetName(),
          .profile = plan.profileName(),
          .source = plan.packageRoot()};
}

int reportInstallRefusal(const lang::driver::InstallResult &result) {
  std::cerr << "gti: " << result.message << '\n';
  if (result.status == lang::driver::InstallStatus::Conflict) {
    std::cerr << "gti: use --force to replace it\n";
    return exitCode(ExitStatus::Usage);
  }
  return exitCode(ExitStatus::Io);
}

// Installed programs are only convenient when their directory is searched.
bool searchedByPath(const std::filesystem::path &directory) {
  const char *path = std::getenv("PATH");
  if (path == nullptr) {
    return false;
  }
  std::string_view remaining = path;
  while (true) {
    const std::size_t separator = remaining.find(':');
    const std::string_view entry = remaining.substr(0, separator);
    if (!entry.empty() && lang::driver::artifactPathsAlias(
                              std::filesystem::path(entry), directory)) {
      return true;
    }
    if (separator == std::string_view::npos) {
      return false;
    }
    remaining.remove_prefix(separator + 1);
  }
}

int runProjectAttempt(
    const ProjectOptions &options, const char *driver,
    const std::vector<std::filesystem::path> &sourceOnlyLibraries,
    std::filesystem::path &unsupportedLibrary,
    bool *traceDestinationSafe = nullptr) {
  const std::optional<std::filesystem::path> currentDirectory =
      projectDirectory(options);
  if (!currentDirectory) {
    return exitCode(options.projectPath ? ExitStatus::Usage : ExitStatus::Io);
  }

  lang::driver::ProjectBuildOverrides overrides;
  overrides.selection = options.selection;
  overrides.inspectSelection = options.planJson;
  overrides.automaticLibraries = options.command != ProjectCommand::Check &&
                                 !options.emitMir && !options.buildReport;
  overrides.sourceOnlyLibraries = sourceOnlyLibraries;
  overrides.optimization = options.optimization;
  overrides.cppStandard = options.standard;
  overrides.backend = options.backend;
  overrides.compileLimits = options.compileLimits;
  overrides.executionProfile = options.executionProfile;
  overrides.rawPointerAudit = options.rawPointerAudit;
  overrides.rawPointerAuditLibraryFindings =
      options.rawPointerAuditLibraryFindings;
  overrides.keepCpp = options.keepCpp;
  overrides.debugInfo = options.debugInfo;
  overrides.configurationFlags = options.configurationFlags;
  overrides.warningPolicy = lang::WarningPolicy(options.disabledWarnings);
  const ProjectTargetSelection selection = selectProjectTarget(options);
  if (!selection.target) {
    return selection.failure;
  }
  lang::driver::ProjectResolutionResult resolution = [&] {
    const lang::PhaseTimeScope graphTime("gti-build-project-resolution");
    return lang::driver::resolveProjectBuild(lang::driver::ProjectBuildRequest(
        *currentDirectory, options.target, options.profile, *selection.target,
        std::move(overrides), options.package,
        {.requireLock = true,
         .allowAcquisition = !(options.offline || options.locked ||
                               options.noBuild || options.planJson)},
        lang::driver::RuntimeProfile::Hosted, projectToolchainPolicy(options),
        {.cCompiler = options.cc.has_value()}));
  }();
  if (!resolution.succeeded()) {
    reportDiagnostics(resolution.diagnostics, resolution.sources);
    return exitCode(ExitStatus::Compilation);
  }

  if (options.planJson) {
    std::cout << resolution.selectionJson;
    return exitCode(ExitStatus::Success);
  }
  const lang::driver::ProjectBuildPlan &plan = *resolution.plan;
  if (options.timeTrace &&
      (lang::driver::artifactPathsAlias(*options.timeTrace, plan.entry()) ||
       lang::driver::artifactPathsAlias(*options.timeTrace,
                                        plan.manifestPath()) ||
       lang::driver::artifactPathsAlias(*options.timeTrace, plan.output()) ||
       lang::driver::artifactPathsAlias(*options.timeTrace,
                                        plan.generatedSource()))) {
    if (traceDestinationSafe)
      *traceDestinationSafe = false;
    std::cerr
        << "gti: --time-trace must not overwrite a project input or output\n";
    return exitCode(ExitStatus::Usage);
  }
  if (options.bundleMacos &&
      (plan.target().os != "macos" || lang::TargetInfo::host().os != "macos" ||
       !plan.macosBundle() ||
       plan.targetKind() != lang::driver::ProjectTargetKind::Executable)) {
    std::cerr << "gti: --bundle macos requires a macOS host and executable "
                 "target with macos-bundle settings\n";
    return exitCode(ExitStatus::Usage);
  }
  if ((plan.compiledLibrary() || !plan.compiledImports().empty()) &&
      options.emitMir) {
    std::cerr
        << "gti: compiled-library targets do not support --emit-mir "
           "in this profile; use gti check for artifact-aware validation\n";
    return exitCode(ExitStatus::Usage);
  }
  if (options.command == ProjectCommand::Run &&
      plan.targetKind() != lang::driver::ProjectTargetKind::Executable) {
    if (plan.targetKind() == lang::driver::ProjectTargetKind::Test)
      std::cerr << "gti: target '" << plan.targetName()
                << "' is a test target; use gti test " << plan.targetName()
                << "\n";
    else
      std::cerr << "gti: target '" << plan.targetName()
                << "' is not an executable target\n";
    return exitCode(ExitStatus::Usage);
  }
  std::optional<lang::driver::InstallRequest> install;
  if (options.command == ProjectCommand::Install) {
    if (plan.targetKind() != lang::driver::ProjectTargetKind::Executable) {
      std::cerr << "gti: target '" << plan.targetName() << "' is a "
                << lang::driver::projectTargetKindName(plan.targetKind())
                << " target; gti install installs executable targets\n";
      return exitCode(ExitStatus::Usage);
    }
    install = lang::driver::InstallRequest{.root = *options.installRoot,
                                           .executable = plan.output(),
                                           .program = installedProgram(plan),
                                           .force = options.force};
    // Refuse before a possibly long release build; installProgram repeats
    // the check under the install record lock.
    if (const std::optional<lang::driver::InstallResult> refusal =
            lang::driver::checkInstallDestination(*install)) {
      return reportInstallRefusal(*refusal);
    }
  }
  if (options.verbose) {
    reportProjectPlan(plan, options.command);
  }
  if (options.noBuild) {
    const lang::driver::ManagedOutputPolicy managed{
        .trustedRoot = plan.workspaceRoot(),
        .outputRoot = plan.workspaceRoot() / "build" / "gti"};
    if (const std::optional<std::string> diagnostic =
            lang::driver::managedExecutableDiagnostic(managed, plan.output())) {
      std::cerr << *diagnostic << '\n'
                << "gti: build target '" << plan.targetName()
                << "' before using --no-build\n";
      return exitCode(ExitStatus::Io);
    }
    return invokeProjectProgram(plan, options, true);
  }
  if (!(options.command == ProjectCommand::Check &&
        (plan.compiledLibrary() || !plan.compiledImports().empty()))) {
    std::ostream &bindgenStream =
        options.command == ProjectCommand::Run ? std::cerr : std::cout;
    const int bindgenStatus = generateProjectBindgenImports(
        plan, resolution.sources, options.verbose, bindgenStream);
    if (bindgenStatus != exitCode(ExitStatus::Success)) {
      return bindgenStatus;
    }
  }
  const auto toolchain = cliToolchainLayout(driver);

  if (options.command == ProjectCommand::Build && options.emitMir) {
    lang::cli::BuildProgress progress(
        terminalStyle, progressMode, plan.targetName(),
        plan.profileName() + ", " + lang::driver::targetTriple(plan.target()),
        lang::cli::optimizationNumber(plan.optimization()), options.verbose);
    const lang::driver::CompilationResult compilation =
        lang::driver::compileToMir(
            lang::driver::CompilationRequest(
                plan.entry(), toolchain.standardLibrary, plan.target(),
                plan.optimization(), plan.cppStandard(), plan.packageSources(),
                plan.configurationFlags(), {}, plan.warnings(), false,
                plan.packageWarnings(), plan.rawPointerAudit(),
                plan.programRequest(), plan.declaredConfigurationFlags(),
                plan.rawPointerAuditLibraryFindings())
                .withDeclarationGeneration(plan.generationPlan(),
                                           plan.targetName(),
                                           plan.profileName())
                .withCompileLimits(plan.compileLimits()),
            progress.observer());
    progress.suspend();
    if (!compilation.succeeded()) {
      return reportCompilationFailure(compilation, options.verbose);
    }
    reportDiagnostics(compilation.diagnostics, compilation.sources);
    std::filesystem::path output = plan.output();
    output += ".mir";
    if (const std::optional<std::filesystem::path> collision =
            lang::driver::findLoadedSourceCollision(output,
                                                    compilation.sources)) {
      std::cerr << "gti: refusing to overwrite loaded source '"
                << collision->string() << "' with emitted MIR output '"
                << output.string() << "'\n";
      return exitCode(ExitStatus::Usage);
    }
    std::error_code directoryError;
    std::filesystem::create_directories(output.parent_path(), directoryError);
    if (directoryError || !writeFile(output, compilation.artifact->contents)) {
      return exitCode(ExitStatus::Io);
    }
    std::cout << terminalStyle.code(std::cout, Style::Success) << "Emitted MIR"
              << terminalStyle.code(std::cout, Style::Reset) << ' '
              << plan.targetName() << " [" << plan.profileName() << ", "
              << lang::driver::targetTriple(plan.target()) << "] -> "
              << output.string() << '\n';
    reportDiagnosticSummary(std::cout,
                            summarizeDiagnostics(compilation.diagnostics));
    progress.finish(true);
    return exitCode(ExitStatus::Success);
  }

  if (options.command == ProjectCommand::Check) {
    lang::cli::BuildProgress progress(
        terminalStyle, progressMode, plan.targetName(),
        plan.profileName() + ", " + lang::driver::targetTriple(plan.target()),
        lang::cli::optimizationNumber(plan.optimization()), options.verbose,
        true, lang::cli::ProgressOperation::Check);
    reportUncompiledBuildScripts(plan);
    const lang::driver::CheckResult result =
        plan.compiledLibrary() || !plan.compiledImports().empty()
            ? lang::driver::checkCompiledScalarProject(plan, toolchain,
                                                       progress.observer())
            : lang::driver::checkWithStandardLibraries(
                  lang::driver::CompilationRequest(
                      plan.entry(), toolchain.standardLibrary, plan.target(),
                      plan.optimization(), plan.cppStandard(),
                      plan.packageSources(), plan.configurationFlags(), {},
                      plan.warnings(), false, plan.packageWarnings(),
                      plan.rawPointerAudit(), plan.programRequest(),
                      plan.declaredConfigurationFlags(),
                      plan.rawPointerAuditLibraryFindings())
                      .forExecutable()
                      .withDeclarationGeneration(plan.generationPlan(),
                                                 plan.targetName(),
                                                 plan.profileName())
                      .withCompileLimits(plan.compileLimits()),
                  toolchain.runtimeLibrary, progress.observer());
    progress.suspend();
    if (!result.succeeded()) {
      if (result.driverDiagnostic)
        std::cerr << *result.driverDiagnostic << '\n';
      reportDiagnostics(result.diagnostics, result.sources);
      DiagnosticSummary summary = summarizeDiagnostics(result.diagnostics);
      summary.errors = std::max<std::size_t>(summary.errors, 1);
      std::cerr.flush();
      reportDiagnosticSummary(std::cout, summary);
      return exitCode(ExitStatus::Compilation);
    }
    reportDiagnostics(result.diagnostics, result.sources);
    std::cout << terminalStyle.code(std::cout, Style::Success) << "Checked"
              << terminalStyle.code(std::cout, Style::Reset) << ' '
              << plan.targetName() << " [" << plan.profileName() << ", "
              << lang::driver::targetTriple(plan.target()) << "] -> "
              << plan.entry().string() << '\n';
    reportDiagnosticSummary(std::cout,
                            summarizeDiagnostics(result.diagnostics));
    progress.finish(true);
    return exitCode(ExitStatus::Success);
  }

  std::optional<lang::driver::BuildProvenance> provenance;
  DiagnosticSummary diagnosticSummary;
  const int status = buildProjectPlan(
      plan, options, toolchain, &resolution.sources, driver, &provenance,
      &diagnosticSummary, nullptr, nullptr, nullptr, &unsupportedLibrary);
  if (status != exitCode(ExitStatus::Success)) {
    return status;
  }

  if (options.bundleMacos) {
    std::filesystem::path bundle;
    if (auto error = lang::driver::publishMacosBundle(plan, bundle)) {
      std::cerr << "gti: " << *error << '\n';
      return exitCode(ExitStatus::Io);
    }
    std::cout << "Bundled " << bundle.string() << '\n';
  }

  if (install) {
    const lang::driver::InstallResult installed =
        lang::driver::installProgram(*install);
    if (installed.status != lang::driver::InstallStatus::Installed &&
        installed.status != lang::driver::InstallStatus::Replaced) {
      return reportInstallRefusal(installed);
    }
    std::cout << terminalStyle.code(std::cout, Style::Success)
              << (installed.status == lang::driver::InstallStatus::Replaced
                      ? "Replaced"
                      : "Installed")
              << terminalStyle.code(std::cout, Style::Reset) << ' '
              << plan.targetName() << " [" << plan.profileName() << ", "
              << lang::driver::targetTriple(plan.target()) << "] -> "
              << installed.destination.string() << '\n';
    reportDiagnosticSummary(std::cout, diagnosticSummary);
    if (!searchedByPath(installed.destination.parent_path())) {
      std::cerr << "gti: note: " << installed.destination.parent_path().string()
                << " is not on PATH; add it to run installed programs by "
                   "name\n";
    }
    return exitCode(ExitStatus::Success);
  }

  std::ostream &statusStream =
      options.command == ProjectCommand::Run ? std::cerr : std::cout;
  reportProjectSuccess(statusStream, "Built", plan);
  if (options.buildReport) {
    if (!provenance) {
      std::cerr << "gti: internal compiler error: requested build report was "
                   "not captured\n";
      return exitCode(ExitStatus::Compilation);
    }
    if (provenance->outputs.empty() &&
        !writeFileAtomically(
            *options.buildReport,
            lang::driver::serializeBuildProvenanceJson(*provenance))) {
      return exitCode(ExitStatus::Io);
    }
    statusStream << "Build report " << options.buildReport->string() << '\n';
  }
  if (plan.keepCpp()) {
    statusStream << "Kept backend representation "
                 << plan.generatedSource().string() << '\n';
  }
  reportDiagnosticSummary(statusStream, diagnosticSummary);

  if (options.command == ProjectCommand::Run) {
    return invokeProjectProgram(plan, options, false);
  }
  return exitCode(ExitStatus::Success);
}

// Per-body work for the whole command; see gti/work_census.h.
// A cache hit reports zeros, which is the evidence that nothing was rebuilt.
struct WorkCensusReport {
  explicit WorkCensusReport(bool verbose) : enabled(verbose) {
    lang::traceInstanceWork = enabled;
  }
  bool enabled;
  ~WorkCensusReport() {
    if (!enabled)
      return;
    const lang::WorkCensus work = lang::workCensus();
    using lang::WorkKind;
    std::cerr << "gti: work: analysed " << work[WorkKind::SemanticFunctionBody]
              << " function bodies ("
              << work[WorkKind::SemanticFunctionInstance]
              << " generic instance analyses); lowered "
              << work[WorkKind::HirFunction] << " functions to HIR; lowered "
              << work[WorkKind::MirBody] << " MIR bodies in "
              << work[WorkKind::MirProgramRound] << " program passes; checked "
              << work[WorkKind::MirBodyVerification] << " MIR bodies; emitted "
              << work[WorkKind::LlvmBody] << " LLVM functions\n";
    std::cerr << "gti: instances:"
              << " effectRequests=" << work[WorkKind::InstanceEffectRequests]
              << " providerRequests="
              << work[WorkKind::InstanceProviderRequests]
              << " uniqueRequests=" << work[WorkKind::InstanceUniqueRequests]
              << " repeatedRequests="
              << work[WorkKind::InstanceRepeatedRequests]
              << " untrackedRequests="
              << work[WorkKind::InstanceUntrackedRequests]
              << " unavailable=" << work[WorkKind::InstanceUnavailable]
              << " ineligible=" << work[WorkKind::InstanceIneligible]
              << " cold=" << work[WorkKind::InstanceCold]
              << " rejected=" << work[WorkKind::InstanceRejected]
              << " localHits=" << work[WorkKind::InstanceLocalHits]
              << " sessionHits=" << work[WorkKind::InstanceSessionHits]
              << " demandFallbacks=" << work[WorkKind::InstanceDemandFallbacks]
              << "\n";
    const auto programs = lang::workBreakdown();
    using lang::WorkCategory;
    const auto report = [&](const char *name, WorkCategory category) {
      const auto &counts = programs[category];
      std::cerr << "gti: work: " << name;
      if (category != WorkCategory::Application)
        std::cerr << " attempts=" << counts[WorkKind::PreparationAttempt]
                  << " prepared=" << counts[WorkKind::Prepared]
                  << " executions=" << counts[WorkKind::Execution]
                  << " replays=" << counts[WorkKind::Replay] << " prepareUs="
                  << counts[WorkKind::PrepareNanoseconds] / 1000
                  << " executeUs="
                  << counts[WorkKind::ExecuteNanoseconds] / 1000
                  << " replayUs=" << counts[WorkKind::ReplayNanoseconds] / 1000;
      if (category == WorkCategory::Macro)
        std::cerr << " memoryHits=" << counts[WorkKind::MemoryHits]
                  << " proofHits=" << counts[WorkKind::ProofHits]
                  << " proofUs=" << counts[WorkKind::ProofNanoseconds] / 1000
                  << " plans=" << counts[WorkKind::NativePlans]
                  << " planUs=" << counts[WorkKind::PlanNanoseconds] / 1000
                  << " images=" << counts[WorkKind::NativeImages]
                  << " imageUs=" << counts[WorkKind::ImageNanoseconds] / 1000;
      std::cerr << " analysed=" << counts[WorkKind::SemanticFunctionBody]
                << " generic=" << counts[WorkKind::SemanticFunctionInstance]
                << " hir=" << counts[WorkKind::HirFunction]
                << " mir=" << counts[WorkKind::MirBody]
                << " passes=" << counts[WorkKind::MirProgramRound]
                << " checked=" << counts[WorkKind::MirBodyVerification] << "\n";
    };
    report("macro", WorkCategory::Macro);
    report("constant", WorkCategory::Constant);
    report("application", WorkCategory::Application);
  }
};

int runProject(const ProjectOptions &options, const char *driver,
               bool *traceDestinationSafe = nullptr) {
  const lang::PhaseTimeScope projectTime("gti-build-project");
  const WorkCensusReport workReport{options.verbose};
  lang::BackgroundRelease::start();
  struct StopBackgroundRelease {
    ~StopBackgroundRelease() { lang::BackgroundRelease::stop(); }
  } stopBackgroundRelease;
  lang::BuildInputs::record();
  std::vector<std::filesystem::path> sourceOnlyLibraries;
  while (true) {
    std::filesystem::path unsupported;
    const int status = runProjectAttempt(options, driver, sourceOnlyLibraries,
                                         unsupported, traceDestinationSafe);
    if (unsupported.empty())
      return status;
    if (std::find(sourceOnlyLibraries.begin(), sourceOnlyLibraries.end(),
                  unsupported) != sourceOnlyLibraries.end()) {
      std::cerr << "gti: failed to resolve source fallback for " << unsupported
                << '\n';
      return status;
    }
    if (options.verbose)
      std::cerr << "gti: using source interface for " << unsupported << '\n';
    sourceOnlyLibraries.push_back(std::move(unsupported));
  }
}

// Re-runs the build a recorded report describes and names every recorded
// fact the current tree no longer reproduces. The recorded report is read
// and never written: verification must not be able to repair its own
// evidence.
int runProjectVerify(const ProjectOptions &options, const char *driver) {
  const std::optional<std::filesystem::path> currentDirectory =
      workingDirectory();
  if (!currentDirectory) {
    return exitCode(ExitStatus::Io);
  }

  const std::filesystem::path &reportPath = *options.buildReport;
  std::ifstream reportStream(reportPath, std::ios::binary);
  if (!reportStream) {
    std::cerr << "gti: failed to read build report '" << reportPath.string()
              << "'\n";
    return exitCode(ExitStatus::Io);
  }
  const std::string reportText{std::istreambuf_iterator<char>(reportStream),
                               std::istreambuf_iterator<char>()};
  std::string parseError;
  const std::optional<lang::driver::BuildProvenance> recorded =
      lang::driver::parseBuildProvenanceJson(reportText, parseError);
  if (!recorded) {
    std::cerr << "gti: '" << reportPath.string()
              << "' is not a build report this compiler can verify: "
              << parseError << '\n';
    return exitCode(ExitStatus::Usage);
  }
  if (!recorded->project) {
    std::cerr << "gti: '" << reportPath.string()
              << "' records a direct compilation; gti verify reproduces "
                 "project builds recorded by gti build --build-report\n";
    return exitCode(ExitStatus::Usage);
  }

  lang::driver::ProjectBuildOverrides overrides;
  overrides.selection.features = recorded->project->features;
  overrides.optimization = options.optimization;
  overrides.cppStandard = options.standard;
  overrides.backend = options.backend;
  overrides.compileLimits = options.compileLimits;
  // Like the audit policy, recorded limits are replayed unless the command
  // line overrides them, so a build configured on its command line verifies.
  if (recorded->compileLimits)
    for (const lang::CompileLimitInfo &limit : lang::compileLimitTable())
      if (!overrides.compileLimits.find(limit))
        overrides.compileLimits.set(limit,
                                    (*recorded->compileLimits).*limit.field);
  overrides.executionProfile = options.executionProfile;
  overrides.rawPointerAudit =
      options.rawPointerAudit.value_or(recorded->rawPointerAudit);
  overrides.rawPointerAuditLibraryFindings =
      options.rawPointerAuditLibraryFindings.value_or(
          recorded->rawPointerAuditLibraryFindings);
  overrides.keepCpp = options.keepCpp;
  overrides.debugInfo = options.debugInfo.value_or(recorded->debugInfo);
  overrides.configurationFlags = options.configurationFlags;
  overrides.warningPolicy = lang::WarningPolicy(options.disabledWarnings);
  // The record names the target it was built for. Reproducing it on the
  // build host would verify a different build, so the recorded triple is
  // parsed back and selected exactly as `gti build --target` selected it.
  const lang::TargetTripleParseResult recordedTarget =
      lang::parseTargetTripleResult(recorded->project->targetTriple);
  if (!recordedTarget.succeeded() || !recordedTarget.target->supported()) {
    std::cerr << "gti: '" << reportPath.string() << "' records target triple '"
              << recorded->project->targetTriple
              << "', which this compiler cannot select\n";
    return exitCode(ExitStatus::Usage);
  }
  const bool recordedHostTarget =
      lang::driver::targetTriple(*recordedTarget.target) ==
      lang::driver::targetTriple(lang::TargetInfo::host());
  lang::driver::ProjectResolutionResult resolution =
      lang::driver::resolveProjectBuild(lang::driver::ProjectBuildRequest(
          *currentDirectory, recorded->project->targetName,
          recorded->project->profileName, *recordedTarget.target,
          std::move(overrides), recorded->project->packageName,
          {.requireLock = true,
           .allowAcquisition = !(options.offline || options.locked)},
          lang::driver::RuntimeProfile::Hosted,
          recordedHostTarget ? lang::driver::ToolchainSelectionPolicy::HostTools
                             : lang::driver::ToolchainSelectionPolicy::
                                   DeclaredForNonHostTarget,
          {.cCompiler = options.cc.has_value()}));
  if (!resolution.succeeded()) {
    reportDiagnostics(resolution.diagnostics, resolution.sources);
    std::cerr << "gti: cannot resolve the recorded package '"
              << recorded->project->packageName << "' target '"
              << recorded->project->targetName << "' [profile "
              << recorded->project->profileName << "] from "
              << currentDirectory->string() << '\n';
    return exitCode(ExitStatus::Compilation);
  }

  const lang::driver::ProjectBuildPlan &plan = *resolution.plan;
  if (options.verbose) {
    reportProjectPlan(plan, options.command);
  }
  {
    const int bindgenStatus = generateProjectBindgenImports(
        plan, resolution.sources, options.verbose, std::cout);
    if (bindgenStatus != exitCode(ExitStatus::Success)) {
      return bindgenStatus;
    }
  }
  const auto toolchain = cliToolchainLayout(driver);
  std::optional<lang::driver::BuildProvenance> rebuilt;
  const int status = buildProjectPlan(plan, options, toolchain,
                                      &resolution.sources, driver, &rebuilt);
  if (status != exitCode(ExitStatus::Success)) {
    std::cerr << "gti: the recorded build no longer completes; '"
              << reportPath.string() << "' cannot be reproduced\n";
    return status;
  }
  if (!rebuilt) {
    std::cerr << "gti: internal compiler error: verification build captured "
                 "no provenance\n";
    return exitCode(ExitStatus::Compilation);
  }

  const std::vector<lang::driver::BuildProvenanceDifference> differences =
      lang::driver::compareBuildProvenance(*recorded, *rebuilt);
  if (!differences.empty()) {
    std::cerr << "gti: build report '" << reportPath.string()
              << "' does not describe this tree\n";
    for (const lang::driver::BuildProvenanceDifference &difference :
         differences) {
      std::cerr << "gti:   " << difference.subject << ": " << difference.field
                << "\ngti:     recorded: " << difference.expected
                << "\ngti:     rebuilt:  " << difference.actual << '\n';
    }
    std::cerr << "gti: " << differences.size()
              << (differences.size() == 1 ? " difference\n" : " differences\n");
    return exitCode(ExitStatus::Verification);
  }

  reportProjectSuccess(std::cout, "Verified", plan);
  std::cout << "Build report " << reportPath.string()
            << " reproduced: " << recorded->source.units.size()
            << " source units, " << recorded->runtime.headers.size()
            << " runtime headers, the runtime archive, the native compiler "
               "identity, the native command, and the produced artifact\n";
  return exitCode(ExitStatus::Success);
}

int runProjectTests(const ProjectOptions &options, const char *driver) {
  const WorkCensusReport workReport{options.verbose};
  auto failure = [&](int status, std::string message) {
    if (options.testJson) {
      lang::driver::TestRunSummary summary;
      summary.listOnly = options.test.listOnly;
      summary.runnerErrors = 1;
      summary.exitCode = status;
      summary.diagnostic = std::move(message);
      lang::driver::writeTestSummaryJson(std::cout, summary);
    }
    return status;
  };
  const std::optional<std::filesystem::path> currentDirectory =
      workingDirectory();
  if (!currentDirectory) {
    return failure(exitCode(ExitStatus::Io),
                   "cannot resolve working directory");
  }

  lang::driver::ProjectBuildOverrides overrides;
  overrides.selection = options.selection;
  overrides.inspectSelection = options.planJson;
  overrides.optimization = options.optimization;
  overrides.cppStandard = options.standard;
  overrides.backend = options.backend;
  overrides.compileLimits = options.compileLimits;
  overrides.executionProfile = options.executionProfile;
  overrides.rawPointerAudit = options.rawPointerAudit;
  overrides.rawPointerAuditLibraryFindings =
      options.rawPointerAuditLibraryFindings;
  overrides.keepCpp = options.keepCpp;
  overrides.debugInfo = options.debugInfo;
  overrides.configurationFlags = options.configurationFlags;
  overrides.warningPolicy = lang::WarningPolicy(options.disabledWarnings);
  const ProjectTargetSelection selection = selectProjectTarget(options);
  if (!selection.target) {
    return failure(selection.failure, "cannot select test target");
  }
  lang::driver::ProjectTestResolutionResult resolution =
      lang::driver::resolveProjectTests(lang::driver::ProjectBuildRequest(
          *currentDirectory, options.target, options.profile, *selection.target,
          std::move(overrides), options.package,
          {.requireLock = true,
           .allowAcquisition = !(options.offline || options.locked)},
          lang::driver::RuntimeProfile::Hosted, projectToolchainPolicy(options),
          {.cCompiler = options.cc.has_value()}));
  if (!resolution.succeeded()) {
    reportDiagnostics(resolution.diagnostics, resolution.sources);
    return failure(exitCode(ExitStatus::Compilation),
                   "cannot resolve test project");
  }

  {
    const int bindgenStatus = generateProjectBindgenImports(
        resolution.plans.front(), resolution.sources, options.verbose,
        std::cerr);
    if (bindgenStatus != exitCode(ExitStatus::Success)) {
      return failure(bindgenStatus, "test binding generation failed");
    }
  }
  const auto toolchain = cliToolchainLayout(driver);
  DiagnosticSummary diagnosticSummary;
  std::vector<lang::driver::TestSuiteCommand> suites;
  lang::driver::TestSuiteDiscovery discovery;
  // Avoid a second source load when there is only one suite to build.
  const bool preselect = resolution.plans.size() > 1 &&
                         (options.test.filter || !options.test.skips.empty());
  for (const auto &plan : resolution.plans) {
    if (options.verbose)
      reportProjectPlan(plan, ProjectCommand::Test);
    if (preselect) {
      if (auto excluded =
              discovery.excludedSuite(projectBuildCompilation(plan, toolchain),
                                      plan.targetName(), options.test)) {
        if (options.verbose)
          std::cerr << "Skipping test " << plan.targetName()
                    << " (no selected cases)\n";
        suites.push_back(std::move(*excluded));
        continue;
      }
    }
    std::cerr << terminalStyle.code(std::cerr, Style::Note) << "Building test"
              << terminalStyle.code(std::cerr, Style::Reset) << ' '
              << plan.targetName() << '\n';
    DiagnosticSummary buildSummary;
    std::vector<std::string> testCases;
    const int buildStatus =
        buildProjectPlan(plan, options, toolchain, &resolution.sources, nullptr,
                         nullptr, &buildSummary, &testCases);
    if (buildStatus != exitCode(ExitStatus::Success))
      return failure(buildStatus,
                     "test suite build failed: " + plan.targetName());
    addDiagnosticSummary(diagnosticSummary, buildSummary);
    reportProjectSuccess(std::cerr, "Built", plan);
    if (plan.keepCpp())
      std::cerr << "Kept backend representation "
                << plan.generatedSource().string() << '\n';
    suites.push_back({plan.targetName(), plan.output(), std::move(testCases)});
  }
  auto execution = options.test;
  execution.retainOutput = false;
  execution.inheritLegacyOutput = !options.testJson;
  execution.jobs = options.jobs.value_or(1);
  execution.environment = programColorEnvironment();
  lang::driver::TestRunObserver observer;
  observer.inventory = [&](std::string_view target,
                           std::span<const lang::driver::TestSelection> tests) {
    if (options.testJson)
      lang::driver::writeTestInventoryJson(std::cout, target, tests);
    else if (execution.listOnly) {
      for (const auto &test : tests)
        if (test.selected)
          std::cout << target << ": " << test.name << '\n';
    } else
      std::cerr << terminalStyle.code(std::cerr, Style::Note) << "Testing"
                << terminalStyle.code(std::cerr, Style::Reset) << ' ' << target
                << '\n';
  };
  if (options.testJson) {
    observer.started = [&](std::string_view target, std::string_view name) {
      lang::driver::writeTestStartedJson(std::cout, target, name);
    };
    observer.finished = [&](const lang::driver::TestCaseReport &report) {
      lang::driver::writeTestFinishedJson(std::cout, report);
    };
  } else {
    observer.finished = [&](const lang::driver::TestCaseReport &report) {
      const bool passed = report.status == lang::driver::TestCaseStatus::Passed;
      const auto suite =
          std::find_if(suites.begin(), suites.end(), [&](const auto &s) {
            return s.target == report.target;
          });
      if (suite != suites.end() && suite->tests.empty()) {
        if (report.diagnostic)
          std::cerr << *report.diagnostic << '\n';
        std::cerr << terminalStyle.code(std::cerr,
                                        passed ? Style::Success : Style::Error)
                  << (passed ? "Passed" : "Failed")
                  << terminalStyle.code(std::cerr, Style::Reset) << ' '
                  << report.target;
        if (!passed)
          std::cerr << " (exit code " << report.exitCode << ')';
        std::cerr << '\n';
        return;
      }
      std::cerr << "  [" << report.target << "] " << report.name << " ... "
                << terminalStyle.code(std::cerr,
                                      passed ? Style::Success : Style::Error)
                << lang::driver::testCaseStatusName(report.status)
                << terminalStyle.code(std::cerr, Style::Reset) << " ("
                << report.durationMs << " ms";
      if (!passed)
        std::cerr << ", exit code " << report.exitCode;
      std::cerr << ")\n";
      if (!report.output.empty()) {
        std::istringstream lines(report.output);
        for (std::string line; std::getline(lines, line);)
          std::cerr << "    " << line << '\n';
      }
      if (report.diagnostic)
        std::cerr << "    " << *report.diagnostic << '\n';
    };
  }
  TestInterruptScope interrupts;
  observer.interruption = [] { return static_cast<int>(testInterruptSignal); };
  const auto result = lang::driver::runTestSuites(suites, execution, observer);
  if (options.testJson)
    lang::driver::writeTestSummaryJson(std::cout, result.summary);
  const auto &summary = result.summary;
  if (summary.diagnostic)
    std::cerr << "gti: " << *summary.diagnostic << '\n';
  std::cerr << "Test result: " << terminalStyle.code(std::cerr, Style::Success)
            << summary.passed << " passed"
            << terminalStyle.code(std::cerr, Style::Reset);
  const auto failures = summary.failed + summary.crashed + summary.timedOut +
                        summary.runnerErrors;
  if (failures)
    std::cerr << ", " << terminalStyle.code(std::cerr, Style::Error) << failures
              << " failed" << terminalStyle.code(std::cerr, Style::Reset);
  if (summary.skipped)
    std::cerr << ", " << summary.skipped << " skipped";
  if (summary.listOnly)
    std::cerr << ", " << summary.selected << " listed";
  std::cerr << '\n';
  reportDiagnosticSummary(std::cerr, diagnosticSummary);
  if (options.testJson && !std::cout) {
    std::cerr << "gti: failed to write test report\n";
    return exitCode(ExitStatus::Io);
  }
  return summary.exitCode;
}

int runFetch(const FetchOptions &options) {
  const std::optional<std::filesystem::path> currentDirectory =
      workingDirectory();
  if (!currentDirectory) {
    return exitCode(ExitStatus::Io);
  }

  // Fetch is the lock's only writer: it resolves the manifest closure
  // without requiring gti.lock, materializes every pinned git source (or
  // verifies the store when offline), and records the result.
  lang::driver::WorkspaceResolutionResult resolution =
      lang::driver::resolveProjectWorkspace(
          *currentDirectory, std::nullopt,
          {.requireLock = options.locked,
           .allowAcquisition = !options.offline,
           .acquireRegistry = !options.offline,
           .materializeRegistry = true,
           .fetchDependency = options.dependency,
           .includeOptionalDependencies = true});
  if (!resolution.succeeded()) {
    reportDiagnostics(resolution.diagnostics, resolution.sources);
    return exitCode(ExitStatus::Compilation);
  }

  const lang::driver::ProjectWorkspace &workspace = *resolution.workspace;
  const lang::driver::DependencyLock lock =
      lang::driver::lockFromWorkspace(workspace);
  const std::filesystem::path lockPath =
      lang::driver::dependencyLockPath(workspace.root());

  std::error_code existsError;
  const bool lockExists =
      std::filesystem::is_regular_file(lockPath, existsError) && !existsError;
  const auto packageCount = lock.packages.size() + lock.registryPackages.size();
  if (packageCount == 0 && !lockExists) {
    std::cout << "No git dependencies to lock\n";
    return exitCode(ExitStatus::Success);
  }

  for (const lang::driver::LockedGitPackage &package : lock.packages) {
    std::cout << "Locked " << package.name << '@' << package.version << " git+"
              << package.url << '#' << package.revision << '\n';
  }
  for (const auto &package : lock.registryPackages) {
    std::cout << "Locked " << package.package << '@' << package.version
              << " registry " << package.registry << '\n';
  }
  const std::string dependencyDescription =
      lock.registryPackages.empty() ? " git dependenc" : " dependenc";

  // The lock now names the scripts a build would run. Carry approvals for
  // unchanged scripts forward and offer changed ones for review, so a bumped
  // dependency is ready to build after one fetch. --locked edits nothing.
  const auto reconcileApprovals = [&] {
    if (options.locked)
      return exitCode(ExitStatus::Success);
    const auto approvals = lang::driver::reconcileBuildScriptApprovals(
        workspace, lang::cli::interactiveBuildScriptReview());
    if (!approvals.succeeded()) {
      reportDiagnostics(approvals.diagnostics, approvals.sources);
      return exitCode(ExitStatus::Compilation);
    }
    if (!approvals.summary.empty())
      std::cout << approvals.summary << '\n';
    return exitCode(ExitStatus::Success);
  };

  const std::string rendered = lang::driver::renderDependencyLock(lock);
  if (lockExists) {
    std::ifstream existing(lockPath, std::ios::binary);
    const std::string current{std::istreambuf_iterator<char>(existing),
                              std::istreambuf_iterator<char>()};
    if (existing && current == rendered) {
      std::cout << "gti.lock is up to date (" << packageCount
                << dependencyDescription << (packageCount == 1 ? "y" : "ies")
                << ")\n";
      return reconcileApprovals();
    }
  }
  if (options.locked) {
    std::cerr << "gti: --locked refuses to change gti.lock; run `gti fetch` "
                 "without --locked to reconcile it\n";
    return exitCode(ExitStatus::Compilation);
  }
  std::string writeError;
  if (!lang::driver::writeDependencyLock(workspace.root(), lock, writeError)) {
    std::cerr << "gti: failed to write gti.lock: " << writeError << '\n';
    return exitCode(ExitStatus::Io);
  }
  std::cout << "Wrote " << lockPath.string() << " (" << packageCount
            << dependencyDescription << (packageCount == 1 ? "y" : "ies")
            << ")\n";
  return reconcileApprovals();
}

std::optional<std::filesystem::path>
installRoot(const std::optional<std::filesystem::path> &requested) {
  const lang::driver::InstallRootResult root =
      lang::driver::resolveInstallRoot(requested);
  if (!root.root) {
    std::cerr << "gti: " << root.error << '\n';
  }
  return root.root;
}

int runInstall(ProjectOptions options, const char *driver) {
#if defined(_WIN32)
  (void)options;
  (void)driver;
  std::cerr << "gti: gti install is not supported on Windows yet\n";
  return exitCode(ExitStatus::Usage);
#else
  options.installRoot = installRoot(options.installRoot);
  if (!options.installRoot) {
    return exitCode(ExitStatus::Usage);
  }
  if (!options.list) {
    return runProject(options, driver);
  }
  const lang::driver::InstalledProgramsResult installed =
      lang::driver::listInstalledPrograms(*options.installRoot);
  if (!installed.succeeded()) {
    std::cerr << "gti: " << installed.error << '\n';
    return exitCode(ExitStatus::Io);
  }
  if (installed.programs.empty()) {
    std::cout
        << "No programs installed in "
        << lang::driver::installBinDirectory(*options.installRoot).string()
        << '\n';
  }
  for (const lang::driver::InstalledProgram &program : installed.programs) {
    std::cout << program.name << ' ' << program.package << '@'
              << program.version << " [" << program.profile << "] -> "
              << (lang::driver::installBinDirectory(*options.installRoot) /
                  program.name)
                     .string()
              << '\n';
  }
  return exitCode(ExitStatus::Success);
#endif
}

int runUninstall(const UninstallOptions &options) {
#if defined(_WIN32)
  (void)options;
  std::cerr << "gti: gti uninstall is not supported on Windows yet\n";
  return exitCode(ExitStatus::Usage);
#else
  const std::optional<std::filesystem::path> root =
      installRoot(options.installRoot);
  if (!root) {
    return exitCode(ExitStatus::Usage);
  }
  // Every name is attempted; the first failure decides the exit status.
  int status = exitCode(ExitStatus::Success);
  for (const std::string &name : options.names) {
    const lang::driver::UninstallResult result =
        lang::driver::uninstallProgram(*root, name);
    if (result.status != lang::driver::UninstallStatus::Removed) {
      std::cerr << "gti: " << result.message << '\n';
      if (status == exitCode(ExitStatus::Success)) {
        status = result.status == lang::driver::UninstallStatus::NotInstalled
                     ? exitCode(ExitStatus::Usage)
                     : exitCode(ExitStatus::Io);
      }
      continue;
    }
    if (result.fileMissing) {
      std::cerr << "gti: warning: " << result.destination.string()
                << " was already removed; dropped its install record\n";
    }
    std::cout << terminalStyle.code(std::cout, Style::Success) << "Removed"
              << terminalStyle.code(std::cout, Style::Reset) << ' ' << name
              << " -> " << result.destination.string() << '\n';
  }
  return status;
#endif
}

int runClean() {
  const std::optional<std::filesystem::path> currentDirectory =
      workingDirectory();
  if (!currentDirectory) {
    return exitCode(ExitStatus::Io);
  }
  const lang::driver::ProjectCleanResult result =
      lang::driver::cleanProject(*currentDirectory);
  if (!result.succeeded()) {
    reportDiagnostics(result.diagnostics, {});
    return result.status == lang::driver::ProjectCleanStatus::FilesystemFailure
               ? exitCode(ExitStatus::Io)
               : exitCode(ExitStatus::Compilation);
  }
  if (result.removedEntries == 0) {
    std::cout << "Nothing to clean at " << result.buildRoot.string() << '\n';
  } else {
    std::cout << "Cleaned " << result.buildRoot.string() << " ("
              << result.removedEntries << " entries)\n";
  }
  return exitCode(ExitStatus::Success);
}

int runMetadata(const MetadataOptions &options) {
  const std::optional<std::filesystem::path> currentDirectory =
      workingDirectory();
  if (!currentDirectory) {
    return exitCode(ExitStatus::Io);
  }
  const lang::driver::ProjectMetadataResult result =
      lang::driver::resolveProjectMetadata(
          *currentDirectory, lang::TargetInfo::host(), options.package,
          lang::driver::RuntimeProfile::Hosted);
  if (!result.succeeded()) {
    reportDiagnostics(result.diagnostics, result.sources);
    return exitCode(ExitStatus::Compilation);
  }
  lang::cli::writeProjectMetadata(std::cout, *result.metadata);
  return exitCode(ExitStatus::Success);
}

int runScaffold(const ScaffoldOptions &options) {
  std::optional<lang::driver::ProjectScaffoldGit> git;
  if (options.initializeGit) {
    git = lang::driver::ProjectScaffoldGit{
        .executable = lang::driver::discoverGitExecutable()};
  }
  const lang::driver::ProjectScaffoldResult result =
      lang::driver::scaffoldProject(lang::driver::ProjectScaffoldRequest(
          options.mode, options.destination, options.packageName,
          std::move(git)));
  if (!result.succeeded()) {
    reportDiagnostics(result.diagnostics, {});
    if (result.status ==
        lang::driver::ProjectScaffoldStatus::FilesystemFailure) {
      return exitCode(ExitStatus::Io);
    }
    if (result.status == lang::driver::ProjectScaffoldStatus::ToolFailure) {
      return exitCode(ExitStatus::ToolchainConfiguration);
    }
    return exitCode(ExitStatus::Usage);
  }

  std::cout << (options.mode == lang::driver::ProjectScaffoldMode::NewPackage
                    ? "Created"
                    : "Initialized")
            << " package '" << result.packageName << "' at "
            << result.packageRoot.string() << '\n';
  if (result.initializedGit) {
    std::cout << "Initialized Git repository and wrote .gitignore\n";
  }
  return exitCode(ExitStatus::Success);
}

int runFormatConfigInit(const FormatConfigInitOptions &options) {
  const lang::driver::FormatConfigScaffoldResult result =
      lang::driver::scaffoldFormatConfig(options.destination);
  if (!result.succeeded()) {
    reportDiagnostics(result.diagnostics, {});
    return result.status ==
                   lang::driver::FormatConfigScaffoldStatus::FilesystemFailure
               ? exitCode(ExitStatus::Io)
               : exitCode(ExitStatus::Usage);
  }

  std::cout << "Created format configuration at " << result.configPath.string()
            << '\n';
  return exitCode(ExitStatus::Success);
}

// Exit status: 0 when every file is formatted (or, with --check, already
// is), 1 when --check finds a file that would change, 65 when the formatter
// rejects a source, 74 for a missing or unreadable path or a failed write.
// An error outranks a pending change; every path is still processed.
int runSourceFormat(const lang::driver::SourceFormatRequest &request) {
  const lang::driver::SourceFormatResult result =
      lang::driver::formatSourceFiles(request);
  for (const lang::driver::SourceFormatConfigIssue &issue :
       result.configIssues) {
    std::cerr << issue.configPath.string() << ':' << issue.line << ": "
              << issue.message << '\n';
  }
  reportDiagnostics(result.diagnostics, result.sources);
  for (const std::filesystem::path &file : result.changedFiles) {
    std::cout << file.string() << '\n';
  }
  if (result.filesystemFailure) {
    return exitCode(ExitStatus::Io);
  }
  if (result.sourceRejected) {
    return exitCode(ExitStatus::Compilation);
  }
  if (request.mode == lang::driver::SourceFormatMode::Check &&
      !result.changedFiles.empty()) {
    return 1;
  }
  return exitCode(ExitStatus::Success);
}

int runBindgen(int argc, char *argv[]) {
  BindgenCliOptions options;
  for (int index = 2; index < argc; ++index) {
    const auto color = parseColorArgument(argc, argv, index);
    if (color == ColorArgument::Invalid) {
      return exitCode(ExitStatus::Usage);
    }
    if (color == ColorArgument::Accepted) {
      continue;
    }
    const std::string_view argument = argv[index];
    if (argument == "-o" || argument == "--output") {
      if (index + 1 >= argc) {
        std::cerr << "gti: " << argument << " requires a path\n";
        return exitCode(ExitStatus::Usage);
      }
      options.output = argv[++index];
      continue;
    }
    if (argument == "--module") {
      if (index + 1 >= argc) {
        std::cerr << "gti: --module requires a name\n";
        return exitCode(ExitStatus::Usage);
      }
      options.bindings.moduleName = argv[++index];
      options.explicitModuleName = true;
      continue;
    }
    if (argument == "--namespace") {
      if (index + 1 >= argc) {
        std::cerr << "gti: --namespace requires a name\n";
        return exitCode(ExitStatus::Usage);
      }
      options.bindings.namespaceName = argv[++index];
      continue;
    }
    if (argument == "--allow" || argument == "--deny") {
      if (index + 1 >= argc) {
        std::cerr << "gti: " << argument
                  << " requires a name or 'prefix*' pattern\n";
        return exitCode(ExitStatus::Usage);
      }
      const std::string pattern = argv[++index];
      if (pattern.empty()) {
        std::cerr << "gti: " << argument << " requires a non-empty pattern\n";
        return exitCode(ExitStatus::Usage);
      }
      (argument == "--allow" ? options.bindings.allow : options.bindings.deny)
          .push_back({pattern});
      continue;
    }
    if (argument == "--rename") {
      if (index + 1 >= argc) {
        std::cerr << "gti: --rename requires <c-name>=<gti-name>\n";
        return exitCode(ExitStatus::Usage);
      }
      const std::string spelling = argv[++index];
      const std::size_t separator = spelling.find('=');
      if (separator == std::string::npos || separator == 0 ||
          separator + 1 == spelling.size()) {
        std::cerr << "gti: --rename requires <c-name>=<gti-name>\n";
        return exitCode(ExitStatus::Usage);
      }
      options.bindings.renames.emplace(spelling.substr(0, separator),
                                       spelling.substr(separator + 1));
      continue;
    }
    if (argument == "--array-return") {
      if (index + 1 >= argc) {
        std::cerr << "gti: --array-return requires <function>=<count>\n";
        return exitCode(ExitStatus::Usage);
      }
      const std::string spelling = argv[++index];
      const std::size_t separator = spelling.find('=');
      if (separator == std::string::npos || separator == 0 ||
          separator + 1 == spelling.size()) {
        std::cerr << "gti: --array-return requires <function>=<count>\n";
        return exitCode(ExitStatus::Usage);
      }
      options.bindings.arrayReturns.push_back(
          {spelling.substr(0, separator), spelling.substr(separator + 1)});
      continue;
    }
    if (argument == "--target") {
      if (index + 1 >= argc) {
        std::cerr << "gti: --target requires a target triple\n";
        return exitCode(ExitStatus::Usage);
      }
      options.targetTriple = argv[++index];
      continue;
    }
    if (argument == "--clang") {
      if (index + 1 >= argc) {
        std::cerr << "gti: --clang requires an executable path\n";
        return exitCode(ExitStatus::Usage);
      }
      options.clang = argv[++index];
      continue;
    }
    if (argument == "--sysroot") {
      if (index + 1 >= argc) {
        std::cerr << "gti: --sysroot requires a directory\n";
        return exitCode(ExitStatus::Usage);
      }
      options.sysroot = argv[++index];
      continue;
    }
    if (argument == "-I") {
      if (index + 1 >= argc) {
        std::cerr << "gti: -I requires a directory\n";
        return exitCode(ExitStatus::Usage);
      }
      options.includeDirectories.emplace_back(argv[++index]);
      continue;
    }
    if (argument.starts_with("-I") && argument.size() > 2) {
      options.includeDirectories.emplace_back(argument.substr(2));
      continue;
    }
    if (argument == "-D" || argument == "-U") {
      if (index + 1 >= argc) {
        std::cerr << "gti: " << argument << " requires a macro spelling\n";
        return exitCode(ExitStatus::Usage);
      }
      options.macroArguments.emplace_back(std::string(argument) +
                                          argv[++index]);
      continue;
    }
    if ((argument.starts_with("-D") || argument.starts_with("-U")) &&
        argument.size() > 2) {
      options.macroArguments.emplace_back(argument);
      continue;
    }
    if (argument == "--verbose" || argument == "-v") {
      options.verbose = true;
      continue;
    }
    if (argument == "--help" || argument == "-h") {
      printUsage(std::cout);
      return exitCode(ExitStatus::Success);
    }
    if (!argument.empty() && argument.front() == '-') {
      std::cerr << "gti: unknown bindgen option '" << argument << "'\n";
      return exitCode(ExitStatus::Usage);
    }
    if (!options.header.empty()) {
      std::cerr << "gti: bindgen accepts exactly one header\n";
      return exitCode(ExitStatus::Usage);
    }
    options.header = argument;
  }
  if (options.header.empty()) {
    std::cerr << "gti: bindgen requires a C header path\n";
    return exitCode(ExitStatus::Usage);
  }
  if (!options.explicitModuleName) {
    const auto &path = options.output.empty() ? options.header : options.output;
    std::string name = path.stem().string();
    for (char &character : name) {
      const bool ascii = (character >= 'a' && character <= 'z') ||
                         (character >= 'A' && character <= 'Z') ||
                         (character >= '0' && character <= '9');
      if (!ascii)
        character = '_';
    }
    while (name.find("__") != std::string::npos)
      name.replace(name.find("__"), 2, "_");
    if (name.empty() || name.front() == '_' ||
        (name.front() >= '0' && name.front() <= '9') ||
        lang::keywords.contains(name) || lang::isCppReservedIdentifier(name))
      name = "bindings" + (name.empty() ? "" : "_" + name);
    while (name.find("__") != std::string::npos)
      name.replace(name.find("__"), 2, "_");
    options.bindings.moduleName = std::move(name);
  }
  if (!lang::isModuleName(options.bindings.moduleName)) {
    std::cerr << "gti: --module requires a dotted GTI module name\n";
    return exitCode(ExitStatus::Usage);
  }
  std::ifstream headerStream(options.header, std::ios::binary);
  if (!headerStream) {
    std::cerr << "gti: failed to open header: " << options.header << '\n';
    return exitCode(ExitStatus::Io);
  }
  headerStream.close();

  lang::TargetInfo target = lang::TargetInfo::host();
  if (options.targetTriple) {
    lang::TargetTripleParseResult parsed =
        lang::parseTargetTripleResult(*options.targetTriple);
    if (!parsed.succeeded()) {
      std::cerr << "gti: invalid bindgen target '" << *options.targetTriple
                << "': " << lang::targetTripleErrorMessage(parsed.error)
                << '\n';
      return exitCode(ExitStatus::Usage);
    }
    target = std::move(*parsed.target);
  }
  if (!target.supported()) {
    std::cerr << "gti: bindgen requires a supported 64-bit host or an "
                 "explicit --target triple\n";
    return exitCode(ExitStatus::ToolchainConfiguration);
  }
  const lang::bindgen::CTargetProfile profile(
      target.os == "windows" ? lang::bindgen::CDataModel::Llp64
                             : lang::bindgen::CDataModel::Lp64);

  std::filesystem::path preprocessed;
  std::filesystem::path dependencies;
  try {
    preprocessed =
        lang::driver::temporaryArtifactPath(options.header, ".bindgen.i");
    dependencies =
        lang::driver::temporaryArtifactPath(options.header, ".bindgen.d");
  } catch (const std::filesystem::filesystem_error &error) {
    std::cerr << "gti: failed to create bindgen temporary paths: "
              << error.what() << '\n';
    return exitCode(ExitStatus::Io);
  }
  lang::driver::TemporaryArtifact preprocessedCleanup(preprocessed, true);
  lang::driver::TemporaryArtifact dependencyCleanup(dependencies, true);

  // System includes expand with line markers preserved (C-05): the reader
  // maps every declaration back to its original file, applies the import
  // policy by provenance, and resolves system types like `time_t`
  // canonically. `-dD` keeps macro definitions for constant import.
  std::vector<std::string> preprocessorArguments{"-x", "c", "-dD"};
  if (options.targetTriple) {
    preprocessorArguments.emplace_back("--target=" + *options.targetTriple);
  }
  if (options.sysroot) {
    preprocessorArguments.emplace_back("-isysroot");
    preprocessorArguments.emplace_back(*options.sysroot);
  }
  preprocessorArguments.insert(preprocessorArguments.end(),
                               options.macroArguments.begin(),
                               options.macroArguments.end());
  const lang::driver::NativeCCompileRequest preprocessRequest(
      options.clang.value_or("clang"), options.header, preprocessed,
      lang::driver::CStandard::C17, lang::OptimizationLevel::O0,
      options.includeDirectories, std::move(preprocessorArguments));
  const lang::driver::NativePreprocessingResult preprocessing =
      lang::driver::NativeToolchain().preprocess(
          preprocessRequest, dependencies, {.captureSuccessfulOutput = true});
  if (options.verbose) {
    std::cerr << lang::driver::renderCommand(preprocessing.command) << '\n';
  }
  if (preprocessing.process.driverDiagnostic) {
    std::cerr << *preprocessing.process.driverDiagnostic << '\n';
  }
  if (!preprocessing.process.output.empty()) {
    reportCapturedOutput(preprocessing.process.output,
                         preprocessing.succeeded()
                             ? "gti: C preprocessor diagnostics:\n"
                             : "gti: C preprocessing failed:\n");
  }
  if (!preprocessing.succeeded()) {
    return preprocessing.process.driverDiagnostic
               ? exitCode(ExitStatus::ToolchainConfiguration)
               : exitCode(ExitStatus::Compilation);
  }

  std::ifstream stream(preprocessed, std::ios::binary);
  if (!stream) {
    std::cerr << "gti: Clang did not produce a preprocessed translation unit\n";
    return exitCode(ExitStatus::Io);
  }
  std::ostringstream contents;
  contents << stream.rdbuf();
  const lang::bindgen::BindgenResult result = lang::bindgen::runCBindgen(
      contents.str(), options.header.filename().string(),
      std::move(options.bindings), profile);
  // Origins are original (line-marker) locations: the root header by
  // default, the consumed file's own path otherwise.
  const auto originLabel =
      [&result, &options](const lang::bindgen::SourceOrigin &origin) {
        if (origin.file != 0 && origin.file <= result.plan.sourceFiles.size()) {
          return result.plan.sourceFiles[origin.file - 1].path + ":" +
                 std::to_string(origin.line);
        }
        return options.header.string() + ":" + std::to_string(origin.line);
      };
  for (const lang::bindgen::ReaderDiagnostic &diagnostic : result.diagnostics) {
    std::cerr << originLabel(diagnostic.origin) << ": "
              << (diagnostic.severity == lang::bindgen::ReaderSeverity::Error
                      ? "error: "
                      : "note: ")
              << diagnostic.message << '\n';
  }
  for (const lang::bindgen::BindingItem &item : result.plan.items) {
    if (item.kind == lang::bindgen::BindingItemKind::Skipped) {
      std::cerr << originLabel(item.origin) << ": note: skipped '" << item.name
                << "': " << item.reason << '\n';
    }
  }
  if (!result.usable()) {
    return exitCode(ExitStatus::Compilation);
  }
  if (options.output.empty()) {
    std::cout << result.gtiSource;
    return exitCode(ExitStatus::Success);
  }
  return writeFile(options.output, result.gtiSource)
             ? exitCode(ExitStatus::Success)
             : exitCode(ExitStatus::Io);
}

int shelfSession(std::string_view action, int argc, char *argv[]) {
  using namespace lang::driver;
  const bool manual = argc == 3 && action == "login" &&
                      std::string_view(argv[2]) == "--no-browser";
  if (argc != 2 && !manual) {
    std::cerr << "gti: expected login [--no-browser], logout or whoami\n";
    return exitCode(ExitStatus::Usage);
  }
  try {
    auto provider = configuredRegistries();
    auto &registry = provider->get("shelf");
    if (action == "login") {
      shelfLogin(registry, [&](const ShelfDevicePrompt &prompt) {
        const auto &url = prompt.verificationUriComplete.empty()
                              ? prompt.verificationUri
                              : prompt.verificationUriComplete;
        std::cerr << "Open " << url << " and verify code " << prompt.userCode
                  << " to authorize this device.\n"
                  << std::flush;
        if (!manual) {
#if defined(__APPLE__)
          (void)invokeProcess({"open", url});
#elif defined(__linux__)
          (void)invokeProcess({"xdg-open",url});
#endif
        }
      });
      std::cout << "Signed in to Shelf.\n";
    } else if (action == "logout") {
      shelfLogout(registry);
      std::cout << "Signed out of Shelf.\n";
    } else {
      const auto state = shelfStatus(registry);
      if (!state.authenticated) {
        std::cerr << "Not signed in to Shelf.\n";
        return 1;
      }
      std::cout << "Authenticated with Shelf ("
                << (state.source == RegistryCredentialSource::Environment
                        ? "automation token"
                        : "device session")
                << ").\n";
    }
    return 0;
  } catch (const RegistryError &error) {
    std::cerr << "gti: " << error.code << ": " << error.what() << '\n';
    return 1;
  }
}

int runDocumentation(int argc, char *argv[]) {
  lang::driver::PackageDocumentationRequest request;
  std::optional<std::filesystem::path> output;
  std::string format = "html";
  bool open = false;
  bool hasPath = false;
  const auto usageError = [](const std::string &message) {
    std::cerr << "gti doc: " << message << '\n';
    return exitCode(ExitStatus::Usage);
  };
  for (int i = 2; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--help" || argument == "-h") {
      printDocumentationUsage(std::cout);
      return exitCode(ExitStatus::Success);
    }
    if (argument == "--format" || argument == "--output" ||
        argument == "--package") {
      if (i + 1 >= argc)
        return usageError(argument + " requires a value");
      const char *value = argv[++i];
      if (argument == "--format")
        format = value;
      else if (argument == "--output")
        output = std::filesystem::path(value);
      else
        request.package = value;
    } else if (argument == "--include-private") {
      request.includePrivate = true;
    } else if (argument == "--no-deps") {
      request.includeDependencies = false;
    } else if (argument == "--open") {
      open = true;
    } else if (!argument.empty() && argument.front() != '-' && !hasPath) {
      request.start = argument;
      hasPath = true;
    } else {
      return usageError("unexpected argument '" + argument + "'");
    }
  }
  if (format != "html" && format != "json")
    return usageError("--format must be html or json");
  const bool html = format == "html";
  if (open && !html)
    return usageError("--open requires the html format");
  if (output && output->empty())
    return usageError("--output requires a path");
  if (html && output && *output == "-")
    return usageError("a site cannot be written to stdout; use --format json");
  if (html && output && output->extension() == ".html")
    return usageError("--output names a directory for the html format");

  lang::driver::PackageDocumentationResult documented;
  try {
    documented = lang::driver::documentPackage(request);
  } catch (const std::exception &error) {
    documented.error = error.what();
  }
  if (!documented.index) {
    reportDiagnostics(documented.diagnostics, documented.sources);
    if (!documented.error.empty())
      std::cerr << "gti doc: " << documented.error << '\n';
    return exitCode(ExitStatus::Compilation);
  }
  const lang::DocumentationIndex &index = *documented.index;
  const std::filesystem::path defaultDirectory =
      documented.packageRoot / "build" / "doc";

  if (!html) {
    const std::string contents = lang::serializeDocumentationIndexJson(index);
    const std::filesystem::path destination =
        output.value_or(defaultDirectory / "index.json");
    if (destination == "-") {
      std::cout << contents << std::flush;
      return std::cout ? exitCode(ExitStatus::Success)
                       : exitCode(ExitStatus::Io);
    }
    std::error_code error;
    if (destination.has_parent_path())
      std::filesystem::create_directories(destination.parent_path(), error);
    if (error) {
      std::cerr << "gti doc: cannot create '"
                << destination.parent_path().string()
                << "': " << error.message() << '\n';
      return exitCode(ExitStatus::Io);
    }
    if (!writeFileAtomically(destination, contents, "documentation index"))
      return exitCode(ExitStatus::Io);
    std::cout << destination.string() << '\n';
    return exitCode(ExitStatus::Success);
  }

  const lang::driver::DocumentationSite site =
      lang::driver::renderDocumentationSite(index);
  for (const lang::driver::DocumentationSiteWarning &warning : site.warnings) {
    const auto source =
        std::find_if(index.sources.begin(), index.sources.end(),
                     [&](const lang::DocumentationSourceFile &file) {
                       return file.unit == warning.unit;
                     });
    std::cerr
        << (source == index.sources.end()
                ? warning.unit
                : (documented.packageRoot / source->relativePath).string());
    if (warning.line != 0)
      std::cerr << ':' << warning.line;
    std::cerr << ": warning: " << warning.message << '\n';
  }
  if (!site.warnings.empty() && !request.includeDependencies)
    std::cerr << "gti doc: hint: links into dependencies cannot be checked "
                 "with --no-deps\n";
  const std::filesystem::path directory = output.value_or(defaultDirectory);
  if (const std::optional<std::string> failure =
          lang::driver::writeDocumentationSite(
              {.directory = directory, .defaultLocation = !output}, site)) {
    std::cerr << "gti doc: " << *failure << '\n';
    return exitCode(ExitStatus::Io);
  }
  const std::filesystem::path page = directory / "index.html";
  std::cout << page.string() << '\n';
  if (!open)
    return exitCode(ExitStatus::Success);
#if defined(__APPLE__)
  const std::string opener = "open";
#elif defined(__linux__)
  const std::string opener = "xdg-open";
#else
  std::cerr << "gti doc: --open is unsupported on this platform\n";
  return exitCode(ExitStatus::Usage);
#endif
#if defined(__APPLE__) || defined(__linux__)
  std::error_code error;
  const std::filesystem::path absolute = std::filesystem::absolute(page, error);
  const auto opened =
      lang::driver::invokeProcess({opener, (error ? page : absolute).string()});
  if (!opened.succeeded()) {
    std::cerr << "gti doc: could not open '" << page.string()
              << "': " << opened.output << '\n';
    return exitCode(ExitStatus::Io);
  }
  return exitCode(ExitStatus::Success);
#endif
}

// Query resolved interfaces only. Project facts use the read-only resolver:
// no build scripts, dependency acquisition, native codegen or output tree.
int runContracts(int argc, char **argv) {
  constexpr std::string_view usage =
      "Usage: gti contracts <target | --environment preset> [--feature "
      "name]... "
      "--module name [--module name]... --attribute module:qualified_name "
      "[--consumer-environment preset]\n";
  const auto invalid = [&]() {
    std::cerr << usage;
    return exitCode(ExitStatus::Usage);
  };
  lang::driver::ProjectSelection producer;
  std::optional<std::string> consumer;
  lang::FunctionContractQuery query;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      std::cout << usage;
      return 0;
    }
    if (!arg.starts_with("-")) {
      if (producer.target || arg.empty())
        return invalid();
      producer.target = arg;
      continue;
    }
    if (++i == argc || !*argv[i] || argv[i][0] == '-')
      return invalid();
    const std::string value = argv[i];
    if (arg == "--module")
      query.modules.push_back(value);
    else if (arg == "--attribute" && query.attributeModule.empty()) {
      const auto split = value.find(':');
      if (!split || split == std::string::npos || split + 1 == value.size())
        return invalid();
      query.attributeModule = value.substr(0, split);
      query.attributeName = value.substr(split + 1);
    } else if (arg == "--feature")
      producer.features.push_back(value);
    else if (arg == "--environment" && !producer.environment)
      producer.environment = value;
    else if (arg == "--consumer-environment" && !consumer)
      consumer = value;
    else
      return invalid();
  }
  if (query.modules.empty() || query.attributeModule.empty() ||
      producer.target.has_value() == producer.environment.has_value())
    return invalid();

  const auto library = cliToolchainLayout(argv[0]).standardLibrary;
  const auto check = [&](const lang::driver::ProjectSelection &selection)
      -> std::optional<lang::FrontendResult> {
    auto project =
        lang::driver::resolveProjectFacts(".", std::nullopt, {}, selection);
    if (!project.succeeded()) {
      reportDiagnostics(project.diagnostics, project.sources);
      return std::nullopt;
    }
    const auto &facts = *project.facts;
    const auto *target = facts.selectedTargetName()
                             ? facts.findTarget(*facts.selectedTargetName())
                             : nullptr;
    if (!target) {
      std::cerr << "gti contracts: expected a single project target\n";
      return std::nullopt;
    }
    const auto config = facts.analysisConfiguration(
        facts.defaultProfileName(), lang::TargetInfo::host(),
        lang::driver::RuntimeProfile::Hosted, target->name);
    if (!config) {
      std::cerr << "gti contracts: cannot resolve target configuration\n";
      return std::nullopt;
    }
    lang::FrontendOptions options;
    options.stopAfter = lang::FrontendPhase::Semantics;
    options.declarationsOnly = true;
    options.limits = facts.compileLimits();
    options.environment = target->environment;
    options.target = config->target();
    options.configurationFlags = config->configurationFlags();
    options.declaredConfigurationFlags = config->declaredConfigurationFlags();
    options.includeSearchRoots = lang::driver::projectIncludeSearchRoots(facts);
    auto result = lang::Frontend(options).analyze(
        target->root, std::nullopt, {library.prelude}, {}, {library.root},
        facts.packageSourceRoots());
    reportDiagnostics(result.diagnostics, result.sources);
    if (!result.sourceValid || !result.syntaxValid || !result.semanticValid ||
        lang::hasErrorDiagnostics(result.diagnostics))
      return std::nullopt;
    return result;
  };
  auto source = check(producer);
  if (!source)
    return exitCode(ExitStatus::Compilation);
  auto result = lang::discoverFunctionContracts(*source, query);
  reportDiagnostics(result.diagnostics, source->sources);
  if (!result.succeeded())
    return exitCode(ExitStatus::Compilation);
  if (consumer) {
    auto destination = check({.environment = consumer});
    if (!destination)
      return exitCode(ExitStatus::Compilation);
    const auto diagnostics =
        lang::validateFunctionContracts(*destination, *result.snapshot);
    reportDiagnostics(diagnostics, destination->sources);
    if (lang::hasErrorDiagnostics(diagnostics))
      return exitCode(ExitStatus::Compilation);
  }
  std::cout << lang::functionContractsJson(*result.snapshot);
  return std::cout ? 0 : exitCode(ExitStatus::Io);
}

} // namespace

int main(int argc, char *argv[]) {
  const auto processStart = std::chrono::steady_clock::now();
  if (auto status = lang::driver::worker::configure(argc, argv))
    return *status;
  lang::cli::startCompilerHeap();
  lang::installCrashHandlers(argc > 0 ? argv[0] : "gti");
  if (const auto wrong = lang::settleRegionCheckSetting()) {
    std::cerr << "gti: " << *wrong << '\n';
    return exitCode(ExitStatus::Usage);
  }
  // Permit presentation options before a subcommand, without scanning through
  // operands (e.g. an output file literally named --progress=never).
  int first = 1;
  for (; first < argc; ++first) {
    const auto progress = parseProgressArgument(argc, argv, first);
    if (progress == ColorArgument::Invalid) {
      return exitCode(ExitStatus::Usage);
    }
    if (progress == ColorArgument::Accepted) {
      continue;
    }
    const auto color = parseColorArgument(argc, argv, first);
    if (color == ColorArgument::Invalid) {
      return exitCode(ExitStatus::Usage);
    }
    if (color == ColorArgument::NotColor) {
      break;
    }
  }
  std::vector<char *> arguments{argv[0]};
  arguments.insert(arguments.end(), argv + first, argv + argc);
  arguments.push_back(nullptr);
  argc = static_cast<int>(arguments.size()) - 1;
  argv = arguments.data();
  const std::string_view command =
      argc > 1 ? std::string_view(argv[1]) : std::string_view{};
  if (command == "output") {
    if (argc != 5) {
      std::cerr
          << "Usage: gti output <build-directory> <plan-key> <relative-name>\n";
      return exitCode(ExitStatus::Usage);
    }
    std::string error;
    auto bytes =
        lang::driver::readTrackedOutput(argv[2], argv[3], argv[4], error);
    if (!bytes) {
      std::cerr << "gti: output lookup failed: " << error << '\n';
      return exitCode(ExitStatus::Io);
    }
    std::cout.write(bytes->data(), static_cast<std::streamsize>(bytes->size()));
    return std::cout.flush() ? 0 : exitCode(ExitStatus::Io);
  }
  if (command == "contracts")
    return runContracts(argc, argv);
  if (command == "doc")
    return runDocumentation(argc, argv);
  if (command == "build" || command == "check" || command == "run" ||
      command == "test" || command == "verify" || command == "install") {
    ProjectOptions options;
    options.command = command == "check"     ? ProjectCommand::Check
                      : command == "run"     ? ProjectCommand::Run
                      : command == "test"    ? ProjectCommand::Test
                      : command == "verify"  ? ProjectCommand::Verify
                      : command == "install" ? ProjectCommand::Install
                                             : ProjectCommand::Build;
    const ArgumentResult argumentResult =
        parseProjectArguments(argc, argv, options);
    if (argumentResult == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (argumentResult == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    if (!options.useCache)
      lang::driver::worker::disableLibraryCache();
    if (options.command == ProjectCommand::Verify) {
      return runProjectVerify(options, argv[0]);
    }
    if (options.command == ProjectCommand::Install) {
      return runInstall(std::move(options), argv[0]);
    }
    if (options.command == ProjectCommand::Test) {
      return runProjectTests(options, argv[0]);
    }
    if (options.buildAll) {
      return runProjectBuildAll(options, argv[0]);
    }
    if (options.timeTrace) {
      if (!lang::timeTraceAvailable()) {
        std::cerr << "gti: --time-trace requires LLVM support libraries\n";
        return exitCode(ExitStatus::Usage);
      }
      const auto buildStart = std::chrono::steady_clock::now();
      lang::beginTimeTrace("gti build");
      bool traceDestinationSafe = true;
      const int status = runProject(options, argv[0], &traceDestinationSafe);
      const auto buildEnd = std::chrono::steady_clock::now();
      bool traceWritten = true;
      if (!traceDestinationSafe) {
        lang::discardTimeTrace();
        traceWritten = false;
      } else {
        // LLVM writes by path. Stage in the destination directory, then use
        // an exclusive hard link so a file created during the build cannot be
        // replaced by the trace (including a dangling symlink).
        std::filesystem::path parent = options.timeTrace->parent_path();
        if (parent.empty())
          parent = ".";
        std::filesystem::path staged;
#if defined(__unix__) || defined(__APPLE__)
        std::string pattern = (parent / ".gti-time-trace-XXXXXX").string();
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        const int descriptor = mkstemp(name.data());
        if (descriptor >= 0) {
          close(descriptor);
          staged = name.data();
        }
#else
        staged = lang::driver::stagedArtifactPath(*options.timeTrace);
#endif
        if (staged.empty()) {
          lang::discardTimeTrace();
          traceWritten = false;
        } else {
          traceWritten = lang::endTimeTrace(staged.string());
          std::error_code publishError;
          if (traceWritten)
            std::filesystem::create_hard_link(staged, *options.timeTrace,
                                              publishError);
          std::error_code cleanupError;
          std::filesystem::remove(staged, cleanupError);
          traceWritten = traceWritten && !publishError && !cleanupError;
        }
        if (!traceWritten)
          std::cerr << "gti: failed to publish time trace to '"
                    << options.timeTrace->string()
                    << "' (destination may already exist)\n";
      }
      const auto micros = [](auto duration) {
        return std::chrono::duration_cast<std::chrono::microseconds>(duration)
            .count();
      };
      std::cerr << "gti: build timing startup_us="
                << micros(buildStart - processStart)
                << " build_us=" << micros(buildEnd - buildStart);
#if defined(__unix__) || defined(__APPLE__)
      struct rusage usage{};
      if (getrusage(RUSAGE_SELF, &usage) == 0) {
#if defined(__APPLE__)
        constexpr unsigned long long rssUnit = 1;
#else
        constexpr unsigned long long rssUnit = 1024;
#endif
        std::cerr << " peak_rss_bytes="
                  << static_cast<unsigned long long>(usage.ru_maxrss) * rssUnit;
      }
#endif
      std::cerr << '\n';
      return !traceWritten && status == exitCode(ExitStatus::Success)
                 ? exitCode(ExitStatus::Io)
                 : status;
    }
    return runProject(options, argv[0]);
  }

  if (command == "uninstall") {
    UninstallOptions options;
    const auto parsed = parseUninstallArguments(argc, argv, options);
    if (parsed == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (parsed == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    return runUninstall(options);
  }

  if (command == "login" || command == "logout" || command == "whoami")
    return shelfSession(command, argc, argv);
  if (command == "registry") {
    RegistryAuthenticationOptions options;
    const auto parsed =
        parseRegistryAuthenticationArguments(argc, argv, options);
    if (parsed == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (parsed == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    return runRegistryAuthentication(options);
  }

  if (command == "tag") {
    std::vector<std::string> args;
    std::string registry = "official";
    for (int i = 2; i < argc; ++i) {
      const auto color = parseColorArgument(argc, argv, i);
      if (color == ColorArgument::Invalid)
        return exitCode(ExitStatus::Usage);
      if (color == ColorArgument::Accepted)
        continue;
      const std::string arg = argv[i];
      if (arg == "--help" || arg == "-h") {
        printUsage(std::cout);
        return exitCode(ExitStatus::Success);
      }
      if (arg == "--registry" && i + 1 < argc)
        registry = argv[++i];
      else
        args.push_back(arg);
    }
    const bool list = args.size() == 2 && args[0] == "list";
    const bool add = args.size() == 3 && args[0] == "add" && !args[2].empty() &&
                     args[1].find('@') != std::string::npos;
    if (!add && !list) {
      std::cerr << "gti: use `gti tag add package@version tag` or `gti tag "
                   "list package`\n";
      return exitCode(ExitStatus::Usage);
    }
    const auto at = args[1].find('@');
    const auto result = lang::driver::registryTagCommand(
        registry, add ? args[1].substr(0, at) : args[1],
        add ? args[1].substr(at + 1) : "", add ? args[2] : "");
    if (!result.succeeded()) {
      reportDiagnostics(result.diagnostics, result.sources);
      return exitCode(ExitStatus::Compilation);
    }
    std::cout << result.summary << '\n';
    return exitCode(ExitStatus::Success);
  }
  if (command == "package") {
    std::string action;
    std::filesystem::path path;
    for (int index = 2; index < argc; ++index) {
      const auto color = parseColorArgument(argc, argv, index);
      if (color == ColorArgument::Invalid)
        return exitCode(ExitStatus::Usage);
      if (color == ColorArgument::Accepted)
        continue;
      const std::string argument = argv[index];
      if (argument == "-h" || argument == "--help") {
        printUsage(std::cout);
        return exitCode(ExitStatus::Success);
      }
      if ((argument == "inspect" || argument == "verify") && action.empty() &&
          path.empty()) {
        action = argument;
      } else if (argument == "--output" && action.empty() && path.empty() &&
                 index + 1 < argc) {
        path = argv[++index];
      } else if (!action.empty() && path.empty() && !argument.empty() &&
                 argument[0] != '-') {
        path = argument;
      } else {
        std::cerr << "gti: invalid package argument '" << argument << "'\n";
        return exitCode(ExitStatus::Usage);
      }
    }
    if (!action.empty() && path.empty()) {
      std::cerr << "gti: package " << action << " requires an archive path\n";
      return exitCode(ExitStatus::Usage);
    }
    const auto directory = workingDirectory();
    if (!directory)
      return exitCode(ExitStatus::Io);
    const auto result = action.empty()
                            ? lang::driver::packageLocal(*directory, path)
                            : lang::driver::inspectLocalPackage(
                                  path.is_absolute() ? path : *directory / path,
                                  action == "verify");
    if (!result.succeeded()) {
      reportDiagnostics(result.diagnostics, result.sources);
      return exitCode(ExitStatus::Compilation);
    }
    std::cout << result.summary << '\n';
    return exitCode(ExitStatus::Success);
  }
  if (command == "add" || command == "publish") {
    RegistryOptions options;
    const auto parsed =
        parseRegistryArguments(argc, argv, options, command == "publish");
    if (parsed == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (parsed == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    const auto directory = workingDirectory();
    if (!directory) {
      return exitCode(ExitStatus::Io);
    }
    const auto result =
        command == "add"
            ? lang::driver::addRegistryDependency(
                  *directory, options.package, options.requirement,
                  options.registry, lang::cli::interactiveBuildScriptReview(),
                  options.alias)
            : lang::driver::publishRegistryPackage(
                  *directory, options.registry, options.package, options.dryRun,
                  options.tags, options.publisher,
                  options.publicVisibility.value_or(true),
                  [&](std::string_view preview) {
                    std::cerr << preview;
                    if (options.yes)
                      return true;
                    std::cerr << "Publish this release? [y/N] " << std::flush;
                    std::string answer;
                    return std::getline(std::cin, answer) &&
                           (answer == "y" || answer == "Y" || answer == "yes");
                  });
    if (!result.succeeded()) {
      reportDiagnostics(result.diagnostics, result.sources);
      return exitCode(ExitStatus::Compilation);
    }
    std::cout << result.summary << '\n';
    return exitCode(ExitStatus::Success);
  }

  if (command == "fetch") {
    FetchOptions options;
    const ArgumentResult argumentResult =
        parseFetchArguments(argc, argv, options);
    if (argumentResult == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (argumentResult == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    return runFetch(options);
  }

  if (command == "clean") {
    const ArgumentResult argumentResult = parseCleanArguments(argc, argv);
    if (argumentResult == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (argumentResult == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    return runClean();
  }

  if (command == "metadata") {
    MetadataOptions options;
    const ArgumentResult argumentResult =
        parseMetadataArguments(argc, argv, options);
    if (argumentResult == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (argumentResult == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    return runMetadata(options);
  }

  if (command == "new" || command == "init") {
    ScaffoldOptions options;
    options.mode = command == "new"
                       ? lang::driver::ProjectScaffoldMode::NewPackage
                       : lang::driver::ProjectScaffoldMode::ExistingDirectory;
    const ArgumentResult argumentResult =
        parseScaffoldArguments(argc, argv, options);
    if (argumentResult == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (argumentResult == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    return runScaffold(options);
  }

  if (command == "bindgen") {
    return runBindgen(argc, argv);
  }

  if (command == "format") {
    SourceFormatOptions options;
    const ArgumentResult argumentResult =
        parseSourceFormatArguments(argc, argv, options);
    if (argumentResult == ArgumentResult::ExitSuccess) {
      return exitCode(ExitStatus::Success);
    }
    if (argumentResult == ArgumentResult::ExitFailure) {
      return exitCode(ExitStatus::Usage);
    }
    return options.initialize ? runFormatConfigInit(options.init)
                              : runSourceFormat(options.request);
  }

  if (argc > 1 && argv[1][0] != '-' &&
      std::filesystem::path(argv[1]).extension() != ".gti") {
    std::cerr << "gti: unknown command '" << argv[1] << "'\n";
    return exitCode(ExitStatus::Usage);
  }

  Options options;
  const ArgumentResult argumentResult = parseArguments(argc, argv, options);
  if (argumentResult == ArgumentResult::ExitSuccess) {
    return exitCode(ExitStatus::Success);
  }
  if (argumentResult == ArgumentResult::ExitFailure) {
    return exitCode(ExitStatus::Usage);
  }
  if (options.timeTrace) {
    if (!lang::timeTraceAvailable()) {
      std::cerr << "gti: --time-trace requires a compiler built with LLVM "
                   "support libraries\n";
      return exitCode(ExitStatus::Usage);
    }
    lang::beginTimeTrace("gti");
    const int status = runDirect(options, argv[0]);
    if (!lang::endTimeTrace(options.timeTrace->string())) {
      std::cerr << "gti: failed to write time trace to '"
                << options.timeTrace->string() << "'\n";
      return status == exitCode(ExitStatus::Success) ? exitCode(ExitStatus::Io)
                                                     : status;
    }
    return status;
  }
  return runDirect(options, argv[0]);
}
