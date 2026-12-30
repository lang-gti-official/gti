#include "application_records.h"

#include "compiled_module_archive.h"
#include "gti/driver/project_records.h"
#include "sha256.h"

#include "gti/application_comparison.h"
#include "gti/ast.h"
#include "gti/driver/artifact.h"
#include "gti/instance_identities.h"
#include "gti/lexer.h"
#include "gti/mir.h"
#include "gti/region_link_records.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <type_traits>

namespace lang::driver::detail {
namespace {

constexpr std::string_view schema = "gti-application-records-22";

std::optional<std::string> generatedTestSelector(const FunctionDecl *source) {
  if (source) {
    if (source->generatedTestEntry())
      return std::string();
    if (!source->generatedTestCaseName().empty())
      return source->generatedTestCaseName();
  }
  return std::nullopt;
}

std::vector<MacroHostInput> observedMacroInputs(const SourceGraph &graph) {
  const auto snapshot = graph.sharedMacroInputs();
  return snapshot ? snapshot->hostInputs() : std::vector<MacroHostInput>{};
}

class Writer {
public:
  void text(std::string_view value) {
    number(value.size());
    bytes.append(value);
  }
  void number(std::uint64_t value) {
    for (int i = 0; i < 8; ++i)
      bytes.push_back(static_cast<char>(value >> (8 * i)));
  }
  // One byte for each seven bits, for tables with many small numbers.
  void compact(std::uint64_t value) {
    for (; value >= 0x80; value >>= 7)
      bytes.push_back(static_cast<char>(value | 0x80));
    bytes.push_back(static_cast<char>(value));
  }
  std::string bytes;
};

class Reader {
public:
  explicit Reader(std::string_view bytes) : bytes(bytes) {}
  std::string text() {
    const auto size = number();
    if (size > bytes.size())
      throw std::invalid_argument("truncated application record");
    std::string value(bytes.substr(0, size));
    bytes.remove_prefix(size);
    return value;
  }
  std::string boundedText(std::size_t limit) {
    const auto size = number();
    if (size > limit || size > bytes.size())
      throw std::invalid_argument("invalid application graph text");
    std::string value(bytes.substr(0, size));
    bytes.remove_prefix(size);
    return value;
  }
  std::uint64_t number() {
    if (bytes.size() < 8)
      throw std::invalid_argument("truncated application record");
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
      value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i]))
               << (8 * i);
    bytes.remove_prefix(8);
    return value;
  }
  std::uint64_t compact() {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
      if (bytes.empty())
        break;
      const auto byte = static_cast<unsigned char>(bytes.front());
      bytes.remove_prefix(1);
      if (shift == 63 && byte > 1)
        break;
      value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
      if (byte < 0x80)
        return value;
    }
    throw std::invalid_argument("invalid compact number");
  }
  [[nodiscard]] bool done() const { return bytes.empty(); }

private:
  std::string_view bytes;
};

template <typename Visit>
void functionsIn(const StmtList &items, bool generic, Visit visit) {
  for (const auto &item : items) {
    if (!item)
      continue;
    if (const auto *function = stmtAs<FunctionDecl>(item.get())) {
      if (function->body() && function->body()->extent())
        visit(*function, generic || !function->genericParameters().empty());
    } else if (const auto *space = stmtAs<NamespaceDecl>(item.get())) {
      functionsIn(space->declarations(), generic, visit);
    } else if (const auto *owner = stmtAs<ClassDecl>(item.get())) {
      functionsIn(owner->members(),
                  generic || !owner->genericParameters().empty() ||
                      !owner->genericArgumentPatterns().empty(),
                  visit);
    }
  }
}

// What the lambdas a function defines can do, in no particular order. Empty
// if one is not known.
std::string ownedLambdaFacts(const std::vector<HirLambdaId> &lambdas,
                             const ApplicationBodies &bodies) {
  std::multiset<std::string> rows;
  for (const auto id : lambdas) {
    const auto found = bodies.lambdas.find(id);
    if (found == bodies.lambdas.end() || found->second.empty())
      return {};
    rows.insert(found->second);
  }
  std::string result;
  for (const auto &row : rows)
    result += row;
  return result;
}

// Track each address-taken lambda separately, including the application's.
// Moving an effect between task and pointer adapters can preserve the union
// for their owner while changing what an omitted indirect call reaches.
// An erased callback in a dependency can still reach application code.
// Its persistent identity selects the adapter, not the effects of that code.
// Keep unavailable or ambiguous evidence distinct from a proven empty set.
std::map<std::string, std::string>
adapterStorage(const IndirectTargets &targets,
               const PersistentInstanceIdentities &ids,
               const ApplicationBodies &bodies) {
  std::map<std::string, std::string> result;
  if (targets.pointerLambdas.empty() && targets.addressTakenLambdas.empty())
    return result;
  for (std::size_t index = 0; index < ids.lambdas.size(); ++index) {
    const auto &name = ids.lambdas[index];
    if (!targets.pointerLambdas.contains(name) &&
        !targets.addressTakenLambdas.contains(name))
      continue;
    const auto [row, unique] = result.try_emplace(name);
    const auto found = bodies.lambdas.find(index + 1);
    if (!unique || found == bodies.lambdas.end())
      row->second.clear();
    else
      row->second = found->second;
  }
  return result;
}

// Callers know whether a function can fail.
bool raises(const MirProgram &mir, MirBodyKind kind, std::size_t id) {
  const auto check = [](const auto *instance) {
    return instance && instance->mayRaiseDefinedFailure;
  };
  switch (kind) {
  case MirBodyKind::Function:
    return check(mir.findFunctionInstance(id));
  case MirBodyKind::Constructor:
    return check(mir.findConstructorInstance(id));
  case MirBodyKind::Destructor:
    return check(mir.findDestructorInstance(id));
  default:
    return false;
  }
}

std::string digest(std::string_view bytes) {
  Sha256 hash;
  hash.update(bytes);
  return hash.finishHex();
}

// The same bytes can belong to a different package, or select different
// tokens and procedural input grammar. Bind every unit, even dependencies
// whose text and parser offsets are omitted from the ordinary edit tables.
std::string linkSourceIdentity(const SourceUnit &unit, std::string_view text) {
  if (!unit.syntaxDigest)
    return {};
  Writer selection;
  selection.number(unit.syntaxDigest);
  selection.number(static_cast<unsigned>(unit.role));
  selection.number(unit.entry);
  selection.number(unit.prelude);
  for (const auto *part : {&unit.packageIdentity, &unit.packageRelativePath,
                           &unit.standardLibraryName}) {
    selection.number(part->has_value());
    if (*part)
      selection.text(**part);
  }
  selection.number(unit.proceduralSourceGroups.size());
  for (const auto offset : unit.proceduralSourceGroups)
    selection.number(offset);
  Sha256 hash;
  hash.update(selection.bytes);
  hash.update(text);
  return hash.finishHex();
}

std::string embeddedIn(const SourceUnit &unit) {
  std::string result;
  for (const auto &file : unit.embeddedFiles)
    result += std::to_string(file.keyword.position) + ' ' +
              std::to_string(file.digest) + '\n';
  return result;
}

// The function whose definition contains `position`. Empty if none.
std::string signatureAt(const SourceText &source, std::size_t position) {
  const auto next = std::ranges::upper_bound(source.functions, position, {},
                                             &SourceFunction::start);
  if (next == source.functions.begin())
    return {};
  const auto &function = *std::prev(next);
  return position < function.end ? function.signature : std::string();
}

// Names that code can use without writing them.
bool implicitlyNamed(std::string_view name) {
  static const std::set<std::string_view> names{
      "main",          "begin",   "end",    "begin_mut", "end_mut", "cbegin",
      "cend",          "size",    "empty",  "get",       "get_mut", "visit",
      "visit_fields",  "as_span", "invoke", "make",      "share",   "transfer",
      "default_value", "next",    "test"};
  return names.contains(name);
}

