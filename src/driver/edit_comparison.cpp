#include "edit_comparison.h"

#include "compilation_pipeline.h"
#include "gti/application_functions.h"
#include "gti/mir_printer.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string_view>

namespace lang::driver::detail {

bool compareEdits() {
  static const bool enabled = [] {
    const char *value = std::getenv("GTI_EDIT_COMPARE");
    return value && std::string_view(value) == "1";
  }();
  return enabled;
}

namespace {
[[noreturn]] void editDiffers(const std::string &what) {
  std::fprintf(stderr, "gti edit compare: %s differs from a whole build\n",
               what.c_str());
  std::abort();
}

} // namespace

std::string canonicalMirText(std::string text,
                             const PersistentInstanceIdentities &ids) {
  static const std::map<std::string, int> instances = {
      {"function", 0},
      {"function-pointer-function", 0},
      {"forward-caller", 0},
      {"constructor", 1},
      {"destructor", 2},
      {"lambda", 3},
      {"function-pointer-lambda", 3},
      {"instance", 4},
      {"dispatch-class", 4}};
  static const std::set<std::string> renumbered = {
      "hir-value",    "hir-statement", "call-site",
      "caller-site",  "symbol",        "source",
      "statement",    "hir",           "domain",
      "site",         "binding",       "full-expression",
      "failure-site", "failure-sites", "root",
      "roots",        "carriers",      "constructor-initializer"};
  std::map<std::string, std::map<std::string, std::size_t>> seen;
  std::string out;
  std::size_t at = 0;
  while (at < text.size()) {
    const auto equals = text.find('=', at);
    if (equals == std::string::npos) {
      out.append(text, at);
      break;
    }
    auto start = equals;
    while (start > at &&
           (std::isalnum(static_cast<unsigned char>(text[start - 1])) ||
            text[start - 1] == '-'))
      --start;
    auto end = equals + 1;
    while (end < text.size() &&
           (std::isalnum(static_cast<unsigned char>(text[end])) ||
            text[end] == ':'))
      ++end;
    out.append(text, at, equals + 1 - at);
    const std::string key = text.substr(start, equals - start);
    // A list of allocation-order ids.
    if (renumbered.contains(key) && equals + 1 < text.size() &&
        text[equals + 1] == '[') {
      const auto close = text.find(']', equals);
      auto &order = seen[key];
      std::string item;
      out += '[';
      for (auto index = equals + 2; index <= close; ++index) {
        if (index < close &&
            std::isdigit(static_cast<unsigned char>(text[index]))) {
          item += text[index];
          continue;
        }
        if (!item.empty())
          out += "#" + std::to_string(
                           order.try_emplace(item, order.size()).first->second);
        item.clear();
        out += text[index];
      }
      at = close + 1;
      continue;
    }
    const std::string value = text.substr(equals + 1, end - equals - 1);
    const auto number = [&]() -> std::optional<std::size_t> {
      if (value.empty() ||
          !std::ranges::all_of(value, [](char c) { return std::isdigit(c); }))
        return std::nullopt;
      return std::stoull(value);
    }();
    // A class instance outside a type; within one, `class` is the
    // declaration, which both programs number alike.
    const bool classInstance =
        (key == "pointee" ||
         (key == "class" && start > 1 &&
          (text[start - 1] == ' ' ||
           (text[start - 1] == ';' && text[start - 2] == ')')))) &&
        number && *number != 0;
    // HIR values are numbered across the program.
    const bool hirValue = value.size() > 1 && value[0] == 'v' &&
                          std::all_of(value.begin() + 1, value.end(),
                                      [](char c) { return std::isdigit(c); });
    if (hirValue) {
      auto &order = seen["v"];
      out += "v#" + std::to_string(
                        order.try_emplace(value, order.size()).first->second);
    } else if (classInstance) {
      out += *number <= ids.classes.size()
                 ? "<" + ids.classes[*number - 1] + ">"
                 : "<unknown " + value + ">";
    } else if (const auto found = instances.find(key);
               found != instances.end() && number && *number != 0) {
      const std::vector<std::string> *rows[] = {
          &ids.functions, &ids.constructors, &ids.destructors, &ids.lambdas,
          &ids.classes};
      const auto &row = *rows[found->second];
      out += *number <= row.size() ? "<" + row[*number - 1] + ">"
                                   : "<unknown " + value + ">";
    } else if (renumbered.contains(key) && !value.empty() && value != "0") {
      auto &order = seen[key];
      out += "#" + std::to_string(
                       order.try_emplace(value, order.size()).first->second);
    } else {
      out += value;
    }
    at = end;
  }
  return out;
}

namespace {
std::string diagnosticText(const std::vector<Diagnostic> &diagnostics) {
  std::vector<std::string> rows;
  for (const auto &diagnostic : diagnostics)
    rows.push_back(diagnostic.code + " " + diagnostic.primary.source + ":" +
                   std::to_string(diagnostic.primary.start) + "-" +
                   std::to_string(diagnostic.primary.end) + " " +
                   diagnostic.message);
  std::ranges::sort(rows);
  std::string text;
  for (const auto &row : rows)
    text += row + "\n";
  return text;
}

} // namespace

void compareAcceptedEdit(const CompilationRequest &request,
                         const CompilationInputs &whole,
                         const CompilationInputs &edited,
                         const LlvmReplacement &replacement,
                         const std::vector<Diagnostic> &diagnostics,
                         ProgressObserver *progress) {
  auto part = detail::analyzeForArtifact(request, edited, progress);
  auto all = detail::analyzeForArtifact(request, whole, progress);
  if (!all.canGenerateCode() || !part.canGenerateCode())
    editDiffers("whether code can be generated");
  if (diagnosticText(diagnostics) != diagnosticText(all.diagnostics))
    editDiffers("the diagnostics");
  {
    const auto partIds = persistentInstanceIdentities(part.semantics, part.hir);
    const auto allIds = persistentInstanceIdentities(all.semantics, all.hir);
    const auto partInventory = applicationInventory(
        part.semantics, part.sourceGraph, part.hir, part.mir, partIds, true);
    const auto allInventory = applicationInventory(
        all.semantics, all.sourceGraph, all.hir, all.mir, allIds, false);
    if (partInventory.has_value() != allInventory.has_value())
      editDiffers("whether a dynamic call inventory forms");
    // The edited program also assumes what omitted code may still create;
    // only those assumptions may be extra.
    std::set<std::pair<std::string, std::string>> assumed;
    const auto shapes = applicationClassShapes(part.semantics, part.hir);
    for (const auto &[view, hidden] : part.hir.hiddenImplementations())
      for (const auto &row : hidden)
        assumed.emplace(shapes.at(view - 1), row.first);
    if (partInventory)
      for (const auto &[view, entries] : partInventory->implementations) {
        const auto found = allInventory->implementations.find(view);
        if (found == allInventory->implementations.end())
          editDiffers("the presence of view " + view);
        for (const auto &[type, borrowFree] : found->second)
          if (const auto same = entries.find(type);
              same == entries.end() || same->second != borrowFree)
            editDiffers("implementation " + type + " of view " + view);
        for (const auto &row : entries)
          if (!found->second.contains(row.first) &&
              !assumed.contains({view, row.first}))
            editDiffers("implementation " + row.first + " of view " + view);
      }
  }
  // The verified MIR of each compiled body. Program-wide numbering differs
  // between the two programs: instance references are compared by their
  // persistent identity, and allocation-order ids by first occurrence.
  const auto partIds = persistentInstanceIdentities(part.semantics, part.hir);
  const auto allIds = persistentInstanceIdentities(all.semantics, all.hir);
  const auto table = [](const PersistentInstanceIdentities &ids,
                        MirBodyKind kind) -> const std::vector<std::string> * {
    switch (kind) {
    case MirBodyKind::Function:
    case MirBodyKind::HostedStartup:
      return &ids.functions;
    case MirBodyKind::Constructor:
      return &ids.constructors;
    case MirBodyKind::Destructor:
      return &ids.destructors;
    case MirBodyKind::Lambda:
      return &ids.lambdas;
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
      return &ids.classes;
    default:
      return nullptr;
    }
  };
  std::size_t compared = 0;
  for (const auto &[kind, owner] : replacement.bodies) {
    const auto *partNames = table(partIds, kind);
    const auto *allNames = table(allIds, kind);
    if (!partNames || !owner || owner > partNames->size() ||
        (*partNames)[owner - 1].empty())
      editDiffers("an edited body without a persistent identity");
    const auto match = std::ranges::find(*allNames, (*partNames)[owner - 1]);
    if (match == allNames->end())
      editDiffers("an edited body's identity");
    const auto *partBody = findMirBody(part.mir, {kind, owner});
    const auto *allBody = findMirBody(
        all.mir,
        {kind, static_cast<std::size_t>(match - allNames->begin()) + 1});
    if (!partBody || !allBody)
      editDiffers("whether an edited body exists");
    const auto partText =
        canonicalMirText(MirPrinter().print(*partBody), partIds);
    const auto allText = canonicalMirText(MirPrinter().print(*allBody), allIds);
    if (partText != allText) {
      if (const char *trace = std::getenv("GTI_EDIT_COMPARE_DUMP")) {
        std::ofstream(std::string(trace) + "/edit-compare-part.mir")
            << partText;
        std::ofstream(std::string(trace) + "/edit-compare-whole.mir")
            << allText;
      }
      editDiffers("the verified MIR of " + (*partNames)[owner - 1]);
    }
    ++compared;
  }
  std::fprintf(stderr,
               "gti edit compare: %zu edited bodies, diagnostics and "
               "inventory equal a whole build\n",
               compared);
}

} // namespace lang::driver::detail
