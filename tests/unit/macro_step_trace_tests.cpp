// GTI_TRACE_MACRO_STEPS replays every step budget from one traced run.
//
// For each program, one traced analysis without a step limit records every
// constant evaluation's step charges. Then, at every constexpr-steps budget
// from 1 until the program compiles three times (or, for a request that
// always fails, until every evaluation has steps to spare three times), each
// evaluation that runs reports its own step limit L on its begin line. The
// tuple derived from the record at L (the first charge with
// before + amount > L, or the record's end tuple when none overruns),
// message id included, must equal the tuple the evaluation really reports,
// and that id's text must be the analysis's first error. A second process
// analyses the same budgets untraced: its diagnostics must be identical, so
// tracing changes no result and charges no step. The trace switch is read
// once per process, so each mode runs in its own re-executed child. About a
// thousand analyses take minutes, so the case belongs to
// gti_unit_tests_slow (GTI_UNIT_SLOW=1); per-commit runs skip it.
#include "gti/frontend.h"
#include "unit_test.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct Program {
  const char *name;
  const char *main;
  const char *library; // nullptr when the entry stands alone
  bool procedural;
  std::set<std::string> shapes;
  std::set<std::string> messages;
};
// A nested call fails inside the callee at small budgets; a fixed array's
// default value is one bulk charge of its length; a by-value record argument
// and a method receiver are checked on entry to their calls.
const char *const kConstant = R"gti(
constexpr int inner(int n) {
  mut int total = 0;
  mut int i = 0;
  while (i < n) {
    total = total + i;
    i = i + 1;
  }
  return total;
}
struct Pair {
  int left;
  int right;
  constexpr Pair(int l, int r) : left(l), right(r) {}
  constexpr int sum() { return left + right; }
};
constexpr int paired(Pair pair) { return pair.sum(); }
constexpr int outer() {
  mut int[24] cells = {};
  cells[3] = inner(6);
  cells[4] = paired(Pair(2, 4));
  return cells[3] + inner(2) + cells[4] - 6;
}
static_assert(outer() == 16);
int main() { return 0; }
)gti";
// A procedural request: helper calls, syntax operations that charge their
// own work in bulk, raw-pointer formation and arithmetic, whose charges the
// executing instruction reports as its own step limit, destruction of a
// payload that owns cleanup, and a sealed result.
const char *const kMacroMain = R"gti(import "library.gti";
int main() { return pick!({1 + 2 + 3 + 4}) - 10; }
)gti";
const char *const kMacroLibrary = R"gti(export module library;
import std.syntax;
constexpr std::syntax::tokens middle(std::syntax::tokens input) {
  return std::syntax::slice(input, 1u64, std::syntax::size(input) - 1u64);
}
constexpr bool nonempty(std::syntax::tokens body) {
  return std::syntax::size(body) > 0u64;
}
class Tidy {
public:
  mut int x = 1;
  constexpr Tidy() {}
  ~Tidy() { this.x = 0; }
};
enum Kept { none, pair(Tidy first, Tidy second) };
constexpr int tidy() {
  Kept kept = Kept::pair(Tidy(), Tidy());
  return 1;
}
class Row {
public:
  mut int[3] values = {1, 2, 3};
  constexpr Row() {}
};
constexpr int second() {
  unsafe {
    mut int[3] values = {1, 2, 3};
    mut int* at = &values[0];
    at = at + 1;
    mut Row row{};
    int* field = &row.values[1];
    return *at + *field - 2;
  }
}
export #macro(proc) std::syntax::expr pick(std::syntax::tokens input) {
  auto body = middle(input);
  if (!nonempty(body) || second() != 2 || tidy() != 1) {
    return std::syntax::fail(std::syntax::location(input, 0u64, 1u64),
                             "empty input");
  }
  return std::syntax::parse(body);
}
)gti";
// Requests that always fail: a write through a pointer into a released
// allocation is outside the procedural profile, and so is a read through the
// address of an element of a field array whose scope has ended.
const char *const kReleasedMain = R"gti(import "library.gti";
int main() { return released!({0}); }
)gti";
const char *const kEndedMain = R"gti(import "library.gti";
int main() { return ended!({0}); }
)gti";
const char *const kReleasedLibrary = R"gti(export module library;
import std.syntax;
import std.memory;
class Cell {
public:
  mut int a = 1;
  mut int z = 2;
  constexpr Cell() {}
};
class Item {
public:
  mut int b = 2;
  constexpr Item() {}
};
class Shelf {
public:
  mut int h = 1;
  mut Item[3] items = {Item(), Item(), Item()};
  constexpr Shelf() {}
};
constexpr int read_ended() {
  unsafe {
    mut Item kept{};
    mut Item* p = &kept;
    if (kept.b == 2) {
      mut Shelf shelf{};
      p = &shelf.items[1];
    }
    return p[0].b;
  }
}
constexpr int write_released() {
  mut std::unique_ptr<Cell> owner = std::make_unique<Cell>();
  mut Cell* p = &*owner;
  owner.reset();
  unsafe {
    p->z = 9;
    return p->z;
  }
}
export #macro(proc) std::syntax::expr ended(std::syntax::tokens input) {
  auto value = read_ended();
  return std::syntax::parse(input);
}
export #macro(proc) std::syntax::expr released(std::syntax::tokens input) {
  auto value = write_released();
  return std::syntax::parse(input);
}
)gti";