bool inIdentifier(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// As a member, if asked.
bool contains(std::string_view text, std::string_view word,
              bool member = false) {
  for (auto at = text.find(word); at != std::string_view::npos;
       at = text.find(word, at + 1)) {
    if ((at != 0 && inIdentifier(text[at - 1])) ||
        (at + word.size() != text.size() &&
         inIdentifier(text[at + word.size()])))
      continue;
    const auto before = text.substr(0, at).find_last_not_of(" \t\r\n");
    if (!member ||
        (before != std::string_view::npos &&
         (text[before] == '.' || text[before] == '>' || text[before] == ':')))
      return true;
  }
  return false;
}

// Warnings about a body that only its own code decides.
bool isRecordable(const Diagnostic &diagnostic) {
  return diagnostic.severity == DiagnosticSeverity::Warning &&
         (diagnostic.group == "unreachable-code" ||
          diagnostic.group == "unused-mut" ||
          diagnostic.group == "unused-unsafe");
}

// `write` and `read` agree because both follow this.
template <typename Span, typename Text, typename Number, typename Count,
          typename Row>
void eachPart(Row &row, Span span, Text text, Number number, Count count) {
  text(row.code);
  number(row.phase);
  text(row.group);
  span(row.primary);
  text(row.message);
  count(row.related);
  for (auto &related : row.related) {
    span(related.span);
    text(related.message);
  }
  count(row.fixes);
  for (auto &fix : row.fixes) {
    span(fix.span);
    text(fix.replacement);
    text(fix.message);
    number(fix.preferred);
    number(fix.applicability);
    text(fix.repairId);
  }
  count(row.hints);
  for (auto &hint : row.hints)
    text(hint);
  count(row.tags);
  for (auto &tag : row.tags)
    number(tag);
}

std::size_t linesBefore(std::string_view text, std::size_t end) {
  return static_cast<std::size_t>(
      std::ranges::count(text.substr(0, end), '\n'));
}

using SourceName = std::pair<std::string, std::size_t>;
using DirectCalls = std::map<std::string, std::map<std::size_t, SourceName>>;
DirectCalls directCalls(const FrontendResult &built, const SourceUnit &entry) {
  // A written direct call in a non-template body has one resolved target.
  // Never infer a negative dependency from missing HIR (unreachable code),
  // dispatch, a macro expansion or the body of a generic instance.
  DirectCalls calls;
  for (const auto &caller : built.hir.functionInstances()) {
    if (caller.owner || !caller.source ||
        !separateApplicationBody(*caller.source) ||
        !caller.typeArguments.empty() || !caller.valueArguments.empty())
      continue;
    const auto &extent = caller.source->body()->extent();
    const auto *unit = built.sourceGraph.findUnit(caller.sourceUnit);
    if (!extent || !unit || unit->role != SourceUnitRole::Application ||
        unit->packageIdentity != entry.packageIdentity)
      continue;
    for (const auto &value : caller.body.values) {
      if (value.kind != HirValueKind::Call || !value.functionTarget ||
          value.dispatch != CallDispatch::Static || value.receiver)
        continue;
      const auto &name = value.writtenUse;
      const auto &target =
          built.hir.functionInstances()[*value.functionTarget - 1];
      if (!name || name->source.text() != extent->source ||
          name->position < extent->start || name->position >= extent->end ||
          target.owner || !target.source ||
          !separateApplicationBody(*target.source) ||
          name->lexeme != target.source->name().lexeme)
        continue;
      const auto &to = target.source->name();
      const SourceName resolved(to.source.text(), to.position);
      auto [row, unique] =
          calls[extent->source].emplace(name->position, resolved);
      if (!unique && row->second != resolved)
        row->second = {};
    }
  }
  return calls;
}

// A macro or other implicit call can depend on a callee whose name does not
// occur at the call in the original source. Such an edge requires a full build
// when the callee's facts change. Generated test wrappers are rebuilt anyway.
std::set<std::string> opaqueCallees(const HirProgram &hir) {
  std::set<std::string> result;
  const auto inspect = [&](const HirBody &body) {
    for (const auto &value : body.values) {
      const bool item = value.kind == HirValueKind::FunctionItem;
      if ((!item && value.kind != HirValueKind::Call) || !value.functionTarget)
        continue;
      const auto &target = hir.functionInstances()[*value.functionTarget - 1];
      if (!target.source)
        continue;
      if (const auto &name = value.writtenUse) {
        if (name->lexeme == target.source->name().lexeme)
          continue;
        // A specialized call through a function-item parameter gets
        // regenerated. Its item selection is a separate use above.
        if (!item && name->functionItemParameter)
          continue;
      }
      result.insert(target.source->name().lexeme);
    }
  };
  for (const auto &caller : hir.functionInstances())
    if (!generatedTestSelector(caller.source))
      inspect(caller.body);
  for (const auto &caller : hir.constructorInstances())
    inspect(caller.body);
  for (const auto &caller : hir.destructorInstances())
    inspect(caller.body);
  for (const auto &caller : hir.lambdaInstances())
    inspect(caller.body);
  for (const auto &caller : hir.classInstances()) {
    inspect(caller.fieldInitializers);
    inspect(caller.staticFieldInitializers);
  }
  for (const auto &storage : hir.threadLocalStorage())
    inspect(storage.initializer);
  inspect(hir.module());
  return result;
}

// Bind the location read to a written token in an independently replaceable
// body. Defaults may use the containing call's location instead of their own.
const HirWrittenUse *sourceObserver(const HirFunctionInstance &function,
                                    const MirInstruction &instruction,
                                    const SourceLocationLiteral &location,
                                    const FrontendResult &built) {
  if (!function.source || function.owner ||
      !separateApplicationBody(*function.source) ||
      !function.typeArguments.empty() || !function.valueArguments.empty())
    return nullptr;
  const auto &extent = function.source->body()->extent();
  const auto *text = built.sources.find(location.file);
  if (!extent || !text ||
      !validApplicationExtent(*function.source, location.file, *text, 0))
    return nullptr;
  const auto anchor = [&](const HirValue &value) -> const HirWrittenUse * {
    const auto &at = value.writtenUse;
    if (!at || at->source.text() != location.file ||
        at->callPosition < extent->start || at->callPosition >= extent->end ||
        at->callLine <= 0 ||
        static_cast<std::uint32_t>(at->callLine) != location.line)
      return nullptr;
    return &*at;
  };
  if (!instruction.hirValue)
    return nullptr;
  const auto *value = function.body.findValue(instruction.hirValue);
  if (!value || value->sourceLocation != instruction.sourceLocation)
    return nullptr;
  const HirWrittenUse *result = nullptr;
  bool defaultArgument = false;
  for (const auto &user : function.body.values) {
    if (std::ranges::find(user.defaultArguments, value->id) ==
        user.defaultArguments.end())
      continue;
    const auto *token = anchor(user);
    if (!token || (result && result != token))
      return nullptr;
    result = token;
    defaultArgument = true;
  }
  return defaultArgument ? result : anchor(*value);
}

} // namespace

