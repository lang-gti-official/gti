#include "edit_comparison.h"

#include "compilation_pipeline.h"
#include "gti/application_functions.h"
#include "gti/mir_printer.h"
#include "program_data.h"
#include "verified_units.h"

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
                                                   "constructor-initializer",
                                                   "designated-fields"};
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

void compareRefusedEdit(const CompilationRequest &request,
                        CompilationInputs whole,
                        const CheckedPackageEntries &application,
                        const std::vector<Diagnostic> &diagnostics,
                        ProgressObserver *progress) {
  whole.sourceGraph.setLambdaNames(application.lambdaNames);
  const auto all =
      detail::analyzeForArtifact(request, std::move(whole), progress);
  if (all.canGenerateCode())
    editDiffers("whether the program has errors");
  if (diagnosticText(diagnostics) != diagnosticText(all.diagnostics))
    editDiffers("the diagnostics of a program with errors");
  std::fprintf(stderr, "gti edit compare: the errors equal a whole build's\n");
}

FrontendResult compareAcceptedEdit(
    const CompilationRequest &request, const CompilationInputs &whole,
    std::shared_ptr<const CheckedPackageEntries> application,
    const LlvmReplacement &replacement, const ProgramData &recorded,
    const FunctionAt &functionAt, const std::vector<Diagnostic> &diagnostics,
    const PackageSourceChoice &packageSources, ProgressObserver *progress) {
  auto unedited = whole;
  unedited.sourceGraph.setLambdaNames(application->lambdaNames);
  auto part = detail::analyzeForArtifact(request, whole, progress,
                                         std::move(application));
  if (unedited.unitQueries)
    unedited.unitQueries->packageSources = packageSources;
  auto all = detail::analyzeForArtifact(request, std::move(unedited), progress);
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
    const auto partInventory = applicationInventory(
        part.semantics, part.hir, part.mir, part.omittedInventory);
    const auto allInventory =
        applicationInventory(all.semantics, all.hir, all.mir);
    if (partInventory.has_value() != allInventory.has_value())
      editDiffers("whether a dynamic call inventory forms");
    // The edited program also assumes what omitted code may still create;
    // only those assumptions may be extra.
    std::set<std::pair<std::string, std::string>> assumed;
    const auto shapes = applicationClassShapes(part.semantics, part.hir);
    for (const auto &[view, hidden] : part.hir.hiddenImplementations().views)
      for (const auto &row : hidden)
        assumed.emplace(shapes.at(view - 1), row.first);
    // What the last complete build recorded of each view. Without a record
    // the edit cannot use a view's implementations: a function whose check
    // depends on them has no facts and is compiled with its users.
    const std::map<std::string, ImplementationSet> *recorded = nullptr;
    for (const auto &unit : part.sourceGraph.sourceUnits())
      for (const auto &entries : unit.packageEntries)
        if (entries && entries->application)
          recorded = &entries->implementations;
    // Nothing is known to be free of borrows if it holds a view without an
    // implementation. An unreached body can create the only one, in this edit
    // or in an earlier one, which the record keeps.
    const auto lacksImplementation = [&](const ImplementationFacts &facts) {
      std::set<std::string> seen = facts.holds;
      std::vector<std::string> pending(seen.begin(), seen.end());
      while (!pending.empty()) {
        const auto view = std::move(pending.back());
        pending.pop_back();
        const auto whole = allInventory->implementations.find(view);
        if (whole == allInventory->implementations.end() ||
            whole->second.empty())
          return true;
        if (const auto edited = partInventory->implementations.find(view);
            edited != partInventory->implementations.end())
          for (const auto &[_, row] : edited->second)
            for (const auto &held : row.holds)
              if (seen.insert(held).second)
                pending.push_back(held);
      }
      return false;
    };
    // Nor is a cleanup known to be private if one of the views that it destroys
    // had an implementation whose cleanup is not. An edit that drops the last
    // use of that implementation still assumes it.
    const auto assumesCleanup = [&](const ImplementationFacts &facts) {
      std::set<std::string> seen = facts.destroys;
      std::vector<std::string> pending(seen.begin(), seen.end());
      while (!pending.empty()) {
        const auto view = std::move(pending.back());
        pending.pop_back();
        const auto whole = allInventory->implementations.find(view);
        const auto edited = partInventory->implementations.find(view);
        if (edited != partInventory->implementations.end())
          for (const auto &[type, row] : edited->second)
            if (!row.privateCleanup && assumed.contains({view, type}) &&
                (whole == allInventory->implementations.end() ||
                 !whole->second.contains(type)))
              return true;
        if (whole != allInventory->implementations.end())
          for (const auto &[_, row] : whole->second)
            for (const auto &destroyed : row.destroys)
              if (seen.insert(destroyed).second)
                pending.push_back(destroyed);
      }
      return false;
    };
    // `now` is the edit's.
    const auto sameFacts = [&](const ImplementationFacts &whole,
                               const ImplementationFacts &now) {
      const bool holds = whole.borrowFree == now.borrowFree
                             ? whole.holds == now.holds
                             : now.borrowFree && lacksImplementation(now);
      const bool destroys = whole.privateCleanup == now.privateCleanup
                                ? whole.destroys == now.destroys
                                : whole.privateCleanup && assumesCleanup(whole);
      return holds && destroys;
    };
    if (partInventory)
      for (const auto &[view, entries] : partInventory->implementations) {
        const auto found = allInventory->implementations.find(view);
        if (found == allInventory->implementations.end()) {
          if (!recorded || !recorded->contains(view))
            extra = "the presence of view " + view;
          continue;
        }
        const bool known = recorded && recorded->contains(view);
        for (const auto &[type, facts] : found->second)
          if (const auto same = entries.find(type); same == entries.end()) {
            if (known)
              editDiffers("the edit lacks implementation " + type +
                          " of view " + view);
          } else if (!sameFacts(facts, same->second)) {
            editDiffers("what the checks take from implementation " + type +
                        " of view " + view);
          }
        const auto cleanup = [&](const ApplicationInventory &inventory) {
          const auto known = inventory.cleanups.find(view);
          return known == inventory.cleanups.end() ? std::string()
                                                   : known->second;
        };
        if (cleanup(*partInventory) != cleanup(*allInventory) &&
            !assumesCleanup({.destroys = {view}}))
          editDiffers("what the cleanup of view " + view + " does");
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
  // instance still names its source. One that the edit only declared has the
  // source of the whole program's lambda with that identity.
  const auto wholeIds = persistentInstanceIdentities(all.semantics, all.hir);
  const auto editedIds = persistentInstanceIdentities(part.semantics, part.hir);
  const auto placeOf = [](const Lambda &lambda) {
    return std::string(lambda.bracket().source.text()) + ":" +
           std::to_string(lambda.bracket().position);
  };
  std::map<std::string, std::string> places;
  for (const auto &lambda : all.hir.lambdaInstances())
    if (lambda.source)
      places.emplace(wholeIds.lambdas[lambda.id - 1], placeOf(*lambda.source));
  const auto semanticLambda = [&](const FrontendResult &result) {
    auto sources = std::make_shared<std::map<std::size_t, std::string>>();
    for (const auto &lambda : result.hir.lambdaInstances())
      if (lambda.source) {
        sources->emplace(lambda.type.lambdaId, placeOf(*lambda.source));
      } else if (const auto *info = result.hir.lambdaCheck(lambda.id);
                 info && info->kept) {
        if (const auto place = places.find(info->kept->identity);
            place != places.end())
          sources->emplace(lambda.type.lambdaId, place->second);
      }
    return [&result, &placeOf, sources](std::size_t id) -> std::string {
      if (const auto *info = result.semantics.findLambda(LambdaId(id));
          info && info->declaration)
        return placeOf(*info->declaration);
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
      if ((lambda.source || lambda.bodyOmitted) &&
          lambda.id <= ids.lambdas.size())
        ids.lambdas[lambda.id - 1] = typeKey(typeKey, lambda.type);
    return ids;
  };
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
    // The program has one of each, and the checks above cover their bodies.
    if (kind == MirBodyKind::Module || kind == MirBodyKind::HostedStartup)
      continue;
    const auto *partNames = table(partIds, kind);
    const auto *allNames = table(allIds, kind);
    if (!partNames || !owner || owner > partNames->size() ||
        (*partNames)[owner - 1].empty())
      editDiffers("an edited body without a persistent identity");
    // A whole build does not lower a body its program does not reach; the
    // diagnostics above still cover it.
    auto match = std::ranges::find(*allNames, (*partNames)[owner - 1]);
    // A macro can make several lambdas at one place.
    if (kind == MirBodyKind::Lambda)
      for (auto next = match; next != allNames->end();
           next = std::find(next + 1, allNames->end(), *match))
        if (wholeIds
                .lambdas[static_cast<std::size_t>(next - allNames->begin())] ==
            editedIds.lambdas[owner - 1]) {
          match = next;
          break;
        }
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
  FrontendResult result;
  if (!generateArtifact(request, std::move(all), backend, progress, &result)
           .succeeded())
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
  return result;
}

std::string nameDeclarations(const std::string &text,
                             const FrontendResult &built) {
  const auto place = [&](SourceUnitId id, const std::string &name) {
    const auto *unit = built.sourceGraph.findUnit(id);
    return "<" + (unit ? unit->path.string() : "?") + " " + name + ">";
  };
  const auto name = [&](std::string_view key,
                        std::size_t id) -> std::optional<std::string> {
    if (key == "class") {
      const auto *type = built.semantics.findClassType(id);
      if (!type)
        return std::nullopt;
      const auto first = type->definitionFamilyPrimary;
      return place(type->sourceUnit,
                   type->qualifiedName +
                       (first ? " " + std::to_string(id - first) : ""));
    }
    if (key == "enum") {
      const auto *type = built.semantics.findEnumType(id);
      return type ? std::optional(place(type->sourceUnit, type->qualifiedName))
                  : std::nullopt;
    }
    // The type of a named function also writes its parameters and result.
    if (key == ";function") {
      const auto *function = built.semantics.findFunction(id);
      return function ? std::optional(place(function->sourceUnit,
                                            function->qualifiedName))
                      : std::nullopt;
    }
    if (key == "field" || key == "unique-field" || key == ":storage" ||
        key == ";global") {
      const auto *field = built.semantics.database().findSymbol(id);
      return field ? std::optional(
                         place(field->sourceUnit,
                               field->qualifiedName +
                                   (field->generated ? " generated" : "")))
                   : std::nullopt;
    }
    return std::nullopt;
  };
  std::string out;
  std::size_t from = 0;
  for (auto equals = text.find('='); equals != std::string::npos;
       equals = text.find('=', equals + 1)) {
    auto end = equals + 1;
    while (end < text.size() &&
           std::isdigit(static_cast<unsigned char>(text[end])))
      ++end;
    auto start = equals;
    // A constant object writes the numbers of its fields before their values.
    while (start > 0 &&
           std::isdigit(static_cast<unsigned char>(text[start - 1])))
      --start;
    if (start != equals) {
      if (start == 0 || start < from || equals - start > 19 ||
          (text[start - 1] != '{' && text[start - 1] != ','))
        continue;
      if (const auto named =
              name("field", std::stoull(text.substr(start, equals - start)))) {
        out.append(text, from, start - from);
        out += *named;
        from = equals;
      }
      continue;
    }
    while (start > 0 &&
           (std::islower(static_cast<unsigned char>(text[start - 1])) ||
            text[start - 1] == '-'))
      --start;
    if (start > 0 && (text[start - 1] == ':' ||
                      (text[start - 1] == ';' &&
                       (text.compare(start, equals - start, "function") == 0 ||
                        text.compare(start, equals - start, "global") == 0))))
      --start;
    if (end == equals + 1 || end - equals > 19 || text[equals + 1] == '0')
      continue;
    const auto named =
        name(std::string_view(text).substr(start, equals - start),
             std::stoull(text.substr(equals + 1, end - equals - 1)));
    if (!named)
      continue;
    out.append(text, from, equals + 1 - from);
    out += *named;
    from = end;
  }
  out.append(text, from);

  // The fields that lead to a borrow are a list.
  for (const std::string_view list : {"field(result=[", ";source=[", "{path=["})
    for (auto at = out.find(list); at != std::string::npos;
         at = out.find(list, at + 1)) {
      const auto start = at + list.size();
      const auto end = out.find(']', start);
      if (end == std::string::npos)
        break;
      std::string names;
      for (auto next = start; next < end;) {
        const auto stop = std::min(out.find(',', next), end);
        const auto number = out.substr(next, stop - next);
        const bool numeric =
            !number.empty() && number.size() < 19 &&
            number.find_first_not_of("0123456789") == std::string::npos;
        const auto named =
            numeric ? name("field", std::stoull(number)) : std::nullopt;
        names += (names.empty() ? "" : ",") + named.value_or(number);
        next = stop + 1;
      }
      out.replace(start, end - start, names);
    }

  // So is the class or enum of a constant object.
  constexpr std::string_view aggregate = "aggregate:";
  for (auto at = out.find(aggregate); at != std::string::npos;
       at = out.find(aggregate, at + 1)) {
    const auto kind = at + aggregate.size();
    const auto start = kind + 2;
    auto end = start;
    while (end < out.size() &&
           std::isdigit(static_cast<unsigned char>(out[end])))
      ++end;
    if (end == start || end - start > 18)
      continue;
    const auto key =
        out[kind] == char('0' + int(ConstantAggregateKind::Object)) ? "class"
        : out[kind] == char('0' + int(ConstantAggregateKind::PayloadEnum))
            ? "enum"
            : "";
    if (const auto named =
            name(key, std::stoull(out.substr(start, end - start))))
      out.replace(start, end - start, *named);
  }
  return out;
}

BodyTexts bodyTexts(const FrontendResult &whole) {
  const auto ids = persistentInstanceIdentities(whole.semantics, whole.hir);
  // Every instance of generic code has the same number for a lambda in it, so
  // a type names where that is written: the function, and which lambda of it.
  // A call names the instance.
  std::map<std::size_t, std::string> lambdas;
  for (const auto &lambda : whole.hir.lambdaInstances()) {
    std::string name;
    if (lambda.source)
      name = lambda.source->bracket().source.text();
    if (const auto *info = whole.hir.lambdaCheck(lambda.id);
        info && info->lexicalFunction)
      name += " " + std::string(info->lexicalFunction->name().lexeme);
    lambdas.emplace(
        lambda.type.lambdaId,
        name + " " + std::to_string(ids.lambdaNumbers[lambda.id - 1].second));
  }
  const auto lambdaName = [&](std::size_t id) {
    const auto found = lambdas.find(id);
    return found == lambdas.end() ? "unknown lambda" : found->second;
  };
  BodyTexts result;
  for (const auto address : enumerateMirBodyAddresses(whole.mir)) {
    const std::vector<std::string> *names = nullptr;
    switch (address.kind) {
    case MirBodyKind::Function:
      names = &ids.functions;
      break;
    case MirBodyKind::Constructor:
      names = &ids.constructors;
      break;
    case MirBodyKind::Destructor:
      names = &ids.destructors;
      break;
    case MirBodyKind::Lambda:
      names = &ids.lambdas;
      break;
    default:
      break;
    }
    const auto *body = findMirBody(whole.mir, address);
    if (!names || !body || !address.owner || address.owner > names->size() ||
        (*names)[address.owner - 1].empty())
      continue;
    result.emplace(
        std::pair(unsigned(address.kind), (*names)[address.owner - 1]),
        nameDeclarations(
            canonicalMirText(MirPrinter().print(withoutPlaces(*body)), ids,
                             lambdaName),
            whole));
  }
  return result;
}

AssumedViews assumedViews(const ApplicationInventory &recorded,
                          const ApplicationInventory &whole) {
  AssumedViews result;
  for (const auto &[view, known] : recorded.implementations) {
    const auto now = whole.implementations.find(view);
    if (now == whole.implementations.end() ||
        std::ranges::any_of(known, [&](const auto &row) {
          return !now->second.contains(row.first);
        }))
      result.gone.insert(view);
  }
  const auto relies = [&](const ImplementationFacts &facts) {
    const auto about = [&](const std::string &view) {
      return result.gone.contains(view) || result.behind.contains(view);
    };
    return std::ranges::any_of(facts.holds, about) ||
           std::ranges::any_of(facts.destroys, about);
  };
  const auto cleanup = [](const ApplicationInventory &inventory,
                          const std::string &view) {
    const auto found = inventory.cleanups.find(view);
    return found == inventory.cleanups.end() ? std::string() : found->second;
  };
  for (bool more = true; more;) {
    more = false;
    for (const auto &[view, known] : recorded.implementations) {
      if (result.gone.contains(view) || result.behind.contains(view))
        continue;
      const bool otherCleanup = cleanup(recorded, view) != cleanup(whole, view);
      const auto &now = whole.implementations.at(view);
      // An implementation only says what it holds while none of that can carry
      // a borrow, so the record may not say it any more.
      if (std::ranges::any_of(known, [&](const auto &row) {
            const auto &[type, before] = row;
            const auto &after = now.at(type);
            return (relies(before) || relies(after)) &&
                   (otherCleanup || (!before.borrowFree && after.borrowFree) ||
                    (!before.privateCleanup && after.privateCleanup));
          })) {
        result.behind.insert(view);
        more = true;
      }
    }
  }
  return result;
}

} // namespace lang::driver::detail