const std::vector<Program> &programs() {
  static const std::vector<Program> list{
      {"constant",
       kConstant,
       nullptr,
       false,
       {"bulk", "nested"},
       {"bounded-limit", "mir-steps"}},
      {"macro",
       kMacroMain,
       kMacroLibrary,
       true,
       {"nested"},
       {"mir-steps", "procedural-steps", "bounded-limit"}},
      {"released",
       kReleasedMain,
       kReleasedLibrary,
       true,
       {},
       {"mir-steps", "outside-profile"}},
      {"ended",
       kEndedMain,
       kReleasedLibrary,
       true,
       {},
       {"mir-steps", "outside-profile"}},
  };
  return list;
}

fs::path repositoryRoot() {
  return fs::path(__FILE__).parent_path().parent_path().parent_path();
}

// The evaluator's message ids and texts, read from its one table.
std::map<std::string, std::string> messageTable() {
  std::ifstream input(repositoryRoot() / "src" / "compiler" /
                      "mir_constant_evaluator.cpp");
  std::stringstream buffer;
  buffer << input.rdbuf();
  std::string source = buffer.str();
  const auto begin = source.find("kTraceMessages[] = {");
  const auto end = source.find("};", begin);
  std::map<std::string, std::string> table;
  if (begin == std::string::npos || end == std::string::npos)
    return table;
  const std::string body = source.substr(begin, end - begin);
  const std::regex entry(
      R"re(\{TraceMessage::\w+,\s*"([a-z-]+)",\s*((?:"[^"]*"\s*)+)\})re");
  const std::regex piece(R"re("([^"]*)")re");
  for (std::sregex_iterator it(body.begin(), body.end(), entry), last;
       it != last; ++it) {
    const std::string pieces = (*it)[2];
    std::string text;
    for (std::sregex_iterator p(pieces.begin(), pieces.end(), piece), q; p != q;
         ++p)
      text += (*p)[1];
    table[(*it)[1]] = text;
  }
  return table;
}

// One charge or end line: (before, amount, steps, failure, message, function,
// block, instruction); an end line leaves before and amount at 0.
struct Line {
  std::size_t before = 0, amount = 0, steps = 0;
  unsigned failure = 0;
  std::string message;
  std::size_t function = 0, block = 0, instruction = 0;
  [[nodiscard]] auto outcome() const {
    return std::tie(steps, failure, message, function, block, instruction);
  }
  [[nodiscard]] std::string text() const {
    return "(" + std::to_string(steps) + "," + std::to_string(failure) + "," +
           message + "," + std::to_string(function) + "," +
           std::to_string(block) + "," + std::to_string(instruction) + ")";
  }
  friend bool operator==(const Line &, const Line &) = default;
};

struct Evaluation {
  std::string name;
  std::size_t limit = 0;
  bool procedural = false;
  std::vector<Line> steps;
  std::optional<Line> end;
};

std::string field(const std::string &line, const std::string &key) {
  const auto at = line.find(" " + key + "=");
  if (at == std::string::npos)
    return {};
  const auto start = at + key.size() + 2;
  return line.substr(start, line.find(' ', start) - start);
}

std::size_t number(const std::string &line, const std::string &key) {
  return std::stoull(field(line, key));
}

// The evaluations a trace records, or an error.
std::optional<std::vector<Evaluation>> parse(const std::string &trace,
                                             std::string &error) {
  std::vector<Evaluation> evaluations;
  Evaluation *current = nullptr;
  std::istringstream lines(trace);
  for (std::string line; std::getline(lines, line);) {
    if (line.starts_with("macro-step-begin ")) {
      evaluations.push_back(
          {.name = field(line, "name"), .limit = number(line, "limit")});
      current = &evaluations.back();
    } else if (line.starts_with("macro-step ") ||
               line.starts_with("macro-step-end ")) {
      if (!current) {
        error = "a trace line outside an evaluation: " + line;
        return std::nullopt;
      }
      const bool end = line.starts_with("macro-step-end ");
      Line parsed{.before = end ? 0 : number(line, "before"),
                  .amount = end ? 0 : number(line, "amount"),
                  .steps = number(line, "steps"),
                  .failure = static_cast<unsigned>(number(line, "failure")),
                  .message = field(line, "message"),
                  .function = number(line, "function"),
                  .block = number(line, "block"),
                  .instruction = number(line, "instruction")};
      if (!end) {
        current->procedural |= !field(line, "request").empty();
        current->steps.push_back(std::move(parsed));
      } else {
        current->end = std::move(parsed);
        current = nullptr;
      }
    } else if (line.starts_with("macro-step")) {
      error = "a malformed trace line: " + line;
      return std::nullopt;
    }
  }
  if (current) {
    error = "an evaluation's trace has no end line";
    return std::nullopt;
  }
  return evaluations;
}

// Each evaluation by its entry and occurrence.
std::map<std::pair<std::string, std::size_t>, Evaluation>
keyed(const std::vector<Evaluation> &evaluations) {
  std::map<std::string, std::size_t> seen;
  std::map<std::pair<std::string, std::size_t>, Evaluation> result;
  for (const auto &evaluation : evaluations)
    result[{evaluation.name, seen[evaluation.name]++}] = evaluation;
  return result;
}

const Line *overrun(const Evaluation &evaluation, std::size_t limit) {
  for (const auto &step : evaluation.steps)
    if (step.before + step.amount > limit)
      return &step;
  return nullptr;
}

struct Analysis {
  bool failed = false;
  std::string diagnostics; // every diagnostic, one per line
  std::string firstError;
  std::string trace;
};

// Analyses `program` at `budget` steps (none: the default limit), with what
// it writes to stderr captured as its trace.
Analysis analyze(const Program &program, std::optional<std::size_t> budget) {
  const auto root = repositoryRoot();
  const auto directory = fs::temp_directory_path() /
                         ("gti-macro-step-trace-" + std::to_string(getpid()));
  fs::create_directories(directory);
  // The loader names sources by canonical path (/var is /private/var on macOS).
  const auto canonical = fs::canonical(directory);
  const auto entry = canonical / "main.gti";
  std::unordered_map<std::string, std::string> overrides;
  if (program.library)
    overrides[(canonical / "library.gti").string()] = program.library;
  lang::FrontendOptions options;
  if (budget)
    options.limits.constexprSteps = *budget;
  const auto capture = directory / "trace.txt";
  std::fflush(stderr);
  const int saved = dup(2);
  FILE *sink = std::fopen(capture.c_str(), "w");
  dup2(fileno(sink), 2);
  const auto result = lang::Frontend(options).analyze(
      entry, std::string(program.main), {root / "stdlib/prelude.gti"},
      overrides, {root / "stdlib"});
  std::fflush(stderr);
  dup2(saved, 2);
  close(saved);
  std::fclose(sink);
  Analysis analysis;
  std::ifstream input(capture);
  std::stringstream buffer;
  buffer << input.rdbuf();
  analysis.trace = buffer.str();
  for (const auto &diagnostic : result.diagnostics) {
    analysis.diagnostics += diagnostic.code + " " +
                            std::to_string(diagnostic.primary.start) + " " +
                            diagnostic.message + "\n";
    if (diagnostic.severity == lang::DiagnosticSeverity::Error) {
      if (!analysis.failed)
        analysis.firstError = diagnostic.message;
      analysis.failed = true;
    }
  }
  return analysis;
}

constexpr unsigned kResourceLimit = 4;
const std::string kBounded =
    "exceeded the compiler's bounded evaluation limit.";
const std::string kGeneric = "could not be evaluated during compilation.";
const std::string kProfile =
    "This constexpr call requires the verified MIR execution profile. ";

// The run's first error is the text the derived message id stands for.
std::string checkText(const Program &program, const Analysis &analysis,
                      const Line &end,
                      const std::map<std::string, std::string> &table) {
  if (end.failure == 0)
    return {};
  if (!analysis.failed)
    return "a failed evaluation produced no error";
  if (end.failure == kResourceLimit && end.message == "argument-exact")
    return "a step limit was reported as an argument type mismatch";
  const auto found = table.find(end.message);
  if (found == table.end())
    return "message id " + end.message + " is not in the evaluator's table";
  std::string text = found->second;
  const std::string &primary = analysis.firstError;
  if (program.procedural && !text.empty()) {
    // A procedural macro prints the evaluator's detail, after the profile
    // requirement for an unsupported operation.
    if (end.failure == 1 || end.failure == 2)
      text = kProfile + text;
    return primary == text ? ""
                           : "expected '" + text + "', got '" + primary + "'";
  }
  if (program.procedural && end.failure != kResourceLimit)
    return primary.ends_with(kGeneric)
               ? ""
               : "expected the generic failure, got '" + primary + "'";
  // Other constant contexts, and a macro's step-limit failure with no detail,
  // print their own bounded-limit text.
  if (end.failure != kResourceLimit)
    return "a non-limit failure in a non-procedural context";
  return primary.find(kBounded) != std::string::npos
             ? ""
             : "expected the bounded-limit text, got '" + primary + "'";
}

void write(std::ostream &out, std::size_t index, std::size_t budget,
           const Analysis &analysis) {
  out << "budget " << index << ' ' << budget << ' ' << analysis.failed << '\n'
      << "first:" << analysis.firstError << '\n'
      << analysis.diagnostics << analysis.trace << "end-budget\n";
}

// Child: analyse every budget of every program, writing one record per
// budget. A traced child chooses the budgets; an untraced child takes them.
int runChild(const fs::path &output, const std::vector<std::size_t> &given) {
  std::ofstream out(output);
  const auto &list = programs();
  for (std::size_t index = 0; index < list.size(); ++index) {
    const auto &program = list[index];
    if (given.empty()) {
      const auto reference = analyze(program, std::nullopt);
      std::string error;
      const auto recorded = parse(reference.trace, error);
      if (!recorded || recorded->empty()) {
        std::cerr << program.name << ": no evaluation was traced " << error
                  << '\n'
                  << reference.diagnostics;
        return 1;
      }
      std::size_t total = 0;
      for (const auto &evaluation : *recorded)
        if (!evaluation.steps.empty())
          total = std::max(total, evaluation.steps.back().before +
                                      evaluation.steps.back().amount);
      out << "reference " << index << '\n'
          << reference.trace << "end-reference\n";
      std::size_t passed = 0, beyond = 0;
      for (std::size_t budget = 1; passed < 3 && beyond < 3; ++budget) {
        if (budget > 100000) {
          std::cerr << program.name << ": no budget stops the sweep\n";
          return 1;
        }
        const auto analysis = analyze(program, budget);
        write(out, index, budget, analysis);
        std::string ignored;
        const auto observed = parse(analysis.trace, ignored);
        if (!analysis.failed)
          ++passed;
        else if (observed && !observed->empty() &&
                 std::all_of(
                     observed->begin(), observed->end(),
                     [&](const Evaluation &e) { return e.limit > total; }))
          ++beyond;
      }
    } else {
      for (std::size_t budget = 1; budget <= given[index]; ++budget) {
        const auto analysis = analyze(program, budget);
        write(out, index, budget, analysis);
      }
    }
  }
  return out ? 0 : 1;
}

struct Record {
  bool failed = false;
  std::string first, diagnostics, trace;
};

struct Report {
  std::map<std::size_t, std::string> references;
  std::map<std::size_t, std::map<std::size_t, Record>> budgets;
};

Report readReport(const fs::path &path) {
  Report report;
  std::ifstream input(path);
  std::string line;
  while (std::getline(input, line)) {
    std::istringstream header(line);
    std::string kind;
    header >> kind;
    if (kind == "reference") {
      std::size_t index = 0;
      header >> index;
      std::string text;
      while (std::getline(input, line) && line != "end-reference")
        text += line + "\n";
      report.references[index] = text;
    } else if (kind == "budget") {
      std::size_t index = 0, budget = 0;
      int failed = 0;
      header >> index >> budget >> failed;
      Record record{.failed = failed != 0};
      while (std::getline(input, line) && line != "end-budget") {
        if (line.starts_with("first:"))
          record.first = line.substr(6);
        else
          (line.starts_with("macro-step") ? record.trace
                                          : record.diagnostics) += line + "\n";
      }
      report.budgets[index][budget] = record;
    }
  }
  return report;
}

int runChildProcess(const char *self, bool traced, const fs::path &output,
                    const std::vector<std::size_t> &budgets) {
  // The trace records the interpreter's charges; native code has none.
  std::string command = "GTI_MACRO_ENGINE=interpreter ";
  command += traced ? "GTI_TRACE_MACRO_STEPS=1 " : "GTI_TRACE_MACRO_STEPS=0 ";
  // A re-executed runner reaches this case again with these arguments.
  command += "'" + std::string(self) + "' child '" + output.string() + "'";
  for (const auto budget : budgets)
    command += " " + std::to_string(budget);
  return std::system(command.c_str());
}

} // namespace