void ApplicationRecords::save(
    const FrontendResult &built, const LlvmBaseDefinitions &definitions,
    const std::vector<Diagnostic> &warnings,
    const std::vector<std::string> &objects,
    const std::vector<std::string> &testCases,
    const std::optional<std::string> &writtenEntry) const {
  if (file_.empty())
    return;
  const auto &graph = built.sourceGraph;
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!entry || !std::ranges::all_of(warnings, isRecordable) ||
      (testSuite_ && !writtenEntry))
    return;
  std::map<std::string, std::size_t> lastUnboundLines;
  std::map<std::string, std::set<std::pair<std::size_t, std::size_t>>>
      sourceObservers;
  for (const auto address : enumerateMirBodyAddresses(built.mir)) {
    const auto *body = findMirBody(built.mir, address);
    if (!body)
      continue;
    const HirFunctionInstance *function =
        address.kind == MirBodyKind::Function
            ? &built.hir.functionInstances().at(address.owner - 1)
            : nullptr;
    for (const auto &block : body->blocks)
      for (const auto &instruction : block.instructions)
        if (const auto &at = instruction.sourceLocation) {
          const auto *token =
              function ? sourceObserver(*function, instruction, *at, built)
                       : nullptr;
          if (token) {
            // Moving a written call changes its line. Its file and function
            // stay put, and zero is the backend's unavailable column.
            switch (instruction.intrinsic) {
            case IntrinsicKind::SourceLine:
              sourceObservers[at->file].emplace(
                  token->callPosition, function->source->name().position);
              continue;
            case IntrinsicKind::SourceFileName:
            case IntrinsicKind::SourceFunctionName:
              continue;
            case IntrinsicKind::SourceColumn:
              if (at->column == 0)
                continue;
              break;
            default:
              break;
            }
          }
          auto &last = lastUnboundLines[at->file];
          last = std::max<std::size_t>(last, at->line);
        }
  }
  const auto ids = persistentInstanceIdentities(built.semantics, built.hir);
  const auto recorded = applicationBodies(built.semantics, graph, built.hir,
                                          built.mir, nullptr, &ids);
  // A complete program without a separate diagnostic HIR uses the same
  // inventory for executable admission and diagnostic borrow checking.
  std::optional<ApplicationInventory> completeInventory;
  if (!built.hadSeparateDiagnosticHir && !recorded.inventory)
    completeInventory =
        applicationInventory(built.semantics, graph, built.hir, built.mir, ids);
  const auto &inventory =
      recorded.inventory ? recorded.inventory : completeInventory;
  auto indirect = indirectTargets(graph, built.hir, built.mir, ids);
  if (indirect)
    for (auto &[owner, facts] : indirect->lambdaOwners)
      facts = ownedLambdaFacts(indirect->ownedLambdas[owner], recorded);
  // The diagnostic program verifies every application function, including
  // formations trimmed from the executable prefix. Such formations need a
  // separate receipt with guarded owners and a zero-storage closure.
  const DiagnosticPointerReceipt *diagnostic = nullptr;
  if (built.omittedPointerFormations && indirect && built.diagnosticPointers) {
    const auto &receipt = *built.diagnosticPointers;
    const auto retainedOwnerProved = [&](const std::string &id) {
      if (!indirect->addressTakenLambdas.contains(id))
        return false;
      const auto lambda = std::ranges::find(ids.lambdas, id);
      if (lambda == ids.lambdas.end() ||
          std::ranges::find(std::next(lambda), ids.lambdas.end(), id) !=
              ids.lambdas.end())
        return false;
      const auto index =
          static_cast<HirLambdaId>(lambda - ids.lambdas.begin() + 1);
      std::size_t owners = 0;
      for (const auto &[owner, lambdas] : indirect->ownedLambdas) {
        if (std::ranges::find(lambdas, index) == lambdas.end())
          continue;
        const auto facts = indirect->lambdaOwners.find(owner);
        if (facts == indirect->lambdaOwners.end() || facts->second.empty())
          return false;
        ++owners;
      }
      return owners == 1;
    };
    if (receipt.storageFreeClosure && !receipt.lambdas.empty() &&
        std::ranges::includes(indirect->pointerFunctions, receipt.functions) &&
        std::ranges::includes(receipt.lambdas, indirect->addressTakenLambdas) &&
        std::ranges::all_of(receipt.lambdas, [&](const auto &id) {
          const BodyName key{unsigned(MirBodyKind::Lambda), id};
          return receipt.storageFreeClosure->contains(key) &&
                 (receipt.applicationOwners.contains(key)
                      ? retainedOwnerProved(id)
                      : receipt.indirect.pointerLambdas.contains(id));
        }))
      diagnostic = &receipt;
  }
  if (built.omittedPointerFormations && !diagnostic)
    indirect.reset();
  const auto &functions = recorded.functions;
  std::map<const FunctionDecl *, const HirFunctionInstance *> bound;
  for (const auto &row : built.hir.functionInstances())
    if (const auto found = functions.find(row.id);
        row.source && found != functions.end() &&
        !found->second.contract.empty() && found->second.mayRaiseDefinedFailure)
      bound.emplace(row.source, &row);
  // If a native definition lacks comparable facts, replacement() would
  // always require its callers (or a full build for the program entry).
  std::map<const FunctionDecl *, Recheck> unrecorded;
  for (const auto &row : built.hir.functionInstances())
    if (row.source && !functions.contains(row.id) &&
        definitions.bodies.contains({MirBodyKind::Function, row.id}))
      unrecorded[row.source] = row.entryKind == ProgramEntryKind::None
                                   ? Recheck::Callers
                                   : Recheck::Program;
  std::map<std::string, std::vector<Body>> bodies;
  functionsIn(
      built.program.declarations(), false,
      [&](const FunctionDecl &function, bool generic) {
        const auto *info = built.semantics.findFunction(function);
        if (!info || generic || function.isConstexpr() || function.isMacro() ||
            function.isProceduralMacro() || function.name().generated ||
            info->definition || info->bodyDeclaration() != &function ||
            !built.semantics.hasAnalyzedFunctionBody(function))
          return;
        auto checked = compiled_module::checkedFunction(*info);
        if (!checked)
          return;
        if (const auto row = bound.find(&function); row != bound.end())
          checked->nativeEntry =
              compiled_module::checkedFunctionSuffices(*info, *row->second);
        bodies[function.body()->extent()->source].push_back(
            {.name = function.name().position,
             .checked = std::move(*checked),
             .recheck = unrecorded.contains(&function)
                            ? unrecorded.at(&function)
                            : Recheck::Compare});
      });
  auto calls = directCalls(built, *entry);
  std::map<std::string, SourceText> parsed;
  // save() receives the full producer, never the partial edited MIR. Missing
  // evidence stays absent; a present empty inventory has its own encoding.
  const auto [linkInventory, linkRows] =
      regionLinkRecordsForUnit(built, applicationScope);
  Writer out;
  out.text(schema);
  out.text(producer_);
  out.text(renderMacroHostInputs(observedMacroInputs(graph)));
  out.number(testCases.size());
  for (const auto &name : testCases)
    out.text(name);
  const auto opaque = opaqueCallees(built.hir);
  out.number(opaque.size());
  for (const auto &name : opaque)
    out.text(name);
  out.number(graph.sourceUnits().size());
  for (const auto &unit : graph.sourceUnits()) {
    const auto path = unit.path.string();
    const auto *source = built.failureMetadata.findSource(unit.id);
    out.text(path);
    const auto *written =
        unit.id == entry->id && writtenEntry ? &*writtenEntry : nullptr;
    out.number(written ? sourceTextDigest(*written) : unit.sourceDigest);
    const auto *text = written ? written : built.sources.find(path);
    out.text(linkInventory && text ? linkSourceIdentity(unit, *text) : "");
    out.text(embeddedIn(unit));
    out.text(source ? source->logicalName : "");
    out.number(lastUnboundLines[path]);
    const auto &observers = sourceObservers[path];
    out.number(observers.size());
    for (const auto &[token, observer] : observers) {
      out.number(token);
      out.number(observer);
    }
    const bool own = text && unit.role == SourceUnitRole::Application &&
                     unit.packageIdentity == entry->packageIdentity;
    out.text(own ? *text : "");
    out.number(own ? unit.proceduralSourceGroups.size() : 0);
    if (own)
      for (const auto offset : unit.proceduralSourceGroups)
        out.number(offset);
    auto &found = bodies[path];
    if (!own)
      found.clear();
    out.number(found.size());
    for (const auto &body : found) {
      out.number(body.name);
      out.number(body.checked.requiresCThreadRuntime);
      // Retired ownerless text parameters (L-OWN-02 phase 4): none.
      out.number(0);
      out.text(body.checked.borrowContract);
      out.number(body.checked.nativeEntry);
      out.number(static_cast<unsigned>(body.recheck));
    }
    const auto parsedUnit =
        own ? readSource(*text, path, unit.proceduralSourceGroups)
            : std::nullopt;
    out.number(parsedUnit.has_value());
    if (parsedUnit)
      parsed.emplace(path, *parsedUnit);
    if (parsedUnit) {
      std::map<std::string, std::vector<FunctionUse>> uses;
      const auto &sites = calls[path];
      for (const auto &token : parsedUnit->tokens) {
        if (token.kind != TokenKind::IDENTIFIER ||
            token.position < parsedUnit->moduleEnd)
          continue;
        const auto target = sites.find(token.position);
        uses[token.lexeme].push_back({token.position, target == sites.end()
                                                          ? SourceName{}
                                                          : target->second});
      }
      out.number(uses.size());
      for (const auto &[name, rows] : uses) {
        out.text(name);
        out.number(rows.size());
        for (const auto &row : rows) {
          out.number(row.position);
          out.text(row.target.first);
          if (!row.target.first.empty())
            out.number(row.target.second);
        }
      }
    }
  }
  const auto name = [&](MirBodyKind kind, std::size_t owner) -> std::string {
    const auto *rows = kind == MirBodyKind::Function      ? &ids.functions
                       : kind == MirBodyKind::Constructor ? &ids.constructors
                       : kind == MirBodyKind::Destructor  ? &ids.destructors
                       : kind == MirBodyKind::Lambda      ? &ids.lambdas
                       : kind == MirBodyKind::FieldInitializers ||
                               kind == MirBodyKind::StaticFieldInitializers
                           ? &ids.classes
                           : nullptr;
    return rows && owner && owner <= rows->size() ? (*rows)[owner - 1]
                                                  : std::string();
  };
  std::vector<std::pair<std::string, const ApplicationFunction *>> rows;
  std::map<BodyName, Defined> named;
  for (const auto &[address, symbol] : definitions.bodies) {
    auto identity = name(address.first, address.second);
    if (identity.empty())
      continue;
    Defined row{.symbol = symbol,
                .raises = raises(built.mir, address.first, address.second)};
    const auto from = [&](const auto &instances) {
      if (const auto *source = instances[address.second - 1].source)
        row.source = {source->name().source.text(), source->name().position};
    };
    const auto established = [&](const auto &facts) {
      if (const auto found = facts.find(address.second); found != facts.end())
        row.facts = found->second;
    };
    if (address.first == MirBodyKind::Function) {
      const auto &function = built.hir.functionInstances()[address.second - 1];
      row.testSelector = generatedTestSelector(function.source);
      if (!row.testSelector)
        from(built.hir.functionInstances());
      if (const auto found = functions.find(address.second);
          found != functions.end())
        rows.emplace_back(identity, &found->second);
    } else if (address.first == MirBodyKind::Constructor) {
      from(built.hir.constructorInstances());
      established(recorded.constructors);
    } else if (address.first == MirBodyKind::Destructor) {
      from(built.hir.destructorInstances());
      established(recorded.destructors);
    }
    named.emplace(BodyName(unsigned(address.first), std::move(identity)),
                  std::move(row));
  }
  // A dependency adapter may reach application code through a generic
  // instance. Reuse only with a proof for the entire invocation closure,
  // including cleanup. Its replacement bodies are checked again below.
  std::set<BodyName> closure;
  if (!built.omittedPointerFormations && indirect &&
      !indirect->addressTakenLambdas.empty() &&
      std::ranges::includes(indirect->pointerLambdas,
                            indirect->addressTakenLambdas)) {
    for (const auto &[kind, owner] : recorded.storageFreePointerClosure) {
      BodyName key(unsigned(kind), name(kind, owner));
      if (key.second.empty() || !closure.insert(key).second) {
        closure.clear();
        break;
      }
    }
  }
  out.number(closure.size());
  for (const auto &[kind, identity] : closure) {
    out.number(kind);
    out.text(identity);
  }
  out.number(named.size());
  for (const auto &[body, row] : named) {
    out.number(body.first);
    out.text(body.second);
    out.text(row.symbol);
    out.number(row.raises);
    out.text(row.source.first);
    out.number(row.source.second);
    out.number(row.testSelector.has_value());
    if (row.testSelector)
      out.text(*row.testSelector);
    out.text(row.facts);
  }
  out.number(rows.size());
  for (const auto &[identity, row] : rows) {
    out.text(identity);
    out.text(row->facts);
    out.text(row->contract);
    out.number(row->mayRaiseDefinedFailure);
    out.number(row->storage.size());
    for (const auto &[symbol, write] : row->storage) {
      out.text(symbol);
      out.number(write);
    }
    out.text(row->retention);
    out.text(encodeRegionRelations(row->relations));
  }
  auto data = programData(
      built, ids, [&](const std::string &path, std::size_t position) {
        const auto found = parsed.find(path);
        return found == parsed.end() ? std::string()
                                     : signatureAt(found->second, position);
      });
  data.describe(definitions.storage, ids);
  out.number(data.storage.size());
  for (const auto &datum : data.storage) {
    out.text(datum.file);
    out.text(datum.function);
    out.text(datum.name);
    out.text(datum.facts);
    out.number(datum.symbol);
  }
  out.text(data.initializers);
  out.number(data.dispatch.size());
  for (const auto &[type, table] : data.dispatch) {
    out.text(type);
    out.text(table);
  }
  out.number(definitions.state.size());
  for (const auto &symbol : definitions.state)
    out.text(symbol);
  std::map<std::string, bool> polymorphic;
  for (const auto &row : built.mir.classInstances())
    if (row.polymorphic && !ids.classes[row.id - 1].empty())
      polymorphic.emplace(ids.classes[row.id - 1],
                          definitions.owned.contains(row.id));
  out.number(polymorphic.size());
  for (const auto &[identity, owned] : polymorphic) {
    out.text(identity);
    out.number(owned);
  }
  out.number(inventory.has_value());
  if (inventory) {
    out.number(inventory->pointerTargets.size());
    for (const auto &target : inventory->pointerTargets)
      out.text(target);
    out.number(inventory->implementations.size());
    for (const auto &[view, entries] : inventory->implementations) {
      out.text(view);
      out.number(entries.size());
      for (const auto &[type, empty] : entries) {
        out.text(type);
        out.number(empty);
      }
    }
  }
  // The full executable inventory is also the checked diagnostic inventory
  // when there was no separate diagnostic HIR.
  const auto &diagnosticInventory =
      built.hadSeparateDiagnosticHir ? built.diagnosticInventory : inventory;
  out.number(built.hadSeparateDiagnosticHir);
  out.number(diagnosticInventory.has_value());
  if (diagnosticInventory) {
    out.number(diagnosticInventory->pointerTargets.size());
    for (const auto &target : diagnosticInventory->pointerTargets)
      out.text(target);
    out.number(diagnosticInventory->implementations.size());
    for (const auto &[view, entries] : diagnosticInventory->implementations) {
      out.text(view);
      out.number(entries.size());
      for (const auto &[type, empty] : entries) {
        out.text(type);
        out.number(empty);
      }
    }
  }
  const ApplicationDemandGraph *demandGraph =
      built.applicationDemands && built.applicationDemands->complete &&
              validApplicationDemandGraph(*built.applicationDemands)
          ? &*built.applicationDemands
          : nullptr;
  out.number(demandGraph ? 1 : built.applicationDemandsTooLarge ? 2 : 0);
  if (demandGraph) {
    // Thousands of declarations share each source path.
    std::map<std::string_view, std::size_t> paths;
    for (const auto &root : demandGraph->roots)
      if (root.source)
        paths.emplace(root.source->source, 0);
    out.number(paths.size());
    std::size_t nextPath = 0;
    for (auto &[path, index] : paths) {
      out.text(path);
      index = nextPath++;
    }
    out.number(demandGraph->roots.size());
    for (const auto &root : demandGraph->roots) {
      out.number(static_cast<unsigned>(root.kind));
      out.number(static_cast<unsigned>(root.phase));
      out.number(root.source.has_value());
      if (root.source) {
        out.number(paths.at(root.source->source));
        out.number(root.source->start);
        out.number(root.source->end);
        out.number(static_cast<std::uint64_t>(root.source->line));
      }
    }
    out.number(demandGraph->nodes.size());
    for (const auto &node : demandGraph->nodes) {
      out.number(static_cast<unsigned>(node.kind));
      out.text(node.identity);
      out.number((node.unresolvedOwner ? 1U : 0U) | (node.fixedBody ? 2U : 0U));
      out.text(node.shape);
    }
    out.number(demandGraph->edges.size());
    for (const auto &edge : demandGraph->edges) {
      out.compact(edge.from);
      out.compact(edge.to);
      out.compact(static_cast<unsigned>(edge.phase));
    }
  }
  out.number(indirect.has_value());
  if (indirect) {
    for (const auto *names :
         {&indirect->pointerFunctions, &indirect->adapterFunctions,
          &indirect->pointerLambdas, &indirect->addressTakenLambdas}) {
      out.number(names->size());
      for (const auto &name : *names)
        out.text(name);
    }
    const auto effects = adapterStorage(*indirect, ids, recorded);
    out.number(effects.size());
    for (const auto &[name, facts] : effects) {
      out.text(name);
      out.text(facts);
    }
    out.number(indirect->lambdaOwners.size());
    for (const auto &[owner, facts] : indirect->lambdaOwners) {
      out.text(owner);
      out.text(facts);
    }
  }
  out.number(diagnostic != nullptr);
  if (diagnostic) {
    const auto body = [&](const BodyName &name) {
      out.number(name.first);
      out.text(name.second);
    };
    for (const auto *names : {&diagnostic->functions, &diagnostic->lambdas,
                              &diagnostic->indirect.adapterFunctions,
                              &diagnostic->indirect.pointerLambdas}) {
      out.number(names->size());
      for (const auto &name : *names)
        out.text(name);
    }
    for (const auto *formations :
         {&diagnostic->formations, &diagnostic->adapterFormations}) {
      out.number(formations->size());
      for (const auto &[target, formers] : *formations) {
        body(target);
        out.number(formers.size());
        for (const auto &former : formers)
          body(former);
      }
    }
    out.number(diagnostic->storageFreeClosure->size());
    for (const auto &name : *diagnostic->storageFreeClosure)
      body(name);
    out.number(diagnostic->applicationOwners.size());
    for (const auto &[name, owner] : diagnostic->applicationOwners) {
      body(name);
      out.text(owner.first);
      out.number(owner.second);
    }
  }
  out.number(built.mir.requiresCThreadRuntime());
  out.number(definitions.runsTasks);
  const auto &failures = built.failureMetadata;
  const auto raw = [](const auto &bytes) {
    return std::string_view(reinterpret_cast<const char *>(bytes.data()),
                            bytes.size());
  };
  out.text(raw(failures.artifactIdentity().bytes));
  out.text(raw(failures.descriptorBytes()));
  out.number(failures.sites().size());
  for (const auto &site : failures.sites()) {
    out.number(site.id);
    out.text(site.logicalSource);
    out.text(site.packageSource);
    out.number(static_cast<std::uint64_t>(site.line));
    out.number(site.start);
    out.number(site.end);
    out.number(site.outcomes.size());
    for (const auto outcome : site.outcomes) {
      out.number(static_cast<std::uint64_t>(outcome.code));
      out.number(static_cast<std::uint64_t>(outcome.detail));
    }
  }
  out.number(warnings.size());
  for (const auto &row : warnings) {
    const auto text = [&](const std::string &value) { out.text(value); };
    const auto number = [&](auto value) {
      out.number(static_cast<std::uint64_t>(value));
    };
    eachPart(
        row,
        [&](const SourceSpan &span) {
          text(span.source);
          number(span.start);
          number(span.end);
          number(span.line);
        },
        text, number, [&](const auto &rows) { number(rows.size()); });
  }
  out.number(objects.size());
  for (const auto &object : objects)
    out.text(object);
  out.text(encodeRegionLinkRecords(linkInventory, linkRows));
  std::error_code error;
  std::filesystem::create_directories(file_.parent_path(), error);
  const auto staged = stagedArtifactPath(file_);
  const auto record = out.bytes + digest(out.bytes);
  if (writeArtifact(staged, record) == ArtifactWriteStatus::Success) {
    ProjectRecords::wrote(record);
    std::filesystem::rename(staged, file_, error);
  }
}

