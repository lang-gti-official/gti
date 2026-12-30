#include "edit_comparison.h"

#include "compilation_pipeline.h"
#include "gti/application_functions.h"
#include "gti/mir_printer.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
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

std::string
canonicalMirText(std::string text, const PersistentInstanceIdentities &ids,
                 const std::function<std::string(std::size_t)> &lambdaType) {
  static const std::map<std::string, int> instances = {
      {"function", 0},
      {"function-pointer-function", 0},
      {"forward-caller", 0},
      {"constructor", 1},
      {"destructor", 2},
      {"lambda", 3},
      {"function-pointer-lambda", 3},
      {"instance", 4},
      {"dispatch-class", 4},
      {"base", 4},
      {"unique-base", 4}};
  // HIR values, statements and bindings are numbered across the program, so
  // an edited program, which omits bodies, numbers them differently. Each is
  // renumbered in the order the text meets it, one numbering per kind, so
  // that two mentions of one id stay one. These are every place the MIR
  // printer writes one:
  // - with a prefix, anywhere: `v<N>` a value (and MirValueId provenance,
  //   numbered alike in both programs), `s<N>` a statement, `b<N>` a binding;
  // - a bare number or list after these keys;
  // - `;arguments=[...]`, a constructor initializer's values.
  static const std::map<std::string, char> hirIds = {
      {"hir-value", 'v'}, {"call-site", 'v'}, {"end-hir", 'v'},
      {"roots", 'v'},     {"statement", 's'}, {"hir-statement", 's'},
      {"core", 's'},      {"binding", 'b'},   {"carriers", 'b'}};
  // In a printed body, field selectors (including cleanup steps) are
  // declaration symbols. Keep them exact, just like unique-field and
  // designated-fields. They can numerically coincide with a local binding.
  // Other ids that the two programs number differently.
  static const std::set<std::string> renumbered = {"caller-site",
                                                   "symbol",
                                                   "thread-local-storage",
                                                   "source",
                                                   "hir",
                                                   "domain",
                                                   "site",
                                                   "full-expression",
                                                   "failure-site",
                                                   "failure-sites",
                                                   "root",
                                                   "constructor-initializer"};
  std::map<std::string, std::map<std::string, std::size_t>> seen;
  const auto hirId = [&](char kind, const std::string &digits) {
    auto &order = seen[std::string(1, kind)];
    return std::string(1, kind) + "#" +
           std::to_string(
               order.try_emplace(digits, order.size()).first->second);
  };
  {
    std::string prefixed;
    for (std::size_t index = 0; index < text.size();) {
      const char c = text[index];
      const bool boundary =
          index == 0 ||
          !(std::isalnum(static_cast<unsigned char>(text[index - 1])) ||
            text[index - 1] == '-' || text[index - 1] == '_' ||
            text[index - 1] == '#' || text[index - 1] == '%' ||
            text[index - 1] == '"');
      auto digits = index + 1;
      while (digits < text.size() &&
             std::isdigit(static_cast<unsigned char>(text[digits])))
        ++digits;
      if ((c == 'v' || c == 's' || c == 'b') && boundary &&
          digits > index + 1 &&
          (digits == text.size() ||
           !(std::isalpha(static_cast<unsigned char>(text[digits])) ||
             text[digits] == '_'))) {
        const auto number = text.substr(index + 1, digits - index - 1);
        prefixed += number == "0" ? std::string(1, c) + "0" : hirId(c, number);
        index = digits;
        continue;
      }
      prefixed += c;
      ++index;
    }
    text = std::move(prefixed);
  }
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
    const auto kind = hirIds.find(key);
    const bool initializerArguments =
        key == "arguments" && start > 0 && text[start - 1] == ';';
    // A list of allocation-order ids.
    if ((renumbered.contains(key) || kind != hirIds.end() ||
         initializerArguments) &&
        equals + 1 < text.size() && text[equals + 1] == '[') {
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
          out +=
              kind != hirIds.end() ? hirId(kind->second, item)
              : initializerArguments
                  ? hirId('v', item)
                  : "#" + std::to_string(order.try_emplace(item, order.size())
                                             .first->second);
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
        (key == "pointee" || key == "unique-pointee" ||
         (key == "class" && start > 1 &&
          (text[start - 1] == ' ' ||
           (text[start - 1] == ';' && text[start - 2] == ')')))) &&
        number && *number != 0;

    // MirPrinter::type writes a semantic declaration immediately after
    // native-c. Both analyses see the same declarations, even when they
    // instantiate different functions. Calls and signatures still name HIR
    // instances and must go through the instance table below.
    const bool typeFunction = [&] {
      if (key != "function" || start < 2 || text[start - 1] != ';')
        return false;
      const auto field = text.rfind(';', start - 2);
      return field != std::string::npos &&
             text.compare(field, 10, ";native-c=") == 0;
    }();
    // Within a type, `lambda` is the semantic lambda, numbered as analysis
    // meets it.
    const bool typeLambda = key == "lambda" && start > 0 &&
                            text[start - 1] == ';' && number && *number != 0 &&
                            lambdaType;
    // What `selection` means depends on the kind of its projection.
    const auto projection =
        key == "selection" ? out.rfind("projection(") : std::string::npos;
    const auto projected =
        projection == std::string::npos
            ? std::string()
            : out.substr(projection + 11,
                         out.find(';', projection) - projection - 11);
    const auto selects = [&](MirProjectionKind wanted) {
      return number && *number != 0 &&
             projected == std::to_string(static_cast<int>(wanted));
    };
    // A thread's initializer is named by the symbol of its storage.
    const auto initializer =
        std::to_string(static_cast<int>(MirBodyKind::ThreadLocalInitializer)) +
        ':';
    if (key == "body-target" && value.starts_with(initializer)) {
      auto &order = seen["thread-local-storage"];
      out +=
          initializer + "#" +
          std::to_string(
              order.try_emplace(value.substr(initializer.size()), order.size())
                  .first->second);
    } else if (selects(MirProjectionKind::Index) ||
               selects(MirProjectionKind::Dereference) ||
               selects(MirProjectionKind::RawIndex) ||
               selects(MirProjectionKind::RawDereference)) {
      auto &order = seen[key];
      out += "#" + std::to_string(
                       order.try_emplace(value, order.size()).first->second);
    } else if (typeFunction) {
      out += value;
    } else if (typeLambda) {
      out += "<" + lambdaType(*number) + ">";
    } else if (kind != hirIds.end() && number && *number != 0) {
      out += hirId(kind->second, value);
    } else if (classInstance || selects(MirProjectionKind::Base)) {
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

void compareAcceptedEdit(
    const CompilationRequest &request, const CompilationInputs &whole,
    std::shared_ptr<const CheckedPackageEntries> application,
    const LlvmReplacement &replacement, const ProgramData &recorded,
    const FunctionAt &functionAt, const std::vector<Diagnostic> &diagnostics,
    ProgressObserver *progress) {
  auto part = detail::analyzeForArtifact(request, whole, progress,
                                         std::move(application));
  auto all = detail::analyzeForArtifact(request, whole, progress);
  if (!all.canGenerateCode() || !part.canGenerateCode())
    editDiffers("whether code can be generated");
  if (part.testCases != all.testCases)
    editDiffers("the test catalog");
  if (diagnosticText(diagnostics) != diagnosticText(all.diagnostics))
    editDiffers("the diagnostics");
  // A view or an implementation that only the edit has. It checks each edited
  // body, also one that the whole program no longer reaches.
  std::string extra;
  {
    const auto partIds = persistentInstanceIdentities(part.semantics, part.hir);
    const auto allIds = persistentInstanceIdentities(all.semantics, all.hir);
    const auto partInventory = applicationInventory(
        part.semantics, part.sourceGraph, part.hir, part.mir, partIds,
        part.reusedDiagnosticInventory ? InventoryProof::MatchedDemandClosure
                                       : InventoryProof::Unverified);
    const auto allInventory = applicationInventory(
        all.semantics, all.sourceGraph, all.hir, all.mir, allIds);
    if (partInventory.has_value() != allInventory.has_value())
      editDiffers("whether a dynamic call inventory forms");
    // The edited program also assumes what omitted code may still create;
    // only those assumptions may be extra.
    std::set<std::pair<std::string, std::string>> assumed;
    const auto shapes = applicationClassShapes(part.semantics, part.hir);
    for (const auto &[view, hidden] : part.hir.hiddenImplementations())
      for (const auto &row : hidden)
        assumed.emplace(shapes.at(view - 1), row.first);
    // Every function whose address the whole program takes is one the edit
    // knew an indirect call may reach: taken in it, or assumed.
    const auto partTargets =
        indirectTargets(part.sourceGraph, part.hir, part.mir, partIds);
    const auto allTargets =
        indirectTargets(all.sourceGraph, all.hir, all.mir, allIds);
    if (!partTargets || !allTargets)
      editDiffers("whether indirect call targets can be named");
    for (const auto &function : allTargets->pointerFunctions)
      if (!partTargets->pointerFunctions.contains(function) &&
          !part.hir.assumedPointerTargets().recorded.contains(function))
        editDiffers("the indirect call target " + function);
    // What the last complete build recorded of each view. Without a record
    // the edit cannot use a view's implementations: a function whose check
    // depends on them has no facts and is compiled with its users.
    const std::map<std::string, std::map<std::string, bool>> *recorded =
        nullptr;
    for (const auto &unit : part.sourceGraph.sourceUnits())
      for (const auto &entries : unit.packageEntries)
        if (entries && entries->application)
          recorded = &entries->implementations;
    if (partInventory)
      for (const auto &[view, entries] : partInventory->implementations) {
        const auto found = allInventory->implementations.find(view);
        if (found == allInventory->implementations.end()) {
          extra = "the presence of view " + view;
          continue;
        }
        const bool known = recorded && recorded->contains(view);
        for (const auto &[type, borrowFree] : found->second)
          if (const auto same = entries.find(type); same == entries.end()) {
            if (known)
              editDiffers("the edit lacks implementation " + type +
                          " of view " + view);
          } else if (same->second != borrowFree)
            editDiffers("whether implementation " + type + " of view " + view +
                        " can carry a checked borrow");
        for (const auto &row : entries)
          if (!found->second.contains(row.first) &&
              !assumed.contains({view, row.first}))
            extra = "the implementation " + row.first + " of view " + view;
      }
  }
  // The verified MIR of each compiled body. Program-wide numbering differs
  // between the two programs: instance references are compared by their
  // persistent identity, and allocation-order ids by first occurrence.
  // A lambda's identity counts it among those its creator's body forms,
  // which an omitted creator does not; name it by its source and parameters.
  // A lambda checked in an imported package has no record in this model; its
  // instance still names its source.
  const auto semanticLambda = [](const FrontendResult &result) {
    auto sources = std::make_shared<std::map<std::size_t, std::string>>();
    for (const auto &lambda : result.hir.lambdaInstances())
      if (lambda.source)
        sources->emplace(lambda.type.lambdaId,
                         std::string(lambda.source->bracket().source.text()) +
                             ":" +
                             std::to_string(lambda.source->bracket().position));
    return [&result, sources](std::size_t id) -> std::string {
      if (const auto *info = result.semantics.findLambda(LambdaId(id));
          info && info->declaration)
        return std::string(info->declaration->bracket().source.text()) + ":" +
               std::to_string(info->declaration->bracket().position);
      if (const auto found = sources->find(id); found != sources->end())
        return found->second;
      return "unknown lambda " + std::to_string(id);
    };
  };
  // One source lambda has an instance per enclosing generic instance: tell
  // them apart by their type, naming declarations, which both programs number
  // alike, and lambdas by source.
  const auto named = [&](const FrontendResult &result) {
    auto ids = persistentInstanceIdentities(result.semantics, result.hir);
    const auto lambdaName = semanticLambda(result);
    const auto typeKey = [&](const auto &self,
                             const SemanticType &type) -> std::string {
      std::string key = std::to_string(static_cast<int>(type.kind)) + "." +
                        std::to_string(type.classId) + "." +
                        std::to_string(type.enumId) + "." +
                        std::to_string(type.functionId) + "." +
                        std::to_string(type.arrayLength) + "." +
                        std::to_string(static_cast<int>(type.referenceAccess));
      if (type.lambdaId)
        key += ".<" + lambdaName(type.lambdaId) + ">";
      key += "(";
      for (const auto &argument : type.arguments)
        key += self(self, argument) + ",";
      // The enclosing generic instance's arguments.
      const auto &context = type.lambdaContext.arguments();
      for (const auto *types : {&context.classTypes, &context.functionTypes}) {
        key += "[";
        for (const auto &argument : *types)
          key += self(self, argument) + ",";
        key += "]";
      }
      return key + ")";
    };
    for (const auto &lambda : result.hir.lambdaInstances())
      if (lambda.source && lambda.id <= ids.lambdas.size())
        ids.lambdas[lambda.id - 1] = typeKey(typeKey, lambda.type);
    return ids;
  };
  const auto wholeIds = persistentInstanceIdentities(all.semantics, all.hir);
  const auto partIds = named(part);
  const auto allIds = named(all);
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
  std::size_t unreached = 0;
  for (const auto &[kind, owner] : replacement.bodies) {
    const auto *partNames = table(partIds, kind);
    const auto *allNames = table(allIds, kind);
    if (!partNames || !owner || owner > partNames->size() ||
        (*partNames)[owner - 1].empty())
      editDiffers("an edited body without a persistent identity");
    // A whole build does not lower a body its program does not reach; the
    // diagnostics above still cover it.
    const auto match = std::ranges::find(*allNames, (*partNames)[owner - 1]);
    if (match == allNames->end()) {
      ++unreached;
      continue;
    }
    // Constructors run their own copies of a field's default. An edit does not
    // check a library class's copy again.
    if (kind == MirBodyKind::FieldInitializers) {
      const auto &row = part.hir.classInstances()[owner - 1];
      const auto &units = part.sourceGraph.sourceUnits();
      const auto unit =
          std::ranges::find(units, row.sourceUnit, &SourceUnit::id);
      if (unit != units.end() &&
          (unit->verifiedPackageBodies ||
           part.sourceGraph.isCompilerTrusted(unit->id)) &&
          std::ranges::none_of(row.fields, [](const auto &field) {
            return field.initializer.has_value();
          }))
        continue;
    }
    const auto *partBody = findMirBody(part.mir, {kind, owner});
    const auto *allBody = findMirBody(
        all.mir,
        {kind, static_cast<std::size_t>(match - allNames->begin()) + 1});
    if (!partBody || !allBody)
      editDiffers("whether an edited body exists");
    const auto partText = canonicalMirText(MirPrinter().print(*partBody),
                                           partIds, semanticLambda(part));
    const auto allText = canonicalMirText(MirPrinter().print(*allBody), allIds,
                                          semanticLambda(all));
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
  if (!extra.empty() && unreached == 0)
    editDiffers(extra);
  // The edit kept the recorded data. Compare it with the whole program's,
  // not with the edit's own view of it.
  auto data = programData(all, wholeIds, functionAt);
  std::vector<LlvmStorage> storage;
  auto options = llvmBackendOptions(request);
  options.codegen = {};
  options.storage = &storage;
  options.storageOnly = true;
  LlvmBackend backend(options);
  if (!generateArtifact(request, std::move(all), backend, progress).succeeded())
    editDiffers("whether static storage can be described");
  data.describe(storage, wholeIds);
  if (const auto reason = recorded.differs(data); !reason.empty())
    editDiffers("data that the edit kept: " + reason);
  std::fprintf(stderr,
               "gti edit compare: %zu edited bodies, diagnostics and "
               "inventory equal a whole build\n",
               compared);
  if (unreached != 0)
    std::fprintf(stderr,
                 "gti edit compare: %zu edited bodies a whole build does not "
                 "reach\n",
                 unreached);
}

} // namespace lang::driver::detail