GTI_UNIT_TEST(macro_step_trace_every_budget) {
  if (argc >= 3 && std::string_view(argv[1]) == "child") {
    std::vector<std::size_t> budgets;
    for (int index = 3; index < argc; ++index)
      budgets.push_back(std::stoull(argv[index]));
    return runChild(argv[2], budgets);
  }
  const char *slow = std::getenv("GTI_UNIT_SLOW");
  if (slow == nullptr || std::string_view(slow) != "1")
    return 77;
  const auto directory =
      fs::temp_directory_path() /
      ("gti-macro-step-trace-report-" + std::to_string(getpid()));
  fs::create_directories(directory);
  const auto tracedPath = directory / "traced.txt";
  const auto plainPath = directory / "plain.txt";
  if (runChildProcess(argv[0], true, tracedPath, {}) != 0) {
    std::cerr << "the traced sweep failed\n";
    return 1;
  }
  const auto traced = readReport(tracedPath);
  std::vector<std::size_t> budgets;
  for (std::size_t index = 0; index < programs().size(); ++index)
    budgets.push_back(traced.budgets.contains(index)
                          ? traced.budgets.at(index).rbegin()->first
                          : 0);
  if (runChildProcess(argv[0], false, plainPath, budgets) != 0) {
    std::cerr << "the untraced sweep failed\n";
    return 1;
  }
  const auto plain = readReport(plainPath);
  const auto table = messageTable();
  if (!table.contains("bounded-limit") || !table.contains("mir-steps")) {
    std::cerr << "the evaluator's message table was not found\n";
    return 1;
  }
  int failures = 0;
  const auto fail = [&](const Program &program, std::size_t budget,
                        const std::string &what) {
    if (++failures <= 20)
      std::cerr << program.name << " at " << budget << ": " << what << '\n';
  };
  for (std::size_t index = 0; index < programs().size(); ++index) {
    const auto &program = programs()[index];
    std::string error;
    const auto parsed = parse(traced.references.at(index), error);
    const auto recorded = keyed(parsed.value_or(std::vector<Evaluation>{}));
    for (const auto &[key, evaluation] : recorded) {
      // Steps count from zero and every charge starts where the last ended.
      if (evaluation.steps.empty() || evaluation.steps.front().before != 0 ||
          !evaluation.end)
        fail(program, 0,
             "the reference record of " + key.first + " is incomplete");
      for (std::size_t i = 1; i < evaluation.steps.size(); ++i)
        if (evaluation.steps[i].before !=
            evaluation.steps[i - 1].before + evaluation.steps[i - 1].amount)
          fail(program, 0, "the reference charges are not contiguous");
    }
    std::size_t total = 0;
    for (const auto &[key, evaluation] : recorded)
      if (!evaluation.steps.empty())
        total = std::max(total, evaluation.steps.back().before +
                                    evaluation.steps.back().amount);
    std::set<std::size_t> failing, limits;
    std::set<std::string> seen, said;
    for (const auto &[budget, record] : traced.budgets.at(index)) {
      const auto other = plain.budgets.find(index);
      if (other == plain.budgets.end() || !other->second.contains(budget)) {
        fail(program, budget, "the untraced sweep has no record");
        continue;
      }
      const auto &untraced = other->second.at(budget);
      if (untraced.failed != record.failed ||
          untraced.diagnostics != record.diagnostics || !untraced.trace.empty())
        fail(program, budget, "tracing changed the result");
      const auto observed = parse(record.trace, error);
      if (!observed) {
        fail(program, budget, error);
        continue;
      }
      const Analysis analysis{.failed = record.failed,
                              .firstError = record.first};
      for (const auto &[key, evaluation] : keyed(*observed)) {
        const auto found = recorded.find(key);
        if (found == recorded.end()) {
          fail(program, budget, "an evaluation absent from the reference");
          continue;
        }
        const auto &reference = found->second;
        const std::size_t limit = evaluation.limit;
        limits.insert(limit);
        const Line *first = overrun(reference, limit);
        const Line &expected = first ? *first : *reference.end;
        if (!evaluation.end ||
            expected.outcome() != evaluation.end->outcome()) {
          fail(program, budget,
               "derived " + expected.text() + ", reported " +
                   (evaluation.end ? evaluation.end->text() : "nothing"));
          continue;
        }
        if (const auto problem =
                checkText(program, analysis, *evaluation.end, table);
            !problem.empty())
          fail(program, budget, problem);
        if (evaluation.end->failure != 0) {
          failing.insert(limit);
          if (!first) {
            said.insert(evaluation.end->message);
          } else {
            const auto root =
                std::stoull(key.first.substr(key.first.find(':') + 1));
            if (first->amount > 1)
              seen.insert("bulk");
            if (first->function != 0 && first->function != root)
              seen.insert("nested");
            // Intrinsic argument measurement charges procedural steps too.
            // An overrun at any procedural charge must report exhaustion.
            if (program.procedural &&
                (evaluation.end->failure != kResourceLimit ||
                 evaluation.end->message == "intrinsic-argument"))
              fail(
                  program, budget,
                  "a procedural charge over budget must report the step limit");
            said.insert(first->message);
          }
        }
        // The charges made up to this limit's failure match the record. A
        // caller may set a failed charge aside; the charge that then reports
        // the limit also adds nothing and overruns it again.
        std::vector<Line> prefix;
        for (const auto &step : reference.steps)
          if (step.before + step.amount <= limit)
            prefix.push_back(step);
        if (first)
          prefix.push_back(*first);
        if (evaluation.steps.size() < prefix.size() ||
            !std::equal(prefix.begin(), prefix.end(), evaluation.steps.begin()))
          fail(program, budget, "the traced charges differ from the record");
        for (std::size_t i = prefix.size(); i < evaluation.steps.size(); ++i)
          if (prefix.empty() ||
              evaluation.steps[i].before != prefix.back().before ||
              evaluation.steps[i].before + evaluation.steps[i].amount <= limit)
            fail(program, budget, "a charge after the limit was reached");
      }
    }
    for (std::size_t limit = 0; limit < total; ++limit)
      if (!failing.contains(limit)) {
        fail(program, limit, "this limit was never replayed as a failure");
        break;
      }
    if (limits.empty() || *limits.rbegin() < total)
      fail(program, 0, "no budget left the evaluation enough steps");
    for (const auto &shape : program.shapes)
      if (!seen.contains(shape))
        fail(program, 0, "no failure had the shape '" + shape + "'");
    for (const auto &message : program.messages)
      if (!said.contains(message))
        fail(program, 0, "no failure carried the message " + message);
    std::cout << program.name << ": " << traced.budgets.at(index).size()
              << " budgets, " << failing.size() << " failing limits, "
              << recorded.size() << " evaluations\n";
  }
  std::error_code ignored;
  fs::remove_all(directory, ignored);
  return failures == 0 ? 0 : 1;
}