bool ApplicationRecords::read() {
  std::ifstream input(file_, std::ios::binary);
  if (!input)
    return false;
  const std::string contents{std::istreambuf_iterator<char>(input), {}};
  ProjectRecords::read(contents);
  const auto size =
      contents.size() - std::min(contents.size(), digest({}).size());
  const auto body = std::string_view(contents).substr(0, size);
  if (contents.substr(size) != digest(body))
    throw std::invalid_argument("damaged application record");
  Reader in(body);
  if (in.text() != schema || in.text() != producer_)
    return miss("a dependency or the configuration changed");
  auto observed = parseMacroHostInputs(in.text());
  if (!observed)
    return miss("the last build is damaged");
  if (!std::ranges::equal(*observed, currentMacroInputs_))
    return miss("a procedural macro file input changed");
  macroInputs_ = std::move(*observed);
  for (auto count = in.number(); count != 0; --count)
    testCases_.push_back(in.text());
  for (auto count = in.number(); count != 0; --count)
    opaqueCallees_.insert(in.text());
  units_.resize(in.number());
  for (auto &unit : units_) {
    unit.path = in.text();
    unit.digest = in.number();
    unit.regionLinkSourceDigest = in.boundedText(64);
    if (!unit.regionLinkSourceDigest.empty() &&
        (unit.regionLinkSourceDigest.size() != 64 ||
         !std::ranges::all_of(unit.regionLinkSourceDigest, [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         })))
      return miss("invalid application link source identity");
    unit.embedded = in.text();
    unit.logicalName = in.text();
    unit.lastUnboundSourceLine = in.number();
    for (auto count = in.number(); count != 0; --count) {
      const auto token = in.number();
      unit.sourceObservers.emplace_back(token, in.number());
    }
    unit.text = in.text();
    const auto selectedCount = in.number();
    if (selectedCount > unit.text.size() || selectedCount > 250'000)
      throw std::invalid_argument("oversized procedural source group record");
    unit.proceduralSourceGroups.reserve(
        static_cast<std::size_t>(selectedCount));
    for (std::uint64_t i = 0; i < selectedCount; ++i) {
      const auto offset = in.number();
      if (offset >= unit.text.size() || unit.text[offset] != '{' ||
          (!unit.proceduralSourceGroups.empty() &&
           offset <= unit.proceduralSourceGroups.back()))
        throw std::invalid_argument("invalid procedural source group record");
      unit.proceduralSourceGroups.push_back(static_cast<std::size_t>(offset));
    }
    unit.bodies.resize(in.number());
    for (auto &body : unit.bodies) {
      body.name = in.number();
      auto &checked = body.checked;
      checked.requiresCThreadRuntime = in.number() != 0;
      // Retired ownerless text parameters, read and discarded.
      for (auto retired = in.number(); retired != 0; --retired)
        (void)in.number();
      checked.borrowContract = in.text();
      checked.nativeEntry = in.number() != 0;
      const auto value = in.number();
      if (value > static_cast<unsigned>(Recheck::Program))
        return miss("the last build is damaged");
      body.recheck = static_cast<Recheck>(value);
    }
    unit.indexedUses = in.number() != 0;
    if (unit.indexedUses)
      for (auto count = in.number(); count != 0; --count) {
        auto &rows = unit.functionUses[in.text()];
        for (auto uses = in.number(); uses != 0; --uses) {
          const auto position = in.number();
          auto path = in.text();
          const auto target = path.empty() ? 0 : in.number();
          rows.push_back({position, {std::move(path), target}});
        }
      }
  }
  for (auto count = in.number(); count != 0; --count) {
    const auto kind = static_cast<unsigned>(in.number());
    if (!pointerClosure_.emplace(kind, in.text()).second)
      return miss("duplicate callback dependency");
  }
  for (auto count = in.number(); count != 0; --count) {
    const auto kind = static_cast<unsigned>(in.number());
    auto &row = bodies_[BodyName(kind, in.text())];
    row.symbol = in.text();
    row.raises = in.number() != 0;
    row.source.first = in.text();
    row.source.second = in.number();
    if (in.number())
      row.testSelector = in.text();
    row.facts = in.text();
  }
  for (auto count = in.number(); count != 0; --count) {
    const auto identity = in.text();
    Function row;
    row.facts = in.text();
    row.contract = in.text();
    row.mayRaiseDefinedFailure = in.number() != 0;
    for (auto uses = in.number(); uses != 0; --uses) {
      const auto symbol = in.text();
      row.storage.emplace(symbol, in.number() != 0);
    }
    row.retention = in.text();
    row.relations = decodeRegionRelations(in.text());
    row.symbol = bodies_.at({unsigned(MirBodyKind::Function), identity}).symbol;
    functions_.emplace(identity, std::move(row));
  }
  data_.storage.resize(in.number());
  for (auto &datum : data_.storage) {
    datum.file = in.text();
    datum.function = in.text();
    datum.name = in.text();
    datum.facts = in.text();
    datum.symbol = in.number();
  }
  data_.initializers = in.text();
  for (auto count = in.number(); count != 0; --count) {
    const auto type = in.text();
    data_.dispatch.emplace(type, in.text());
  }
  for (auto count = in.number(); count != 0; --count)
    base_.state.insert(in.text());
  for (auto count = in.number(); count != 0; --count) {
    const auto identity = in.text();
    polymorphic_.emplace(identity, in.number() != 0);
  }
  if (in.number()) {
    inventory_.emplace();
    for (auto count = in.number(); count != 0; --count)
      inventory_->pointerTargets.insert(in.text());
    for (auto count = in.number(); count != 0; --count) {
      auto &entries = inventory_->implementations[in.text()];
      for (auto size = in.number(); size != 0; --size) {
        const auto type = in.text();
        entries.emplace(type, in.number() != 0);
      }
    }
  }
  const auto diagnosticSuffixPresent = in.number();
  if (diagnosticSuffixPresent > 1)
    throw std::invalid_argument("invalid diagnostic suffix marker");
  diagnosticSuffixPresent_ = diagnosticSuffixPresent != 0;
  if (in.number()) {
    diagnosticInventory_.emplace();
    for (auto count = in.number(); count != 0; --count)
      diagnosticInventory_->pointerTargets.insert(in.text());
    for (auto count = in.number(); count != 0; --count) {
      auto &entries = diagnosticInventory_->implementations[in.text()];
      for (auto size = in.number(); size != 0; --size) {
        const auto type = in.text();
        entries.emplace(type, in.number() != 0);
      }
    }
  }
  const auto demandGraphPresent = in.number();
  if (demandGraphPresent > 2)
    throw std::invalid_argument("invalid application demand graph marker");
  demandGraphTooLarge_ = demandGraphPresent == 2;
  if (demandGraphPresent == 1) {
    using Graph = ApplicationDemandGraph;
    auto &graph = demandGraph_.emplace();
    graph.complete = true; // Only complete producer graphs are serialized.
    std::size_t rows = 0;
    std::size_t stringBytes = 0;
    const auto count = [&] {
      const auto value = in.number();
      if (value > Graph::maxRows - rows)
        throw std::invalid_argument("oversized application demand graph");
      rows += static_cast<std::size_t>(value);
      return static_cast<std::size_t>(value);
    };
    const auto text = [&](std::size_t limit) {
      auto value = in.boundedText(limit);
      if (value.size() > Graph::maxStringBytes - stringBytes)
        throw std::invalid_argument("oversized application demand strings");
      stringBytes += value.size();
      return value;
    };
    const auto within = [](std::uint64_t value, std::uint64_t limit) {
      if (value > limit)
        throw std::invalid_argument("invalid application demand field");
      return value;
    };
    const auto small = [&](std::uint64_t limit) {
      return within(in.number(), limit);
    };
    std::vector<std::string> paths;
    for (auto left = small(Graph::maxRows); left != 0; --left)
      paths.push_back(text(Graph::maxSourcePathBytes));
    const auto roots = count();
    graph.roots.reserve(roots);
    for (std::size_t i = 0; i < roots; ++i) {
      HirDemandTrace::Root root{
          static_cast<HirDemandTrace::Root::Kind>(small(static_cast<unsigned>(
              HirDemandTrace::Root::Kind::EditedDeclaration))),
          std::nullopt,
          static_cast<HirDemandTrace::Phase>(
              small(static_cast<unsigned>(HirDemandTrace::Phase::Diagnostic)))};
      if (small(1)) {
        const auto path = in.number();
        if (path >= paths.size())
          throw std::invalid_argument("invalid application demand path");
        const auto start = in.number();
        const auto end = in.number();
        const auto line = small(std::numeric_limits<int>::max());
        root.source =
            SourceSpan{paths[path], start, end, static_cast<int>(line)};
      }
      graph.roots.push_back(std::move(root));
    }
    const auto nodes = count();
    graph.nodes.reserve(nodes);
    for (std::size_t i = 0; i < nodes; ++i) {
      const auto kind = static_cast<HirDemandTrace::Kind>(
          small(static_cast<unsigned>(HirDemandTrace::Kind::Enum)));
      auto identity = text(Graph::maxIdentityBytes);
      const auto owner = small(3);
      auto shape = text(Graph::maxIdentityBytes);
      graph.nodes.push_back({.kind = kind,
                             .identity = std::move(identity),
                             .unresolvedOwner = (owner & 1) != 0,
                             .shape = std::move(shape),
                             .fixedBody = (owner & 2) != 0});
    }
    const auto edges = count();
    graph.edges.reserve(edges);
    for (std::size_t i = 0; i < edges; ++i) {
      const auto from = within(in.compact(), Graph::maxRows);
      const auto to = within(in.compact(), Graph::maxRows);
      const auto phase = static_cast<HirDemandTrace::Phase>(
          within(in.compact(),
                 static_cast<unsigned>(HirDemandTrace::Phase::Diagnostic)));
      graph.edges.push_back({static_cast<Graph::Index>(from),
                             static_cast<Graph::Index>(to), phase});
    }
    if (!validApplicationDemandGraph(graph))
      return miss("invalid application demand graph");
  }
  if (in.number()) {
    indirect_.emplace();
    for (auto *names :
         {&indirect_->pointerFunctions, &indirect_->adapterFunctions,
          &indirect_->pointerLambdas, &indirect_->addressTakenLambdas})
      for (auto count = in.number(); count != 0; --count)
        names->insert(in.text());
    for (auto count = in.number(); count != 0; --count) {
      const auto name = in.text();
      adapterStorage_.emplace(name, in.text());
    }
    for (auto count = in.number(); count != 0; --count) {
      auto owner = in.text();
      indirect_->lambdaOwners.emplace(std::move(owner), in.text());
    }
  }
  if (in.number()) {
    auto &diagnostic = diagnosticPointers_.emplace();
    const auto body = [&]() -> BodyName {
      const auto kind = in.number();
      auto name = in.text();
      if (kind > std::numeric_limits<unsigned>::max() || name.empty())
        throw std::invalid_argument("invalid diagnostic callback body");
      return {static_cast<unsigned>(kind), std::move(name)};
    };
    for (auto *names : {&diagnostic.functions, &diagnostic.lambdas,
                        &diagnostic.indirect.adapterFunctions,
                        &diagnostic.indirect.pointerLambdas})
      for (auto count = in.number(); count; --count)
        if (!names->insert(in.text()).second)
          return miss("duplicate diagnostic callback target");
    for (auto *formations :
         {&diagnostic.formations, &diagnostic.adapterFormations})
      for (auto count = in.number(); count; --count) {
        auto [it, inserted] = formations->try_emplace(body());
        if (!inserted)
          return miss("duplicate diagnostic callback target formations");
        for (auto size = in.number(); size; --size)
          if (!it->second.insert(body()).second)
            return miss("duplicate diagnostic callback formation");
      }
    auto &closure = diagnostic.storageFreeClosure.emplace();
    for (auto count = in.number(); count; --count)
      if (!closure.insert(body()).second)
        return miss("duplicate diagnostic callback dependency");
    for (auto count = in.number(); count; --count) {
      auto name = body();
      auto path = in.text();
      const auto position = in.number();
      if (!diagnostic.applicationOwners
               .emplace(std::move(name), SourceName(std::move(path), position))
               .second)
        return miss("duplicate diagnostic callback owner");
    }
    if (diagnostic.lambdas.empty() ||
        !std::ranges::all_of(diagnostic.lambdas, [&](const auto &id) {
          return closure.contains({unsigned(MirBodyKind::Lambda), id});
        }))
      return miss("incomplete diagnostic callback closure");
  }
  startsThreads_ = in.number() != 0;
  runsTasks_ = in.number() != 0;
  const auto identity = in.text();
  if (identity.size() != failures_.identity.bytes.size())
    return false;
  std::ranges::copy(identity, failures_.identity.bytes.begin());
  const auto canonical = in.text();
  failures_.canonical.assign(canonical.begin(), canonical.end());
  failures_.sites.resize(in.number());
  for (auto &site : failures_.sites) {
    site.id = static_cast<FailureSiteId>(in.number());
    site.logicalSource = in.text();
    site.packageSource = in.text();
    site.line = static_cast<int>(in.number());
    site.start = in.number();
    site.end = in.number();
    site.outcomes.resize(in.number());
    for (auto &outcome : site.outcomes) {
      outcome.code = static_cast<DefinedFailureCode>(in.number());
      outcome.detail = static_cast<DefinedFailureDetail>(in.number());
    }
  }
  warnings_.resize(in.number());
  for (auto &row : warnings_) {
    row.severity = DiagnosticSeverity::Warning;
    const auto text = [&](std::string &value) { value = in.text(); };
    const auto number = [&](auto &value) {
      value =
          static_cast<std::remove_reference_t<decltype(value)>>(in.number());
    };
    eachPart(
        row,
        [&](SourceSpan &span) {
          text(span.source);
          number(span.start);
          number(span.end);
          number(span.line);
        },
        text, number, [&](auto &rows) { rows.resize(in.number()); });
  }
  objects_.resize(in.number());
  for (auto &object : objects_)
    object = in.text();
  auto [linkInventory, linkRows] =
      decodeRegionLinkRecords(in.boundedText(regionLinkRecordsLimit));
  if (!in.done())
    return false;
  regionLinkInventory_ = std::move(linkInventory);
  regionLinkRows_ = std::move(linkRows);
  return true;
}

const SourceText *ApplicationRecords::read(const std::string &path) {
  const auto [row, inserted] = read_.try_emplace(path);
  if (inserted)
    if (const auto *text = sources_->find(path))
      if (const auto groups = currentSourceGroups_.find(path);
          groups != currentSourceGroups_.end())
        row->second = readSource(*text, path, groups->second);
  return row->second ? &*row->second : nullptr;
}

// A function must be compiled again.
bool ApplicationRecords::edit(const std::string &path,
                              const SourceFunction &function) {
  if (function.macro || ((function.constructor || function.destructor) &&
                         (function.generic || function.constant)))
    return miss("a macro or a generic constructor changed");
  if (!edited_.emplace(path, function.position).second)
    return true;
  pending_.emplace_back(path, function.position);
  // What an object's constructor stores can depend on what a getter returns.
  if (function.method)
    for (const auto &unit : units_)
      if (!unit.text.empty() &&
          contains(*sources_->find(unit.path), function.name))
        if (const auto *source = read(unit.path);
            !source ||
            std::ranges::any_of(
                source->functions, [&](const auto &constructor) {
                  return constructor.initializerUses.contains(function.name);
                }))
          return miss("a constructor's initializer uses an edited function");
  return (!function.generic && !function.constant) || affect(function);
}

// Whatever uses a function must be compiled again.
bool ApplicationRecords::affect(const SourceFunction &function,
                                const std::string &path) {
  const auto &name = function.name;
  if (affected_.contains(name))
    return true;
  if (function.constructor || function.destructor || function.macro ||
      function.unnamed || implicitlyNamed(name))
    return miss("functions that use an edited function cannot be found");
  if (opaqueCallees_.contains(name))
    return miss("a generated or implicit call uses an edited function");
  const bool exact = !path.empty() && !function.method && !redeclared_;
  if (exact) {
    if (!propagated_.emplace(path, function.position).second)
      return true;
  } else {
    affected_.insert(name);
  }
  for (const auto &unit : units_) {
    const auto *text = sources_->find(unit.path);
    if (!text)
      continue;
    if (unit.text.empty()) {
      // Only code that takes any type can use an application's method.
      if (function.method && contains(*text, name, true))
        return miss("a dependency may use '" + name + "'");
      continue;
    }
    const bool replay = unit.indexedUses && !changedUnits_.contains(unit.path);
    const auto recorded = unit.functionUses.find(name);
    if (replay ? recorded == unit.functionUses.end() : !contains(*text, name))
      continue;

    const auto use = [&](const SourceText &source, std::size_t position) {
      const auto next = std::ranges::upper_bound(source.functions, position, {},
                                                 &SourceFunction::start);
      const auto *user =
          next == source.functions.begin() ? nullptr : &*std::prev(next);
      if (user && position == user->position)
        return true;
      if (!user || position < user->body || position >= user->end)
        return miss("a declaration uses an edited function");
      if (position < user->block)
        return !user->initializerUses.contains(name) ||
               miss("a constructor's initializer uses an edited function");
      return edit(unit.path, *user);
    };
    if (!replay) {
      const auto *source = read(unit.path);
      if (!source)
        return miss("a file has errors");
      for (const auto &token : source->tokens)
        if (token.kind == TokenKind::IDENTIFIER && token.lexeme == name &&
            token.position >= source->moduleEnd &&
            !use(*source, token.position))
          return false;
      continue;
    }

    for (const auto &row : recorded->second) {
      const auto &[file, old] = row.target;
      if (exact && !file.empty()) {
        if (file != path)
          continue;
        const auto moved = kept_.find(file);
        if (moved != kept_.end()
                ? moved->second.contains(old) &&
                      moved->second.at(old) != function.position
                : !changedUnits_.contains(file) && old != function.position)
          continue;
      }
      const auto *source = read(unit.path);
      if (!source)
        return miss("a file has errors");
      if (!use(*source, row.position))
        return false;
    }
  }
  return true;
}

// A function is new, or gone.
bool ApplicationRecords::redeclare(const SourceFunction &function) {
  redeclared_ = true;
  if (function.constructor || function.destructor || function.dispatched ||
      function.foreign)
    return miss("a constructor, destructor, virtual function or C function was "
                "added, removed or redeclared");
  if (function.method)
    for (const auto &unit : units_)
      if (const auto *text = sources_->find(unit.path);
          text && unit.ordinary &&
          (text->find("method_list") != std::string::npos ||
           text->find("operator_list") != std::string::npos))
        return miss("a class that the program may inspect changed");
  return affect(function);
}

void ApplicationRecords::restore(const Unit &unit, const Body &body,
                                 std::size_t position) {
  const SourceName name(unit.path, position);
  checked_.emplace(name, body.checked);
  if (body.recheck != Recheck::Compare)
    unrecorded_.emplace(name, body.recheck);
}

bool ApplicationRecords::findEdits(const Unit &unit, const std::string &after) {
  const auto before =
      readSource(unit.text, unit.path, unit.proceduralSourceGroups);
  const auto *now = read(unit.path);
  if (!before || !now)
    return miss("a file has errors");
  auto change = compareSources(*before, unit.text, *now, after);
  if (!change)
    return miss("code outside functions changed");
  if (change->initializers)
    return miss("what a constructor initializes changed");
  if (testSuite_ && (!change->added.empty() || !change->removed.empty()))
    return miss("a declaration in the test suite changed");
  for (const auto &body : unit.bodies)
    if (const auto found = change->kept.find(body.name);
        found != change->kept.end())
      restore(unit, body, found->second);
  for (auto &row : change->moved) {
    row.logicalSource = unit.logicalName;
    // Code that asks for its line has it built in.
    if (row.lines != 0 &&
        unit.lastUnboundSourceLine > linesBefore(unit.text, row.start))
      return miss("code that reads its own line number moved");
    if (row.lines != 0)
      moved_.push_back(row);
  }
  for (const auto &[token, observer] : unit.sourceObservers) {
    const bool moved = std::ranges::any_of(change->moved, [&](const auto &row) {
      return row.lines != 0 && row.start <= token && token < row.end;
    });
    if (!moved)
      continue;
    const auto current = change->kept.find(observer);
    if (current == change->kept.end() || !now->find(current->second))
      return miss("a function that reads its own line number cannot be found");
    change->edited.push_back(current->second);
  }
  kept_[unit.path] = std::move(change->kept);
  remains_[unit.path] = std::move(change->moved);
  for (const auto position : change->edited)
    if (!edit(unit.path, *now->find(position)))
      return false;
  for (const auto &function : change->added)
    if (!redeclare(function) || !edit(unit.path, function))
      return false;
  for (const auto &function : change->removed) {
    removed_.emplace(unit.path, function.position);
    if (!redeclare(function))
      return false;
  }
  return true;
}

bool ApplicationRecords::load(const CompilationInputs &inputs) {
  regionLinkInputsCurrent_ = false;
  regionLinkInventory_.reset();
  regionLinkRows_.clear();
  if (file_.empty())
    return false;
  try {
    if (!inputs.sourceValid || !inputs.diagnostics.empty() || !read())
      return false;
  } catch (const std::exception &) {
    return miss("the last build is damaged");
  }
  const auto &units = inputs.sourceGraph.sourceUnits();
  if (units.size() != units_.size())
    return miss("the imported files changed");
  sources_ = &inputs.sources;
  bool linkSourcesCurrent = regionLinkInventory_.has_value();
  std::vector<std::pair<std::size_t, const std::string *>> changed;
  for (std::size_t i = 0; i < units.size(); ++i) {
    auto &unit = units_[i];
    if (units[i].path.string() != unit.path || unit.digest == 0)
      return miss("the imported files changed");
    unit.ordinary = !inputs.sourceGraph.isCompilerTrusted(units[i].id);
    if (!currentSourceGroups_
             .emplace(unit.path, units[i].proceduralSourceGroups)
             .second)
      return miss("the imported files changed");
    // A byte-identical unit can still select a different procedural input
    // grammar after a binding change in another unit. Never restore its old
    // functions under that different selection.
    if (!unit.text.empty() && units[i].sourceDigest == unit.digest &&
        unit.proceduralSourceGroups != units[i].proceduralSourceGroups)
      return miss("a procedural source input selection changed");
    if (embeddedIn(units[i]) != unit.embedded)
      return miss("an embedded file changed or moved");
    const auto *text = inputs.sources.find(unit.path);
    // The fast source digest is not provenance for link evidence. Compare
    // independently against the exact loaded bytes of every source unit,
    // including dependencies whose bodies are otherwise taken from records.
    if (linkSourcesCurrent &&
        (!text || unit.regionLinkSourceDigest.empty() ||
         linkSourceIdentity(units[i], *text) != unit.regionLinkSourceDigest))
      linkSourcesCurrent = false;
    if (units[i].sourceDigest == unit.digest &&
        (!testSuite_ || unit.text.empty() || (text && *text == unit.text))) {
      for (const auto &body : unit.bodies)
        restore(unit, body, body.name);
    } else if (unit.text.empty() || !text) {
      return miss("a dependency changed");
    } else {
      changedUnits_.insert(unit.path);
      changed.emplace_back(i, text);
    }
  }
  // Even a harmless source shift or missing dependency text withholds the
  // old complete inventory. Partial MIR cannot replace its coverage proof.
  if (!changed.empty() || !linkSourcesCurrent) {
    regionLinkInventory_.reset();
    regionLinkRows_.clear();
  }
  for (const auto &[i, text] : changed)
    if (!findEdits(units_[i], *text))
      return false;
  const auto loaded = [&](bool success) {
    regionLinkInputsCurrent_ = success && changed.empty() && linkSourcesCurrent;
    return success;
  };
  if (!edited_.empty())
    return loaded(expandPending());
  // Something must be compiled, if only to say where the source has moved.
  for (const auto &unit : units)
    if (const auto *source = unit.entry ? read(unit.path.string()) : nullptr)
      for (const auto &function : source->functions)
        if (function.name == "main" && !function.method)
          return loaded(edit(unit.path.string(), function) && expandPending());
  return miss("the program's entry cannot be found");
}

// Close over known misses before spending a frontend pass discovering each
// one. Never infer a hit here: the fresh comparison remains authoritative.
// On the last widening step, close the remaining caller graph in one
// worklist traversal. edit() queues each source body at most once.
bool ApplicationRecords::expandPending(bool closeCallers) {
  while (!pending_.empty()) {
    auto name = std::move(pending_.back());
    pending_.pop_back();
    const auto found = unrecorded_.find(name);
    if (found == unrecorded_.end() && !closeCallers)
      continue;
    if (found != unrecorded_.end() && found->second == Recheck::Program)
      return miss("the entry has no reusable facts");
    const auto &[path, position] = name;
    const auto *source = read(path);
    const auto *function = source ? source->find(position) : nullptr;
    if (!function)
      return miss("an edited function cannot be found");
    // Only the entry itself is a terminal caller. The final pass still
    // compares its recorded failure contract and every dispatch target.
    if (closeCallers && function->name == "main" && !function->method)
      continue;
    if (!affect(*function, path))
      return false;
  }
  return true;
}

std::shared_ptr<const CheckedPackageEntries>
ApplicationRecords::entries() const {
  auto result = std::make_shared<CheckedPackageEntries>();
  result->scope = applicationScope;
  result->application = true;
  if (regionLinkInputsCurrent_) {
    result->regionLinkInventory = regionLinkInventory_;
    result->regionLinkRows = regionLinkRows_;
  }
  result->edited = edited_;
  result->applicationRootsStable = !redeclared_ && removed_.empty();
  if (inventory_)
    result->implementations = inventory_->implementations;
  result->diagnosticInventoryKnown = diagnosticInventory_.has_value();
  result->diagnosticSuffixPresent = diagnosticSuffixPresent_;
  if (diagnosticInventory_)
    result->diagnosticImplementations = diagnosticInventory_->implementations;
  if (demandGraph_)
    result->applicationDemands =
        std::make_shared<const ApplicationDemandGraph>(*demandGraph_);
  if (indirect_) {
    result->pointerFunctions = indirect_->pointerFunctions;
    result->addressTakenLambdas = indirect_->addressTakenLambdas;
    result->pointerLambdasStorageFree =
        !pointerClosure_.empty() &&
        std::ranges::all_of(indirect_->addressTakenLambdas,
                            [&](const auto &id) {
                              return pointerClosure_.contains(
                                  {unsigned(MirBodyKind::Lambda), id});
                            });
  }
  if (diagnosticPointers_) {
    result->addressTakenLambdas.insert(diagnosticPointers_->lambdas.begin(),
                                       diagnosticPointers_->lambdas.end());
    result->pointerLambdasStorageFree =
        std::ranges::all_of(result->addressTakenLambdas, [&](const auto &id) {
          return diagnosticPointers_->storageFreeClosure->contains(
              {unsigned(MirBodyKind::Lambda), id});
        });
  }
  std::map<std::string, CheckedPackageFunctions> checked;
  for (const auto &unit : units_)
    if (!unit.text.empty())
      checked[unit.path];
  for (const auto &[name, row] : checked_)
    if (!edited_.contains(name))
      checked[name.first].emplace(name.second, row);
  for (auto &[path, rows] : checked)
    result->checked.emplace(
        path, std::make_shared<const CheckedPackageFunctions>(std::move(rows)));
  for (const auto &[identity, row] : functions_) {
    if (row.contract.empty() ||
        bodies_.at({unsigned(MirBodyKind::Function), identity}).testSelector)
      continue;
    if (!row.mayRaiseDefinedFailure) {
      result->unfailing.insert(row.contract);
      continue;
    }
    result->symbols.insert(row.contract);
    result->definitions.emplace(row.contract, row.symbol);
    if (!row.storage.empty())
      result->storage.emplace(row.contract, row.storage);
    if (!row.retention.empty())
      result->retentions.emplace(row.contract, row.retention);
    result->relations.emplace(row.contract, row.relations);
  }
  return result;
}

bool ApplicationRecords::checkDiagnosticPointers(
    const FrontendResult &built, const std::set<BodyName> &compiled,
    const std::set<BodyName> &reverifiedFormers) {
  if (!diagnosticPointers_)
    return true;
  const auto reject = [](int reason, const BodyName &body) {
    if (const char *trace = std::getenv("GTI_TRACE_HIR_DEMANDS");
        trace && std::string_view(trace) == "1")
      std::fprintf(stderr, "gti diagnostic pointer miss: %d (%u:%s)\n", reason,
                   body.first, body.second.c_str());
    return false;
  };
  if (!built.diagnosticPointers)
    return reject(1, {});
  const auto &before = *diagnosticPointers_;
  const auto &current = *built.diagnosticPointers;
  if (!std::ranges::includes(before.functions, current.functions) ||
      !std::ranges::includes(before.lambdas, current.lambdas) ||
      !std::ranges::includes(before.indirect.adapterFunctions,
                             current.indirect.adapterFunctions) ||
      !std::ranges::includes(before.indirect.pointerLambdas,
                             current.indirect.pointerLambdas))
    return reject(2, {});
  const auto covers = [](const auto &recorded, const auto &observed) {
    return std::ranges::all_of(observed, [&](const auto &entry) {
      const auto prior = recorded.find(entry.first);
      return prior != recorded.end() &&
             std::ranges::includes(prior->second, entry.second);
    });
  };
  if (!covers(before.formations, current.formations) ||
      !covers(before.adapterFormations, current.adapterFormations))
    return reject(3, {});

  // Omitted diagnostic code still contributes its old formations. Require a
  // full build if an inventoried application's formation site changed or was
  // affected, unless its replacement established the same executable
  // contracts and diagnostic target edges.
  const auto untouched = [&](const BodyName &body) {
    const auto owner = before.applicationOwners.find(body);
    if (owner == before.applicationOwners.end())
      return true; // Receipt construction established immutable ownership.
    const auto &[path, oldPosition] = owner->second;
    if (oldPosition == std::numeric_limits<std::size_t>::max())
      return !changedUnits_.contains(path) && affected_.empty() &&
             !std::ranges::any_of(
                 edited_, [&](const auto &edit) { return edit.first == path; });
    auto position = oldPosition;
    if (const auto unit = kept_.find(path); unit != kept_.end()) {
      const auto kept = unit->second.find(oldPosition);
      if (kept == unit->second.end())
        return false;
      position = kept->second;
    } else if (changedUnits_.contains(path)) {
      return false;
    }
    if (!affected_.empty()) {
      const auto *source = read(path);
      const auto *function = source ? source->find(position) : nullptr;
      if (!function || affected_.contains(function->name))
        return false;
    }
    return !edited_.contains({path, position}) &&
           !propagated_.contains({path, position});
  };
  const auto keepsFormations = [&](const auto &recorded, const auto &observed,
                                   bool allowReverified) {
    for (const auto &[target, formers] : recorded) {
      if (current.ambiguousBodies.contains(target))
        return false;
      const auto currentTarget = observed.find(target);
      for (const auto &former : formers) {
        const bool replacing = compiled.contains(former);
        const bool observedAgain = currentTarget != observed.end() &&
                                   currentTarget->second.contains(former);
        const bool reverified = allowReverified && replacing &&
                                current.visibleBodies.contains(former) &&
                                reverifiedFormers.contains(former);
        if (current.ambiguousBodies.contains(former) ||
            (!untouched(former) && !reverified) ||
            (replacing && !observedAgain))
          return false;
      }
    }
    return true;
  };
  if (!keepsFormations(before.formations, current.formations, true) ||
      !keepsFormations(before.adapterFormations, current.adapterFormations,
                       false))
    return reject(4, {});
  for (const auto &[target, formers] : before.adapterFormations)
    if (compiled.contains(target) || !untouched(target))
      return reject(5, target);
  for (const auto &id : before.lambdas) {
    const BodyName key{unsigned(MirBodyKind::Lambda), id};
    // An application-owned target can disappear from the diagnostic view;
    // its unchanged owner is the witness for the omitted formation. The
    // executable owner checks apply independently to present replacements.
    if (before.applicationOwners.contains(key) && !untouched(key))
      return reject(6, key);
  }
  // Every body that this build replaces must be proved again. Another one
  // still runs as recorded, and so do the calls and cleanups it makes: this
  // partial program may see it without seeing all that it can reach.
  for (const auto &body : *before.storageFreeClosure)
    if (current.ambiguousBodies.contains(body) ||
        (!current.storageFreeBodies.contains(body) &&
         (compiled.contains(body) || !untouched(body))))
      return reject(7, body);
  return true;
}

std::optional<LlvmReplacement>
ApplicationRecords::replacement(const FrontendResult &built,
                                bool closeCallers) {
  widened_ = false;
  if (built.diagnosticDemandProofMissing)
    return miss(demandGraphTooLarge_ || built.applicationDemandsTooLarge
                    ? "the program uses more functions and types than the "
                      "record of a build can hold"
                    : "the diagnostic demand closure changed or lacks "
                      "provenance"),
           std::nullopt;
  if (testSuite_ && built.testCases != testCases_)
    return miss("the test catalog changed"), std::nullopt;
  if (!std::ranges::includes(macroInputs_,
                             observedMacroInputs(built.sourceGraph)))
    return miss("a procedural macro file input changed"), std::nullopt;
  if (built.reusedDiagnosticInventory &&
      (!diagnosticInventory_ || !built.diagnosticInventory ||
       !diagnosticInventory_->covers(*built.diagnosticInventory)))
    return miss("the diagnostic dynamic call targets changed"), std::nullopt;
  const auto &hir = built.hir;
  const auto ids = persistentInstanceIdentities(built.semantics, hir);
  base_.bodies.clear();
  LlvmReplacement result{
      .base = &base_, .failures = &failures_, .moved = moved_};
  std::set<BodyName> compiled;
  std::vector<ApplicationBodies::Body> replacedDependencies;
  std::map<std::pair<MirBodyKind, std::size_t>, bool> raised;
  const auto match = [&](MirBodyKind kind, std::size_t owner,
                         const std::vector<std::string> &names, bool changed) {
    if (changed)
      result.bodies.emplace(kind, owner);
    if (owner > names.size() || names[owner - 1].empty())
      return;
    BodyName name(unsigned(kind), names[owner - 1]);
    if (const auto found = bodies_.find(name); found != bodies_.end()) {
      base_.bodies.emplace(std::pair(kind, owner), found->second.symbol);
      raised.emplace(std::pair(kind, owner), found->second.raises);
    }
    if (changed && pointerClosure_.contains(name))
      replacedDependencies.emplace_back(kind, owner);
    if (changed)
      compiled.insert(std::move(name));
  };
  // Within an edited function, if not one.
  const auto wasEdited = [&](const auto *declaration) {
    if (!declaration)
      return false;
    const std::string path = declaration->name().source.text();
    const auto at = declaration->name().position;
    if (edited_.contains({path, at}))
      return true;
    const auto first = edited_.lower_bound({path, 0});
    if (first == edited_.end() || first->first != path)
      return false;
    const auto *source = read(path);
    return source &&
           std::ranges::any_of(
               source->functions, [&](const SourceFunction &function) {
                 return function.body <= at && at < function.end &&
                        edited_.contains({path, function.position});
               });
  };
  // A lambda is named by its position in its function, and so are the
  // instances that name it. Those that name a function call it as it was.
  std::vector<bool> codeClass(hir.classInstances().size() + 1);
  for (const auto &row : hir.classInstances()) {
    codeClass[row.id] = namesCode(row.typeArguments);
    for (const auto kind :
         {MirBodyKind::FieldInitializers, MirBodyKind::StaticFieldInitializers})
      match(kind, row.id, ids.classes, codeClass[row.id]);
  }
  ApplicationBodyIds edited;
  std::set<HirFunctionInstanceId> generatedTests;
  for (const auto &row : hir.functionInstances()) {
    if (row.bodyOmitted)
      continue;
    bool changed = (row.owner && codeClass[*row.owner]) ||
                   namesCode(row.typeArguments) ||
                   namesCode(row.parameterTypes);
    if (const auto selector = generatedTestSelector(row.source)) {
      const auto base = bodies_.find(
          {unsigned(MirBodyKind::Function), ids.functions[row.id - 1]});
      if (base == bodies_.end() || base->second.testSelector != selector)
        return miss("the generated test entry or case changed"), std::nullopt;
      // Generated calls do not occur in parsed source, so caller expansion
      // cannot find them. Rebuild them against the current verified bindings.
      generatedTests.insert(row.id);
      changed = true;
      edited.functions.insert(row.id);
    } else if (wasEdited(row.source)) {
      changed = true;
      edited.functions.insert(row.id);
    }
    match(MirBodyKind::Function, row.id, ids.functions, changed);
  }
  for (const auto &row : hir.constructorInstances()) {
    const bool changed = wasEdited(row.source);
    if (changed)
      edited.constructors.insert(row.id);
    match(MirBodyKind::Constructor, row.id, ids.constructors,
          changed || codeClass[row.owner] || namesCode(row.typeArguments) ||
              namesCode(row.parameterTypes));
  }
  for (const auto &row : hir.destructorInstances()) {
    const bool changed = wasEdited(row.source);
    if (changed)
      edited.destructors.insert(row.id);
    match(MirBodyKind::Destructor, row.id, ids.destructors,
          changed || codeClass[row.owner]);
  }
  for (const auto &row : hir.lambdaInstances())
    match(MirBodyKind::Lambda, row.id, ids.lambdas, true);

  for (const auto &row : built.mir.classInstances())
    if (const auto found = polymorphic_.find(ids.classes[row.id - 1]);
        row.polymorphic && found != polymorphic_.end())
      (found->second ? result.owned : result.unowned).insert(row.id);
  result.baseRunsTasks = runsTasks_;
  if (built.mir.requiresCThreadRuntime() && !startsThreads_)
    return miss("the program's entry changed"), std::nullopt;

  // Everything that an edited function was compiled to must be replaced.
  for (const auto &[name, row] : bodies_) {
    if (compiled.contains(name))
      continue;
    if (row.testSelector)
      return miss("the generated test entry or case changed"), std::nullopt;
    if (row.source.first.empty())
      continue;
    const auto &path = row.source.first;
    auto position = row.source.second;
    if (const auto file = kept_.find(path); file != kept_.end()) {
      if (const auto found = file->second.find(position);
          found != file->second.end()) {
        position = found->second;
      } else if (removed_.contains(row.source)) {
        continue; // So is all that used it.
      } else {
        const auto &parts = remains_.at(path);
        const auto part = std::ranges::find_if(parts, [&](const auto &part) {
          return part.start <= position && position < part.end;
        });
        if (part == parts.end())
          return miss("code that uses an edited function cannot be found"),
                 std::nullopt;
        position += static_cast<std::size_t>(part->bytes);
      }
    }
    if (edited_.contains({path, position}))
      return miss("code that uses an edited function cannot be found"),
             std::nullopt;
  }

  // What other functions' checks have read of each must still hold.
  const auto before = edited_.size();
  bool holds = true;
  const auto affectUsers = [&](const FunctionDecl &declaration) {
    const std::string path = declaration.name().source.text();
    const auto *source = read(path);
    const auto *function =
        source ? source->find(declaration.name().position) : nullptr;
    if (!function)
      return miss("an edited function cannot be found");
    if (affected_.contains(function->name) ||
        propagated_.contains({path, function->position}))
      return true;
    holds = false;
    return affect(*function, path);
  };
  const auto now = applicationBodies(
      built.semantics, built.sourceGraph, hir, built.mir, &edited,
      inventory_ ? &ids : nullptr,
      built.reusedDiagnosticInventory ? InventoryProof::MatchedDemandClosure
                                      : InventoryProof::Unverified);
  // Unchanged bodies retain their verified edges. All replacements on
  // those paths must still contribute no storage, including changed lambda
  // specializations, even when their persistent identity stayed the same.
  if (!std::ranges::all_of(replacedDependencies, [&](const auto &body) {
        return now.storageFreeBodies.contains(body);
      }))
    return miss("an indirect callback dependency changed storage effects"),
           std::nullopt;
  if (inventory_ && (!now.inventory || !inventory_->covers(*now.inventory)))
    return miss("the dynamic call targets could not be proved unchanged"),
           std::nullopt;
  // Omitted indirect calls were proved against the recorded targets.
  const auto targets = indirectTargets(built.sourceGraph, hir, built.mir, ids);
  if (!indirect_ || !targets || !indirect_->covers(*targets))
    return miss("the indirect call targets could not be proved unchanged"),
           std::nullopt;
  std::set<BodyName> reverifiedFormers;
  for (const auto id : edited.functions) {
    const auto &row = hir.functionInstances()[id - 1];
    if (ids.functions[id - 1].empty())
      return miss("an edited function cannot be named"), std::nullopt;
    const SourceName name(row.source->name().source.text(),
                          row.source->name().position);
    // A function that the program does not reach is not recorded, but those
    // that use it are checked.
    const bool recorded = bodies_.contains(
        {unsigned(MirBodyKind::Function), ids.functions[id - 1]});
    const bool entry = row.entryKind != ProgramEntryKind::None;
    const auto was = functions_.find(ids.functions[id - 1]);
    const auto is = now.functions.find(id);
    // Nothing calls the entry.
    bool same = recorded && was != functions_.end() &&
                is != now.functions.end() &&
                sameApplicationFacts(was->second, is->second, entry);
    if (entry && !same)
      return miss("the program's entry changed"), std::nullopt;
    const auto *info = built.semantics.findFunction(*row.source);
    if (!entry && recorded && row.typeArguments.empty() &&
        !generatedTests.contains(id)) {
      const auto checked = checked_.find(name);
      auto after =
          info ? compiled_module::checkedFunction(*info) : std::nullopt;
      if (after && checked != checked_.end())
        after->nativeEntry = checked->second.nativeEntry;
      same = same && after && checked != checked_.end() &&
             info->callableParameters.empty() && *after == checked->second;
      if (diagnosticPointers_ && same) {
        const auto address = std::pair(MirBodyKind::Function, std::size_t{id});
        const auto prior = raised.find(address);
        const BodyName former{unsigned(address.first), ids.functions[id - 1]};
        if (prior != raised.end() &&
            raises(built.mir, address.first, address.second) == prior->second &&
            diagnosticPointers_->applicationOwners.contains(former))
          reverifiedFormers.insert(former);
      }
    }
    // Dispatch tables call a method as it was.
    const std::pair key(MirBodyKind::Function, std::size_t{id});
    if (const auto found = raised.find(key);
        row.virtualMethod && found != raised.end() &&
        raises(built.mir, key.first, key.second) != found->second)
      return miss("what a virtual function can do changed"), std::nullopt;
    // An indirect call or adapter in omitted code does not name its target,
    // so no user can be recompiled: it was proved against the recorded
    // effects, storage, retention and failures.
    if ((indirect_->pointerFunctions.contains(ids.functions[id - 1]) ||
         indirect_->adapterFunctions.contains(ids.functions[id - 1])) &&
        (!same || (raised.contains(key) &&
                   raises(built.mir, key.first, key.second) != raised.at(key))))
      return miss("what a function called through a pointer can do changed"),
             std::nullopt;
    // So are the lambdas it defines. One it no longer forms cannot be
    // reached.
    const auto owner = name.first + ":" + std::to_string(name.second);
    if (const auto was = indirect_->lambdaOwners.find(owner);
        was != indirect_->lambdaOwners.end() &&
        targets->lambdaOwners.contains(owner)) {
      const auto facts = ownedLambdaFacts(targets->ownedLambdas.at(owner), now);
      if (was->second.empty() || facts != was->second)
        return miss("what a lambda called through a pointer can do changed"),
               std::nullopt;
    }
    if (!same && generatedTests.contains(id))
      return miss("what a generated test case can do changed"), std::nullopt;
    if (!same && !affectUsers(*row.source))
      return std::nullopt;
  }
  const auto effects = adapterStorage(*targets, ids, now);
  const auto matches = [&](const std::string &target) {
    const auto before = adapterStorage_.find(target);
    const auto after = effects.find(target);
    return before != adapterStorage_.end() && after != effects.end() &&
           !after->second.empty() && before->second == after->second;
  };
  if (!std::ranges::all_of(targets->pointerLambdas, matches) ||
      !std::ranges::all_of(targets->addressTakenLambdas, matches))
    return miss("a callback adapter's storage effects changed"), std::nullopt;
  const auto held = [&](const auto &editedIds, MirBodyKind kind,
                        const std::vector<std::string> &names,
                        const auto &facts) {
    return std::ranges::all_of(editedIds, [&](const auto id) {
      const auto was = bodies_.find({unsigned(kind), names[id - 1]});
      const auto is = facts.find(id);
      return was != bodies_.end() && is != facts.end() &&
             is->second == was->second.facts;
    });
  };
  if (!held(edited.constructors, MirBodyKind::Constructor, ids.constructors,
            now.constructors) ||
      !held(edited.destructors, MirBodyKind::Destructor, ids.destructors,
            now.destructors))
    return miss("what a constructor or destructor does changed"), std::nullopt;
  if (!holds) {
    if (!expandPending(closeCallers))
      return std::nullopt;
    widened_ = edited_.size() != before;
    if (widened_)
      return std::nullopt;
  }
  if (!checkDiagnosticPointers(built, compiled, reverifiedFormers))
    return miss("diagnostic callback inventory or storage effects changed"),
           std::nullopt;
  // A body that is not compiled again must be called as it was.
  for (const auto &[key, before] : raised)
    if (!result.bodies.contains(key) &&
        raises(built.mir, key.first, key.second) != before)
      return miss("code that uses an edited function cannot be found"),
             std::nullopt;
  if (!matchStorage(built, ids, result.storage))
    return std::nullopt;
  return result;
}

std::vector<Diagnostic>
ApplicationRecords::warnings(std::vector<Diagnostic> found) const {
  std::vector<Diagnostic> result;
  for (auto row : warnings_) {
    // False if it was about an edited body.
    const auto place = [&](SourceSpan &span) {
      const auto file = remains_.find(span.source);
      if (file == remains_.end())
        return true;
      const auto found =
          std::ranges::find_if(file->second, [&](const MovedSource &part) {
            return part.start <= span.start && span.end <= part.end;
          });
      if (found == file->second.end())
        return false;
      span.start += static_cast<std::size_t>(found->bytes);
      span.end += static_cast<std::size_t>(found->bytes);
      span.line += static_cast<int>(found->lines);
      return true;
    };
    bool kept = place(row.primary);
    for (auto &related : row.related)
      kept = kept && place(related.span);
    for (auto &fix : row.fixes)
      kept = kept && place(fix.span);
    if (kept)
      result.push_back(std::move(row));
  }
  // Some functions that were not edited are checked again.
  for (auto &row : found)
    if (std::ranges::find(result, row) == result.end())
      result.push_back(std::move(row));
  std::ranges::stable_sort(result, {}, [](const Diagnostic &row) {
    return std::tie(row.primary.source, row.primary.start);
  });
  return result;
}

bool ApplicationRecords::recordable(const std::vector<Diagnostic> &rows) {
  return std::ranges::all_of(rows, isRecordable);
}

FunctionAt ApplicationRecords::functionAt() {
  return [this](const std::string &path, std::size_t position) {
    const auto unit = std::ranges::find(units_, path, &Unit::path);
    const auto *source =
        unit != units_.end() && !unit->text.empty() ? read(path) : nullptr;
    return source ? signatureAt(*source, position) : std::string();
  };
}

// The edit defines no storage. It links to the recorded datum of the same
// identity, and leaves alone those that it does not compile the function of.
bool ApplicationRecords::matchStorage(const FrontendResult &built,
                                      const PersistentInstanceIdentities &ids,
                                      std::map<SymbolId, SymbolId> &symbols) {
  currentIds_ = ids;
  currentData_ = programData(built, ids, functionAt());
  if (!data_.sameDispatch(currentData_))
    return miss("a dispatch table changed");
  std::map<std::string, std::vector<std::size_t>> current, recorded;
  for (std::size_t i = 0; i < currentData_.storage.size(); ++i)
    current[currentData_.storage[i].identity()].push_back(i);
  for (std::size_t i = 0; i < data_.storage.size(); ++i)
    recorded[data_.storage[i].identity()].push_back(i);
  storageMatches_.clear();
  for (const auto &[identity, rows] : current) {
    const auto found = recorded.find(identity);
    if (found == recorded.end() || found->second.size() != rows.size())
      return miss("static storage was added or removed");
    // The backend's facts must agree pair by pair, so any pairing will do.
    for (std::size_t i = 0; i < rows.size(); ++i) {
      storageMatches_.emplace_back(rows[i], found->second[i]);
      symbols.emplace(currentData_.storage[rows[i]].symbol,
                      data_.storage[found->second[i]].symbol);
    }
  }
  for (const auto &[identity, rows] : recorded) {
    if (current.contains(identity))
      continue;
    const auto &datum = data_.storage[rows.front()];
    const auto unit = std::ranges::find(units_, datum.file, &Unit::path);
    // Another file than the application's is the same file as before. What
    // its data was computed from is too, or this would be a whole build.
    if (unit == units_.end() || unit->text.empty())
      continue;
    const auto *source = read(datum.file);
    const auto function =
        source ? std::ranges::find(source->functions, datum.function,
                                   &SourceFunction::signature)
               : decltype(source->functions.begin()){};
    if (datum.function.empty() || !source ||
        function == source->functions.end() ||
        edited_.contains({datum.file, function->position}))
      return miss("static storage was added or removed");
  }
  return true;
}

bool ApplicationRecords::keepsStorage(const std::vector<LlvmStorage> &rows) {
  currentData_.describe(rows, currentIds_);
  for (const auto &[now, before] : storageMatches_)
    if (const auto &facts = currentData_.storage[now].facts;
        facts.empty() || facts != data_.storage[before].facts)
      return miss("the type or contents of static storage changed");
  return true;
}

bool ApplicationRecords::miss(std::string_view reason) {
  regionLinkInputsCurrent_ = false;
  outcome_ = "compiled every function, because ";
  outcome_ += reason;
  return false;
}

bool ApplicationRecords::missForDiagnostics(const FrontendResult &frontend) {
  // The partial analysis can report diagnostics that disappear when every
  // function is checked. Keep them out of the final diagnostic stream; the
  // verbose outcome only names the bounded reason for rejecting reuse.
  std::size_t rejected = 0;
  std::string examples;
  constexpr std::size_t exampleLimit = 3;
  const auto bounded = [](std::string_view value) {
    constexpr std::size_t identifierLimit = 48;
    std::string result(value.substr(0, identifierLimit));
    for (char &byte : result)
      if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
            (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' ||
            byte == '.'))
        byte = '?';
    if (value.size() > identifierLimit)
      result += "...";
    return result;
  };
  for (const auto &row : frontend.diagnostics) {
    if (isRecordable(row))
      continue;
    if (rejected < exampleLimit) {
      if (!examples.empty())
        examples += ", ";
      switch (row.severity) {
      case DiagnosticSeverity::Error:
        examples += "error";
        break;
      case DiagnosticSeverity::Warning:
        examples += "warning";
        break;
      case DiagnosticSeverity::Information:
        examples += "information";
        break;
      case DiagnosticSeverity::Hint:
        examples += "hint";
        break;
      }
      if (!row.code.empty())
        examples += " " + bounded(row.code);
      if (!row.group.empty())
        examples += " (" + bounded(row.group) + ")";
    }
    ++rejected;
  }
  if (!rejected) {
    if (frontend.diagnosticDemandProofMissing)
      return miss(
          "the incremental analysis could not verify diagnostic demands");
    if (frontend.cancelled)
      return miss("the incremental analysis was cancelled");
    return miss("the incremental analysis could not generate code");
  }
  std::string reason = "an edited function has errors or other warnings "
                       "(incremental analysis only, ";
  reason += examples;
  if (rejected > exampleLimit)
    reason += ", and " + std::to_string(rejected - exampleLimit) + " more";
  reason += ")";
  return miss(reason);
}

std::vector<std::string> ApplicationRecords::link(std::string object) {
  outcome_ = "compiled only " + std::to_string(edited_.size()) +
             (edited_.size() == 1 ? " edited function" : " edited functions");
  objects_.push_back(std::move(object));
  return std::move(objects_);
}

} // namespace lang::driver::detail
