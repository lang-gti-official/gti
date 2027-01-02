#include "application_records.h"
#include "edit_comparison.h"

#include "compiled_module_archive.h"
#include "gti/driver/project_records.h"
#include "sha256.h"

#include "gti/application_comparison.h"
#include "gti/ast.h"
#include "gti/driver/artifact.h"
#include "gti/instance_identities.h"
#include "gti/instance_requests.h"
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

constexpr std::string_view schema = "gti-application-records-67";

std::map<std::string, CheckedBodies>
checkedBodies(const FrontendResult &built) {
  const DeclarationNames names(built.semantics, built.program,
                               built.semantics.analysisSeal().target);
  return built.semantics.checkedBodies([&](const FunctionInfo &function) {
    return writeCallables(function, names);
  });
}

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
    } else if (const auto *choice = stmtAs<ConditionalStmt>(item.get())) {
      // Nothing was checked of the other branches.
      for (const auto &branch : choice->branches())
        functionsIn(branch.statements, generic, visit);
    } else if (const auto *owner = stmtAs<ClassDecl>(item.get())) {
      functionsIn(owner->members(),
                  generic || !owner->genericParameters().empty() ||
                      !owner->genericArgumentPatterns().empty(),
                  visit);
    }
  }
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
  case MirBodyKind::Lambda: {
    const auto *lambda = mir.findLambda(id);
    return lambda && lambda->mayRaise();
  }
  case MirBodyKind::FieldInitializers: {
    const auto *type = mir.findClassInstance(id);
    return type && !type->fieldInitializers.failureRecords.empty();
  }
  default:
    return false;
  }
}

std::string uncompiledName(const std::pair<unsigned, std::string> &body) {
  return std::string(LlvmReplacement::uncompiled) + std::to_string(body.first) +
         "." + body.second;
}

bool isUncompiled(std::string_view symbol) {
  return symbol.starts_with(LlvmReplacement::uncompiled);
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
  std::map<std::size_t, std::size_t> storage;
  for (const auto &file : unit.embeddedFiles) {
    const auto index =
        storage.try_emplace(file.storageOffset, storage.size()).first->second;
    result += std::to_string(index) + ' ' + std::to_string(file.digest) + '\n';
  }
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

// Whether code can use a function without writing its name. The language only
// calls members so.
bool implicitlyNamed(std::string_view name, bool member) {
  if (!member)
    return name == "main";
  static const std::set<std::string_view> names{
      "begin", "end",          "begin_mut",     "end_mut", "cbegin",
      "cend",  "size",         "empty",         "get",     "get_mut",
      "visit", "visit_fields", "as_span",       "invoke",  "make",
      "share", "transfer",     "default_value", "next",    "test"};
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

// Warnings about program storage and configuration. Every build decides them
// all again.
bool decidedAgain(const Diagnostic &diagnostic) {
  return diagnostic.group == "global-destructor" ||
         diagnostic.group == "configuration";
}

// Warnings that only the code they are about decides, and those above.
bool isRecordable(const Diagnostic &diagnostic) {
  static const std::set<std::string_view> groups{
      "unreachable-code", "unused-mut", "unused-unsafe", "macro-build-output",
      "checked-literal-overload"};
  return diagnostic.severity == DiagnosticSeverity::Warning &&
         (decidedAgain(diagnostic) || groups.contains(diagnostic.group));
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

using SourceName = std::pair<std::string, std::size_t>;
// The target of a call to a function that is not the application's.
constexpr std::string_view elsewhere = "-";
using DirectCalls = std::map<std::string, std::map<std::size_t, SourceName>>;
DirectCalls directCalls(const FrontendResult &built) {
  // A written direct call in a non-template body has one resolved target.
  // Never infer a negative dependency from missing HIR (unreachable code),
  // dispatch, a macro expansion or the body of a generic instance.
  DirectCalls calls;
  const auto &hir = built.hir;
  const auto plain = [&](const auto &row) {
    return row.typeArguments.empty() && row.valueArguments.empty();
  };
  const auto plainOwner = [&](std::optional<HirClassInstanceId> owner) {
    return !owner || plain(hir.classInstances()[*owner - 1]);
  };
  std::set<std::string> own;
  for (const auto &unit : built.sourceGraph.sourceUnits())
    if (built.sourceGraph.isEditable(unit))
      own.insert(unit.path.string());
  const auto inspect = [&](const HirBody &body,
                           const std::optional<SourceSpan> &extent) {
    if (!extent || !own.contains(extent->source))
      return;
    for (const auto &value : body.values) {
      if (value.kind != HirValueKind::Call || !value.functionTarget ||
          value.dispatch != CallDispatch::Static)
        continue;
      const auto &name = value.writtenUse;
      const auto &target = hir.functionInstances()[*value.functionTarget - 1];
      if (!name || name->source.text() != extent->source ||
          name->position < extent->start || name->position >= extent->end ||
          !target.source || target.source->name().generated ||
          name->lexeme != target.source->name().lexeme)
        continue;
      const auto &to = target.source->name();
      // Its body can be elsewhere.
      if (own.contains(to.source.text()) && !target.source->body())
        continue;
      const SourceName resolved =
          own.contains(to.source.text())
              ? SourceName(to.source.text(), to.position)
              : SourceName(elsewhere, 0);
      auto [row, unique] =
          calls[extent->source].emplace(name->position, resolved);
      if (!unique && row->second != resolved)
        row->second = {};
    }
  };
  for (const auto &caller : hir.functionInstances())
    if (caller.source && plainApplicationBody(*caller.source) &&
        plain(caller) && plainOwner(caller.owner))
      inspect(caller.body, caller.source->body()->extent());
  for (const auto &caller : hir.constructorInstances())
    if (caller.source && caller.source->body() && plain(caller) &&
        plainOwner(caller.owner))
      inspect(caller.body, caller.source->body()->extent());
  for (const auto &caller : hir.destructorInstances())
    if (caller.source && caller.source->body() && plainOwner(caller.owner))
      inspect(caller.body, caller.source->body()->extent());
  // One that takes any type can be lowered again without its function.
  for (const auto &caller : hir.lambdaInstances())
    if (const auto *info = caller.source ? hir.lambdaCheck(caller.id) : nullptr;
        info && info->lexicalFunction &&
        std::ranges::count(info->inferredParameters, true) == 0 &&
        !surroundings(info->type) &&
        plainApplicationBody(*info->lexicalFunction))
      inspect(caller.body, info->lexicalFunction->body()->extent());
  return calls;
}

// Empty if it has none.
std::string identityOf(const PersistentInstanceIdentities &ids,
                       MirBodyAddress address) {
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
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    names = &ids.classes;
    break;
  default:
    break;
  }
  return names && address.owner && address.owner <= names->size()
             ? (*names)[address.owner - 1]
             : std::string();
}

void writeAsks(Writer &out, const std::vector<BodyAsk> &asks) {
  out.compact(asks.size());
  for (const auto &ask : asks) {
    out.text(ask.body.first);
    out.compact(ask.body.second * 2 + (ask.unfinished ? 1U : 0U));
  }
}

std::vector<BodyAsk> readAsks(Reader &in) {
  std::vector<BodyAsk> asks;
  for (auto count = in.compact(); count != 0; --count) {
    auto &ask = asks.emplace_back();
    ask.body.first = in.text();
    const auto place = in.compact();
    ask.body.second = place / 2;
    ask.unfinished = place % 2 != 0;
  }
  return asks;
}

void writeLambda(Writer &out, const CheckedLambda &row) {
  const auto &written = row.written;
  out.text(written.digest);
  out.compact(written.names.size());
  for (const auto &name : written.names)
    out.text(name);
  out.compact(written.ownerless.size());
  for (const bool ownerless : written.ownerless)
    out.compact(ownerless ? 1U : 0U);
  out.text(written.path);
  out.compact(written.start);
  out.compact(written.end);
  out.compact(static_cast<std::size_t>(written.line));
  out.compact(written.tokens.size());
  for (const auto &token : written.tokens) {
    out.compact(token.start);
    out.compact(token.size);
    out.compact(static_cast<std::size_t>(token.line));
  }
  out.compact(written.callLines.size());
  for (const int line : written.callLines)
    out.compact(static_cast<std::size_t>(line));
  out.compact((written.nested ? 1U : 0U) | (row.capturedText ? 2U : 0U) |
              (row.rawAccessFree ? 4U : 0U) |
              (row.requiresCThreadRuntime ? 8U : 0U) | (row.placed ? 16U : 0U));
  out.compact(row.result);
  out.compact(row.given.size());
  for (const auto type : row.given)
    out.compact(type);
  out.compact(row.call);
  out.compact(row.inferred.size());
  for (const bool inferred : row.inferred)
    out.compact(inferred);
  out.compact(row.modes.size());
  for (const auto mode : row.modes)
    out.compact(static_cast<std::size_t>(mode));
  out.compact(row.classTypes);
  out.compact(row.classValues);
  out.compact(static_cast<std::size_t>(row.capability));
  out.compact(static_cast<std::size_t>(row.returnBorrowOrigin));
  out.compact(row.returnBorrowParameter);
  out.compact(static_cast<std::size_t>(row.returnBorrowAccess));
  writeAsks(out, row.asks);
}

CheckedLambda readLambda(Reader &in) {
  CheckedLambda row;
  auto &written = row.written;
  written.digest = in.text();
  for (auto count = in.compact(); count != 0; --count)
    written.names.insert(in.text());
  for (auto count = in.compact(); count != 0; --count)
    written.ownerless.push_back(in.compact() != 0);
  written.path = in.text();
  written.start = in.compact();
  written.end = in.compact();
  written.line = static_cast<int>(in.compact());
  for (auto count = in.compact(); count != 0; --count) {
    const auto start = in.compact(), size = in.compact();
    written.tokens.push_back({start, size, static_cast<int>(in.compact())});
  }
  for (auto count = in.compact(); count != 0; --count)
    written.callLines.push_back(static_cast<int>(in.compact()));
  const auto flags = in.compact();
  written.nested = (flags & 1) != 0;
  row.capturedText = (flags & 2) != 0;
  row.rawAccessFree = (flags & 4) != 0;
  row.requiresCThreadRuntime = (flags & 8) != 0;
  row.placed = (flags & 16) != 0;
  row.result = static_cast<InstanceRequestTable::Index>(in.compact());
  for (auto count = in.compact(); count != 0; --count)
    row.given.push_back(static_cast<InstanceRequestTable::Index>(in.compact()));
  row.call = static_cast<InstanceRequestTable::Index>(in.compact());
  for (auto count = in.compact(); count != 0; --count)
    row.inferred.push_back(in.compact() != 0);
  for (auto count = in.compact(); count != 0; --count)
    row.modes.push_back(static_cast<LambdaCaptureMode>(in.compact()));
  row.classTypes = in.compact();
  row.classValues = in.compact();
  row.capability = static_cast<CallableInvocationCapability>(in.compact());
  row.returnBorrowOrigin = static_cast<BorrowOriginKind>(in.compact());
  row.returnBorrowParameter = in.compact();
  row.returnBorrowAccess = static_cast<AccessMode>(in.compact());
  row.asks = readAsks(in);
  return row;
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
  ApplicationRecords record(file_, producer_, testSuite_, currentMacroInputs_);
  if (!record.capture(built, definitions, testCases, writtenEntry) ||
      !std::ranges::all_of(warnings, isRecordable))
    return;
  record.warnings_ = warnings;
  record.objects_ = objects;
  record.write();
  if (compareEdits())
    record.writeCode(built);
  else
    record.dropCode();
}

bool ApplicationRecords::leftUncompiled(const BodyName &name) const {
  const auto found = bodies_.find(name);
  return found != bodies_.end() && isUncompiled(found->second.symbol);
}

bool ApplicationRecords::capture(
    const FrontendResult &built, const LlvmBaseDefinitions &definitions,
    const std::vector<std::string> &testCases,
    const std::optional<std::string> &writtenEntry) {
  const auto &graph = built.sourceGraph;
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!entry || (testSuite_ && !writtenEntry))
    return false;
  const auto ids = persistentInstanceIdentities(built.semantics, built.hir);
  // By file, the lines that code reads as a number.
  std::map<std::string, std::set<std::pair<std::size_t, BodyName>>> lineReaders;
  for (const auto address : enumerateMirBodyAddresses(built.mir)) {
    const auto *body = findMirBody(built.mir, address);
    if (!body)
      continue;
    for (const auto &block : body->blocks)
      for (const auto &instruction : block.instructions)
        // Moving code changes neither its file nor its function, and zero is
        // the backend's unavailable column.
        if (const auto &at = instruction.sourceLocation;
            at && instruction.intrinsic != IntrinsicKind::SourceFileName &&
            instruction.intrinsic != IntrinsicKind::SourceFunctionName &&
            (instruction.intrinsic != IntrinsicKind::SourceColumn ||
             at->column != 0))
          lineReaders[at->file].emplace(
              at->line,
              BodyName(unsigned(address.kind), identityOf(ids, address)));
  }
  // By file, the declarations whose lines code reads.
  std::map<std::string, std::set<std::pair<std::size_t, BodyName>>>
      declarationReaders;
  const auto readsDeclarations = [&](MirBodyKind kind, const auto &instances,
                                     const std::vector<std::string> &names) {
    for (const auto &instance : instances)
      for (const auto &value : instance.body.values)
        if (value.declarationQuery && value.declarationQuery->line) {
          const auto &[path, position] = *value.declarationQuery->line;
          declarationReaders[path].emplace(
              position, BodyName(unsigned(kind), names.at(instance.id - 1)));
        }
  };
  readsDeclarations(MirBodyKind::Function, built.hir.functionInstances(),
                    ids.functions);
  readsDeclarations(MirBodyKind::Constructor, built.hir.constructorInstances(),
                    ids.constructors);
  readsDeclarations(MirBodyKind::Destructor, built.hir.destructorInstances(),
                    ids.destructors);
  readsDeclarations(MirBodyKind::Lambda, built.hir.lambdaInstances(),
                    ids.lambdas);
  const auto recorded = applicationBodies(built.semantics, graph, built.hir,
                                          built.mir, nullptr, &ids);
  // A complete program without a separate diagnostic HIR uses the same
  // inventory for executable admission and diagnostic borrow checking.
  std::optional<ApplicationInventory> completeInventory;
  if (!built.hadSeparateDiagnosticHir && !recorded.inventory)
    completeInventory =
        applicationInventory(built.semantics, built.hir, built.mir);
  const auto &inventory =
      recorded.inventory ? recorded.inventory : completeInventory;
  const auto &functions = recorded.functions;
  std::map<const FunctionDecl *, const HirFunctionInstance *> bound;
  for (const auto &row : built.hir.functionInstances())
    if (const auto found = functions.find(row.id);
        row.source && found != functions.end() &&
        !found->second.contract.empty())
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
  functionsIn(built.program.declarations(), false,
              [&](const FunctionDecl &function, bool generic) {
                const auto *info = built.semantics.findFunction(function);
                if (!info || generic || function.isMacro() ||
                    function.isProceduralMacro() || function.name().generated ||
                    info->definition || info->bodyDeclaration() != &function ||
                    !built.semantics.hasAnalyzedFunctionBody(function))
                  return;
                auto checked = compiled_module::checkedFunction(*info);
                if (!checked)
                  return;
                if (const auto row = bound.find(&function); row != bound.end())
                  checked->nativeEntry =
                      compiled_module::checkedFunctionSuffices(*info,
                                                               *row->second);
                bodies[function.body()->extent()->source].push_back(
                    {.name = function.name().position,
                     .checked = std::move(*checked),
                     .recheck = unrecorded.contains(&function)
                                    ? unrecorded.at(&function)
                                    : Recheck::Compare,
                     .constant = function.isConstexpr()});
              });
  auto checks = checkedBodies(built);
  const auto statics = built.semantics.declaredStatics();
  auto calls = directCalls(built);
  std::map<std::string, std::set<std::pair<std::size_t, SourceName>>> constants,
      lineConstants;
  if (built.constantUses) {
    for (const auto &[at, function] : built.constantUses->functions)
      constants[at.first].emplace(at.second, function);
    for (const auto &[at, declaration] : built.constantUses->lines)
      lineConstants[at.first].emplace(at.second, declaration);
  }
  std::map<std::string, SourceText> parsed;
  macroInputs_ = observedMacroInputs(graph);
  testCases_ = testCases;
  // save() receives the full producer, never the partial edited MIR. Missing
  // evidence stays absent; a present empty inventory has its own encoding.
  std::tie(regionLinkInventory_, regionLinkRows_) =
      regionLinkRecordsForUnit(built, applicationScope);
  for (const auto &unit : graph.sourceUnits()) {
    const auto path = unit.path.string();
    const auto *source = built.failureMetadata.findSource(unit.id);
    const auto *written =
        unit.id == entry->id && writtenEntry ? &*writtenEntry : nullptr;
    auto &row = units_.emplace_back();
    row.path = path;
    row.digest = written ? sourceTextDigest(*written) : unit.sourceDigest;
    if (const auto *bytes = written ? written : built.sources.find(path);
        bytes && regionLinkInventory_)
      row.regionLinkSourceDigest = linkSourceIdentity(unit, *bytes);
    row.embedded = embeddedIn(unit);
    row.logicalName = source ? source->logicalName : "";
    row.checks = std::move(checks[path]);
    row.constants = std::move(constants[path]);
    row.lineConstants = std::move(lineConstants[path]);
    if (const auto own = statics.find(path); own != statics.end())
      for (auto [symbol, variable] : own->second) {
        if (!built.semantics.isRecordedStatic(symbol)) {
          const auto found = recorded.statics.find(symbol);
          if (found == recorded.statics.end())
            continue;
          variable.text = found->second.text;
          variable.initializer = found->second.initializer;
        }
        row.statics.push_back(std::move(variable));
      }
    const auto *text = written ? written : built.sources.find(path);
    if (!text || !graph.isEditable(unit))
      continue;
    row.text = *text;
    for (const auto &[line, reader] : lineReaders[path]) {
      const auto end = endOfLine(row.text, line);
      if (!end)
        return false;
      row.lineReaders.emplace(*end, reader);
    }
    row.declarationReaders = std::move(declarationReaders[path]);
    row.proceduralSourceGroups = unit.proceduralSourceGroups;
    row.bodies = std::move(bodies[path]);
    const auto parsedUnit =
        readSource(*text, path, unit.proceduralSourceGroups);
    if (!parsedUnit)
      continue;
    row.indexedUses = true;
    const auto &sites = calls[path];
    for (const auto &token : parsedUnit->tokens) {
      if (token.kind != TokenKind::IDENTIFIER ||
          token.position < parsedUnit->moduleEnd)
        continue;
      const auto target = sites.find(token.position);
      row.functionUses[token.lexeme].push_back(
          {token.position,
           target == sites.end() ? SourceName{} : target->second});
    }
    parsed.emplace(path, *parsedUnit);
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
  // Only an application's own functions can be edited.
  const auto editable = [&](CodeSources code) {
    std::erase_if(code, [&](const SourceName &name) {
      return !parsed.contains(name.first);
    });
    return code;
  };
  // Checking a program demands more than its native code does. A body that was
  // only checked has a name to ask for its code by.
  auto symbols = definitions.bodies;
  const auto checkedOnly = [&](MirBodyKind kind, const auto &instances) {
    for (const auto &row : instances) {
      if constexpr (requires { row.definitionKind; })
        if (row.definitionKind != MirDefinitionKind::Source)
          continue;
      const std::pair address(kind, std::size_t{row.id});
      auto identity = name(kind, row.id);
      if (!identity.empty() && !symbols.contains(address))
        symbols.emplace(address, uncompiledName({unsigned(kind), identity}));
    }
  };
  checkedOnly(MirBodyKind::Function, built.mir.functionInstances());
  checkedOnly(MirBodyKind::Constructor, built.mir.constructorInstances());
  checkedOnly(MirBodyKind::Destructor, built.mir.destructorInstances());
  checkedOnly(MirBodyKind::Lambda, built.mir.lambdaInstances());
  for (const auto &[address, symbol] : symbols) {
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
      if (const auto found = facts.find(address.second); found != facts.end()) {
        row.lifecycle = found->second;
        row.lifecycle.code = editable(std::move(row.lifecycle.code));
      }
    };
    if (address.first == MirBodyKind::Function) {
      const auto &function = built.hir.functionInstances()[address.second - 1];
      row.testSelector = generatedTestSelector(function.source);
      if (row.testSelector && isUncompiled(symbol))
        continue;
      if (!row.testSelector)
        from(built.hir.functionInstances());
      if (const auto found = functions.find(address.second);
          found != functions.end()) {
        Function known{found->second, symbol};
        known.code = editable(std::move(known.code));
        functions_.emplace(identity, std::move(known));
      }
    } else if (address.first == MirBodyKind::Constructor) {
      from(built.hir.constructorInstances());
      established(recorded.constructors);
    } else if (address.first == MirBodyKind::Destructor) {
      from(built.hir.destructorInstances());
      established(recorded.destructors);
    } else if (address.first == MirBodyKind::Lambda) {
      established(recorded.lambdas);
    }
    bodies_.emplace(BodyName(unsigned(address.first), std::move(identity)),
                    std::move(row));
  }
  for (const auto &checked : built.applicationChecked) {
    Defined row{.symbol = uncompiledName(checked.name),
                .raises = checked.mayRaise,
                .source = checked.source,
                .lifecycle = checked.lifecycle};
    row.lifecycle.code = editable(std::move(row.lifecycle.code));
    if (!bodies_.emplace(checked.name, std::move(row)).second ||
        !checked.function)
      continue;
    Function known{*checked.function, uncompiledName(checked.name)};
    known.code = editable(std::move(known.code));
    functions_.emplace(checked.name.second, std::move(known));
  }
  data_ = programData(
      built, ids, [&](const std::string &path, std::size_t position) {
        const auto found = parsed.find(path);
        return found == parsed.end() ? std::string()
                                     : signatureAt(found->second, position);
      });
  data_.describe(definitions.storage, ids);
  for (const auto &[address, symbol] : definitions.bodies)
    if (address.first == MirBodyKind::Module)
      initializerSymbol_ = symbol;
    else if (address.first == MirBodyKind::HostedStartup)
      startupSymbol_ = symbol;
  base_.state = definitions.state;
  base_.shared = definitions.shared;
  for (const auto &row : built.mir.classInstances())
    if (row.polymorphic && !ids.classes[row.id - 1].empty())
      polymorphic_.emplace(ids.classes[row.id - 1],
                           definitions.owned.contains(row.id));
  inventory_ = inventory;
  // The full executable inventory is also the checked diagnostic inventory
  // when there was no separate diagnostic HIR.
  diagnosticInventory_ =
      built.hadSeparateDiagnosticHir ? built.diagnosticInventory : inventory;
  diagnosticSuffixPresent_ = built.hadSeparateDiagnosticHir;
  if (built.applicationDemands && built.applicationDemands->complete &&
      validApplicationDemandGraph(*built.applicationDemands))
    demandGraph_ = built.applicationDemands;
  demandGraphTooLarge_ = !demandGraph_ && built.applicationDemandsTooLarge;
  startsThreads_ = built.mir.requiresCThreadRuntime();
  packageSources_ = built.packageSources;
  runsTasks_ = definitions.runsTasks;
  asks_ = built.semantics.bodyAsks();
  const auto &failures = built.failureMetadata;
  failures_ = {.identity = failures.artifactIdentity(),
               .canonical = failures.descriptorBytes(),
               .sites = failures.sites()};
  if (built.applicationUses)
    uses_ = *built.applicationUses;
  // No edit replaces the row of a body without a name.
  for (auto &row : uses_.rows)
    if (row.name.second.empty())
      opaqueCallees_.merge(std::exchange(row.unwritten, {}));
  return true;
}

void ApplicationRecords::write() const {
  Writer out;
  out.text(schema);
  out.text(producer_);
  out.text(renderMacroHostInputs(macroInputs_));
  out.number(testCases_.size());
  for (const auto &name : testCases_)
    out.text(name);
  out.number(opaqueCallees_.size());
  for (const auto &name : opaqueCallees_)
    out.text(name);
  out.number(asks_.size() - std::ranges::count_if(asks_, [](const auto &row) {
               return row.second.empty();
             }));
  for (const auto &[asker, rows] : asks_) {
    if (rows.empty())
      continue;
    out.text(asker.first);
    out.number(asker.second);
    writeAsks(out, rows);
  }
  out.number(units_.size());
  for (const auto &unit : units_) {
    out.text(unit.path);
    out.number(unit.digest);
    out.text(unit.regionLinkSourceDigest);
    out.text(unit.embedded);
    out.text(unit.logicalName);
    out.number(unit.lineReaders.size());
    for (const auto &[line, reader] : unit.lineReaders) {
      out.number(line);
      out.number(reader.first);
      out.text(reader.second);
    }
    out.number(unit.checks.size());
    for (const auto &[position, checked] : unit.checks) {
      out.number(position);
      out.number(checked.complete);
      out.number(checked.requiresCThreadRuntime);
      out.number(checked.proceduralOnly);
      out.number(checked.movedParameter ? *checked.movedParameter + 1 : 0);
      out.number(checked.publishedText.size());
      for (const auto &[parameter, field] : checked.publishedText) {
        out.number(parameter);
        out.text(field);
      }
      out.number(checked.callables.size());
      for (const auto &entry : checked.callables)
        out.text(entry);
    }
    for (const auto *rows : {&unit.constants, &unit.lineConstants}) {
      out.number(rows->size());
      for (const auto &[at, used] : *rows) {
        out.number(at);
        out.text(used.first);
        out.number(used.second);
      }
    }
    out.number(unit.declarationReaders.size());
    for (const auto &[position, reader] : unit.declarationReaders) {
      out.number(position);
      out.number(reader.first);
      out.text(reader.second);
    }
    out.number(unit.statics.size());
    for (const auto &variable : unit.statics) {
      out.number(variable.start);
      out.number(variable.end);
      out.number(static_cast<std::uint64_t>(variable.line));
      out.text(variable.name);
      out.text(variable.qualifiedName);
      out.text(variable.function);
      out.number(variable.threadLocal);
      out.number(variable.text);
      out.number(variable.initializer.size());
      for (const auto &use : variable.initializer)
        out.text(use);
    }
    out.text(unit.text);
    out.number(unit.proceduralSourceGroups.size());
    for (const auto offset : unit.proceduralSourceGroups)
      out.number(offset);
    out.number(unit.bodies.size());
    for (const auto &body : unit.bodies) {
      out.number(body.name);
      out.number(body.checked.requiresCThreadRuntime);
      out.text(body.checked.borrowContract);
      out.number(body.checked.nativeEntry);
      out.number(static_cast<unsigned>(body.recheck));
      out.number(body.constant);
    }
    out.number(unit.indexedUses);
    if (!unit.indexedUses)
      continue;
    out.number(unit.functionUses.size());
    for (const auto &[name, rows] : unit.functionUses) {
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
  const auto writeBody = [&](const BodyName &body) {
    out.number(body.first);
    out.text(body.second);
  };
  const auto writeCode = [&](const CodeSources &code) {
    out.number(code.size());
    for (const auto &[path, position] : code) {
      out.text(path);
      out.number(position);
    }
  };
  // Many bodies use the same storage.
  std::map<std::string_view, std::size_t> storageRows;
  for (const auto &[body, row] : bodies_)
    for (const auto &use : row.lifecycle.storage)
      storageRows.emplace(use, 0);
  for (const auto &[identity, row] : functions_)
    for (const auto &use : row.storage)
      storageRows.emplace(use, 0);
  out.number(storageRows.size());
  for (std::size_t next = 0; auto &[use, index] : storageRows) {
    out.text(use);
    index = next++;
  }
  const auto writeStorage = [&](const std::set<std::string> &uses) {
    out.compact(uses.size());
    for (const auto &use : uses)
      out.compact(storageRows.at(use));
  };
  out.text(initializerSymbol_);
  out.text(startupSymbol_);
  out.number(bodies_.size());
  for (const auto &[body, row] : bodies_) {
    writeBody(body);
    out.text(row.symbol);
    out.number(row.raises);
    out.text(row.source.first);
    out.number(row.source.second);
    out.number(row.testSelector.has_value());
    if (row.testSelector)
      out.text(*row.testSelector);
    out.text(row.lifecycle.facts);
    out.text(row.lifecycle.contract);
    out.text(row.lifecycle.refusal);
    writeStorage(row.lifecycle.storage);
    if (!row.lifecycle.contract.empty()) {
      out.text(row.lifecycle.retention);
      writeCode(row.lifecycle.code);
      out.text(encodeRegionRelations(row.lifecycle.relations));
    }
  }
  out.number(functions_.size());
  for (const auto &[identity, row] : functions_) {
    out.text(identity);
    out.text(row.facts);
    out.text(row.contract);
    out.text(row.refusal);
    out.number(row.mayRaiseDefinedFailure);
    writeStorage(row.storage);
    out.text(row.retention);
    writeCode(row.code);
    out.number(row.once.size());
    for (const auto index : row.once)
      out.number(index);
    out.text(encodeRegionRelations(row.relations));
  }
  out.number(data_.storage.size());
  for (const auto &datum : data_.storage) {
    out.text(datum.file);
    out.text(datum.function);
    out.text(datum.name);
    out.text(datum.facts);
    out.number(datum.symbol);
  }
  out.text(data_.initializers);
  out.number(data_.dispatch.size());
  for (const auto &[type, table] : data_.dispatch) {
    out.text(type);
    out.text(table);
  }
  out.number(base_.state.size());
  for (const auto &symbol : base_.state)
    out.text(symbol);
  out.number(base_.shared.size());
  for (const auto &[datum, symbol] : base_.shared) {
    out.number(datum);
    out.text(symbol);
  }
  out.number(polymorphic_.size());
  for (const auto &[identity, owned] : polymorphic_) {
    out.text(identity);
    out.number(owned);
  }
  const auto writeInventory =
      [&](const std::optional<ApplicationInventory> &inventory) {
        out.number(inventory.has_value());
        if (!inventory)
          return;
        out.number(inventory->implementations.size());
        for (const auto &[view, entries] : inventory->implementations) {
          out.text(view);
          out.number(entries.size());
          for (const auto &[type, facts] : entries) {
            out.text(type);
            out.number((facts.borrowFree ? 1U : 0U) |
                       (facts.privateCleanup ? 2U : 0U));
            for (const auto *views : {&facts.holds, &facts.destroys}) {
              out.compact(views->size());
              for (const auto &used : *views)
                out.text(used);
            }
          }
        }
        out.compact(inventory->cleanups.size());
        for (const auto &[view, cleanup] : inventory->cleanups) {
          out.text(view);
          out.text(cleanup);
        }
      };
  writeInventory(inventory_);
  out.number(diagnosticSuffixPresent_);
  writeInventory(diagnosticInventory_);
  out.number(demandGraph_ ? 1 : demandGraphTooLarge_ ? 2 : 0);
  if (demandGraph_) {
    // Thousands of declarations share each source path.
    std::map<std::string_view, std::size_t> paths;
    for (const auto &root : demandGraph_->roots)
      if (root.source)
        paths.emplace(root.source->source, 0);
    out.number(paths.size());
    std::size_t nextPath = 0;
    for (auto &[path, index] : paths) {
      out.text(path);
      index = nextPath++;
    }
    out.number(demandGraph_->roots.size());
    for (const auto &root : demandGraph_->roots) {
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
    out.number(demandGraph_->nodes.size());
    for (const auto &node : demandGraph_->nodes) {
      out.number(static_cast<unsigned>(node.kind));
      out.text(node.identity);
      out.number((node.unresolvedOwner ? 1U : 0U) | (node.fixedBody ? 2U : 0U));
      out.text(node.shape);
    }
    out.number(demandGraph_->edges.size());
    for (const auto &edge : demandGraph_->edges) {
      out.compact(edge.from);
      out.compact(edge.to);
      out.compact(static_cast<unsigned>(edge.phase));
    }
  }
  out.number(startsThreads_);
  out.number(static_cast<unsigned>(packageSources_.all));
  out.number(packageSources_.functions.size());
  for (const auto &[path, position] : packageSources_.functions) {
    out.text(path);
    out.number(position);
  }
  out.number(runsTasks_);
  const auto writeFailures = [&](const FailureTable &table) {
    const auto raw = [](const auto &bytes) {
      return std::string_view(reinterpret_cast<const char *>(bytes.data()),
                              bytes.size());
    };
    out.text(raw(table.identity.bytes));
    out.text(raw(table.canonical));
    out.number(table.sites.size());
    for (const auto &site : table.sites) {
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
  };
  writeFailures(failures_);
  out.number(failuresMoved_);
  out.number(nextLayer_);
  out.number(layers_.size());
  for (const auto &[symbol, table] : layers_) {
    out.text(symbol);
    writeFailures(table);
  }
  out.number(overlays_.size());
  for (const auto &[symbol, overlay] : overlays_) {
    out.text(symbol);
    out.text(overlay.layer);
    out.text(overlay.object);
  }
  std::map<std::string_view, std::size_t> places;
  for (const auto &row : uses_.rows) {
    places.emplace(row.place.first, 0);
    for (const auto *methods : {&row.dispatches, &row.overrides})
      for (const auto &method : *methods)
        places.emplace(method.first, 0);
  }
  out.number(places.size());
  std::size_t nextPlace = 0;
  for (auto &[path, index] : places) {
    out.text(path);
    index = nextPlace++;
  }
  out.number(uses_.views.size());
  for (const auto &view : uses_.views)
    out.text(view);
  out.compact(uses_.cleanups.size());
  for (const auto &[view, cleanup] : uses_.cleanups) {
    out.compact(view);
    out.compact(cleanup.isPrivate ? 1U : 0U);
    for (const auto *rows : {&cleanup.destructors, &cleanup.views}) {
      out.compact(rows->size());
      for (const auto row : *rows)
        out.compact(row);
    }
  }
  out.number(uses_.requests.size());
  for (InstanceRequestTable::Index i = 1; i <= uses_.requests.size(); ++i)
    out.text(uses_.requests.at(i));
  out.number(uses_.rows.size());
  for (const auto &row : uses_.rows) {
    out.compact(row.request);
    out.compact(row.name.first);
    out.text(row.name.second);
    out.compact(places.at(row.place.first));
    out.compact(row.place.second);
    out.compact((row.instance ? 1U : 0U) | (row.pointers ? 2U : 0U) |
                (row.destructors ? 4U : 0U) | (row.async ? 8U : 0U) |
                (row.leavesOut ? 16U : 0U) |
                (row.unwritten.empty() ? 0U : 32U));
    if (!row.unwritten.empty()) {
      out.compact(row.unwritten.size());
      for (const auto &name : row.unwritten)
        out.text(name);
    }
    out.compact(row.creator ? *row.creator + std::size_t{1} : 0);
    if (row.creator) {
      out.compact(row.order);
      out.compact(row.number);
      out.number(row.code);
      out.compact(row.checked ? 1U : 0U);
      if (row.checked)
        writeLambda(out, *row.checked);
    }
    out.compact(row.uses.size());
    for (const auto used : row.uses)
      out.compact(used);
    out.compact(row.formed.size());
    for (const auto target : row.formed)
      out.compact(target);
    for (const auto *views : {&row.holds, &row.destroys}) {
      out.compact(views->size());
      for (const auto view : *views)
        out.compact(view);
    }
    for (const auto *methods : {&row.dispatches, &row.overrides}) {
      out.compact(methods->size());
      for (const auto &[path, position] : *methods) {
        out.compact(places.at(path));
        out.compact(position);
      }
    }
  }
  out.number(warnings_.size());
  for (const auto &row : warnings_) {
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
  out.number(objects_.size());
  for (const auto &object : objects_)
    out.text(object);
  out.text(encodeRegionLinkRecords(regionLinkInventory_, regionLinkRows_));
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
    return miss("no earlier build left a record");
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
  for (auto count = in.number(); count != 0; --count) {
    SourceName asker(in.text(), 0);
    asker.second = in.number();
    asks_[std::move(asker)] = readAsks(in);
  }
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
    for (auto count = in.number(); count != 0; --count) {
      const auto line = in.number();
      const auto kind = static_cast<unsigned>(in.number());
      unit.lineReaders.emplace(line, BodyName(kind, in.text()));
    }
    for (auto count = in.number(); count != 0; --count) {
      auto &checked = unit.checks[in.number()];
      checked.complete = in.number() != 0;
      checked.requiresCThreadRuntime = in.number() != 0;
      checked.proceduralOnly = in.number() != 0;
      if (const auto moved = in.number(); moved != 0)
        checked.movedParameter = moved - 1;
      for (auto rows = in.number(); rows != 0; --rows) {
        const auto parameter = static_cast<std::size_t>(in.number());
        checked.publishedText.emplace_back(parameter, in.text());
      }
      for (auto rows = in.number(); rows != 0; --rows)
        checked.callables.push_back(in.text());
    }
    for (auto *rows : {&unit.constants, &unit.lineConstants})
      for (auto count = in.number(); count != 0; --count) {
        const auto at = static_cast<std::size_t>(in.number());
        auto path = in.text();
        rows->emplace(at, SourceName(std::move(path), in.number()));
      }
    for (auto count = in.number(); count != 0; --count) {
      const auto position = static_cast<std::size_t>(in.number());
      const auto kind = static_cast<unsigned>(in.number());
      unit.declarationReaders.emplace(position, BodyName(kind, in.text()));
    }
    for (auto count = in.number(); count != 0; --count) {
      auto &variable = unit.statics.emplace_back();
      variable.start = in.number();
      variable.end = in.number();
      variable.line = static_cast<int>(in.number());
      variable.name = in.text();
      variable.qualifiedName = in.text();
      variable.function = in.text();
      variable.threadLocal = in.number() != 0;
      variable.text = in.number() != 0;
      for (auto uses = in.number(); uses != 0; --uses)
        variable.initializer.insert(in.text());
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
      checked.borrowContract = in.text();
      checked.nativeEntry = in.number() != 0;
      const auto value = in.number();
      if (value > static_cast<unsigned>(Recheck::Program))
        return miss("the last build is damaged");
      body.recheck = static_cast<Recheck>(value);
      body.constant = in.number() != 0;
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
  const auto readCode = [&](CodeSources &code) {
    for (auto size = in.number(); size != 0; --size) {
      auto path = in.text();
      code.emplace(std::move(path), in.number());
    }
  };
  std::vector<std::string> storageRows;
  for (auto count = in.number(); count != 0; --count)
    storageRows.push_back(in.text());
  const auto readStorage = [&](std::set<std::string> &uses) {
    for (auto count = in.compact(); count != 0; --count)
      uses.insert(storageRows.at(in.compact()));
  };
  initializerSymbol_ = in.text();
  startupSymbol_ = in.text();
  for (auto count = in.number(); count != 0; --count) {
    const auto kind = static_cast<unsigned>(in.number());
    auto &row = bodies_[BodyName(kind, in.text())];
    row.symbol = in.text();
    row.raises = in.number() != 0;
    row.source.first = in.text();
    row.source.second = in.number();
    if (in.number())
      row.testSelector = in.text();
    row.lifecycle.facts = in.text();
    row.lifecycle.contract = in.text();
    row.lifecycle.refusal = in.text();
    readStorage(row.lifecycle.storage);
    if (!row.lifecycle.contract.empty()) {
      row.lifecycle.retention = in.text();
      readCode(row.lifecycle.code);
      row.lifecycle.relations = decodeRegionRelations(in.text());
    }
  }
  for (auto count = in.number(); count != 0; --count) {
    const auto identity = in.text();
    Function row;
    row.facts = in.text();
    row.contract = in.text();
    row.refusal = in.text();
    row.mayRaiseDefinedFailure = in.number() != 0;
    readStorage(row.storage);
    row.retention = in.text();
    readCode(row.code);
    for (auto size = in.number(); size != 0; --size)
      row.once.insert(in.number());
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
    const auto datum = in.number();
    base_.shared.emplace(datum, in.text());
  }
  for (auto count = in.number(); count != 0; --count) {
    const auto identity = in.text();
    polymorphic_.emplace(identity, in.number() != 0);
  }
  if (in.number()) {
    inventory_.emplace();
    for (auto count = in.number(); count != 0; --count) {
      auto &entries = inventory_->implementations[in.text()];
      for (auto size = in.number(); size != 0; --size) {
        const auto type = in.text();
        const auto facts = in.number();
        auto &row = entries[type];
        row.borrowFree = (facts & 1) != 0;
        row.privateCleanup = (facts & 2) != 0;
        for (auto *views : {&row.holds, &row.destroys})
          for (auto count = in.compact(); count != 0; --count)
            views->insert(in.text());
      }
    }
    for (auto count = in.compact(); count != 0; --count) {
      auto view = in.text();
      inventory_->cleanups.emplace(std::move(view), in.text());
    }
  }
  const auto diagnosticSuffixPresent = in.number();
  if (diagnosticSuffixPresent > 1)
    throw std::invalid_argument("invalid diagnostic suffix marker");
  diagnosticSuffixPresent_ = diagnosticSuffixPresent != 0;
  if (in.number()) {
    diagnosticInventory_.emplace();
    for (auto count = in.number(); count != 0; --count) {
      auto &entries = diagnosticInventory_->implementations[in.text()];
      for (auto size = in.number(); size != 0; --size) {
        const auto type = in.text();
        const auto facts = in.number();
        auto &row = entries[type];
        row.borrowFree = (facts & 1) != 0;
        row.privateCleanup = (facts & 2) != 0;
        for (auto *views : {&row.holds, &row.destroys})
          for (auto count = in.compact(); count != 0; --count)
            views->insert(in.text());
      }
    }
    for (auto count = in.compact(); count != 0; --count) {
      auto view = in.text();
      diagnosticInventory_->cleanups.emplace(std::move(view), in.text());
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
          static_cast<HirDemandTrace::Root::Kind>(small(
              static_cast<unsigned>(HirDemandTrace::Root::Kind::Requested))),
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
  startsThreads_ = in.number() != 0;
  const auto allSources = in.number();
  if (allSources >
      static_cast<unsigned>(PackageSourceChoice::All::InNewAnalysis))
    return miss("the last build is damaged");
  packageSources_.all = static_cast<PackageSourceChoice::All>(allSources);
  for (auto count = in.number(); count != 0; --count) {
    auto path = in.text();
    packageSources_.functions.emplace(std::move(path), in.number());
  }
  runsTasks_ = in.number() != 0;
  const auto readFailures = [&](FailureTable &table) {
    const auto identity = in.text();
    if (identity.size() != table.identity.bytes.size())
      throw std::invalid_argument("invalid failure table");
    std::ranges::copy(identity, table.identity.bytes.begin());
    const auto canonical = in.text();
    table.canonical.assign(canonical.begin(), canonical.end());
    table.sites.resize(in.number());
    for (auto &site : table.sites) {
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
  };
  readFailures(failures_);
  failuresMoved_ = in.number() != 0;
  nextLayer_ = in.number();
  for (auto count = in.number(); count != 0; --count) {
    auto symbol = in.text();
    readFailures(layers_[std::move(symbol)]);
  }
  for (auto count = in.number(); count != 0; --count) {
    auto &overlay = overlays_[in.text()];
    overlay.layer = in.text();
    overlay.object = in.text();
    if (!layers_.contains(overlay.layer))
      return miss("the last build is damaged");
  }
  std::vector<std::string> places(in.number());
  for (auto &path : places)
    path = in.text();
  uses_.views.resize(in.number());
  for (auto &view : uses_.views)
    view = in.text();
  for (auto count = in.compact(); count != 0; --count) {
    auto &cleanup = uses_.cleanups[static_cast<UseIndex>(in.compact())];
    cleanup.isPrivate = in.compact() != 0;
    for (auto *rows : {&cleanup.destructors, &cleanup.views})
      for (auto left = in.compact(); left != 0; --left)
        rows->insert(static_cast<UseIndex>(in.compact()));
  }
  for (InstanceRequestTable::Index i = 1, count = in.number(); i <= count; ++i)
    if (uses_.requests.add(in.text()) != i)
      return miss("the last build is damaged");
  uses_.rows.resize(in.number());
  users_.resize(uses_.rows.size());
  for (std::size_t i = 0; i < uses_.rows.size(); ++i) {
    auto &row = uses_.rows[i];
    row.request = static_cast<InstanceRequestTable::Index>(in.compact());
    row.name.first = static_cast<unsigned>(in.compact());
    row.name.second = in.text();
    row.place.first = places.at(in.compact());
    row.place.second = in.compact();
    const auto flags = in.compact();
    row.instance = (flags & 1) != 0;
    row.pointers = (flags & 2) != 0;
    row.destructors = (flags & 4) != 0;
    row.leavesOut = (flags & 16) != 0;
    row.async = (flags & 8) != 0;
    if ((flags & 32) != 0)
      for (auto count = in.compact(); count != 0; --count)
        row.unwritten.insert(in.text());
    if (const auto creator = in.compact()) {
      row.creator = static_cast<ApplicationUseGraph::Index>(creator - 1);
      row.order = in.compact();
      row.number = in.compact();
      row.code = in.number();
      if (in.compact())
        row.checked = std::make_shared<const CheckedLambda>(readLambda(in));
    }
    row.uses.resize(in.compact());
    for (auto &used : row.uses) {
      used = static_cast<ApplicationUseGraph::Index>(in.compact());
      users_.at(used).push_back(static_cast<ApplicationUseGraph::Index>(i));
    }
    row.formed.resize(in.compact());
    for (auto &target : row.formed) {
      target = static_cast<ApplicationUseGraph::Index>(in.compact());
      if (target >= uses_.rows.size())
        return miss("the last build is damaged");
    }
    for (auto *views : {&row.holds, &row.destroys}) {
      views->resize(in.compact());
      for (auto &view : *views) {
        view = static_cast<ApplicationUseGraph::Index>(in.compact());
        if (view >= uses_.views.size())
          return miss("the last build is damaged");
      }
    }
    for (auto *methods : {&row.dispatches, &row.overrides})
      for (auto count = in.compact(); count != 0; --count) {
        const auto &path = places.at(in.compact());
        methods->emplace(path, in.compact());
      }
    if (!row.name.second.empty())
      useRows_.emplace(row.name, i);
  }
  for (const auto &row : uses_.rows)
    if (row.creator && *row.creator >= uses_.rows.size())
      return miss("the last build is damaged");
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
                              const SourceFunction &function, Cause cause) {
  if (function.macro ||
      ((function.constructor || function.destructor) && function.constant))
    return miss("a macro or a constexpr constructor changed");
  if (!edited_.emplace(path, function.position).second)
    return true;
  pending_.emplace_back(path, function.position);
  causes_.emplace(SourceName(path, function.position), std::move(cause));
  return !function.constant || redoConstants(path, function);
}

// Whether a macro of the application may run a function. What the program of
// one uses is in no record, so its names and those of the constexpr functions
// between them say it.
bool ApplicationRecords::reachesMacro(const std::string &path,
                                      const SourceFunction &function) {
  const auto written = [](const SourceFunction &user) {
    return !user.unnamed && !user.constructor && !user.destructor &&
           !implicitlyNamed(user.name, user.method);
  };
  std::vector<std::pair<const Unit *, const SourceText *>> texts;
  bool macros = false;
  for (const auto &unit : units_)
    if (const auto *source = unit.text.empty() ? nullptr : read(unit.path)) {
      texts.emplace_back(&unit, source);
      macros |= std::ranges::any_of(source->functions, &SourceFunction::macro);
    }
  if (!macros)
    return false;
  std::set<SourceName> seen{{path, function.position}};
  std::vector<std::pair<SourceName, const SourceFunction *>> found{
      {{path, function.position}, &function}};
  while (!found.empty()) {
    const auto [now, callee] = found.back();
    found.pop_back();
    if (!written(*callee))
      return true;
    for (const auto &[unit, source] : texts) {
      // The calls that the last build resolved to other functions.
      std::set<std::size_t> others;
      if (const auto uses = unit->functionUses.find(callee->name);
          uses != unit->functionUses.end() && !redeclared_)
        for (const auto &use : uses->second)
          if (!use.target.first.empty() && placeNow(use.target) != now)
            if (const auto at = movedTo({unit->path, use.position}))
              others.insert(at->second);
      for (const auto &token : source->tokens) {
        if (token.kind != TokenKind::IDENTIFIER ||
            token.lexeme != callee->name || others.contains(token.position))
          continue;
        const auto next = std::ranges::upper_bound(
            source->functions, token.position, {}, &SourceFunction::start);
        if (next == source->functions.begin())
          continue;
        const auto &user = *std::prev(next);
        if (token.position < user.body || token.position >= user.end)
          continue;
        if (user.macro)
          return true;
        if (user.constant && seen.emplace(unit->path, user.position).second)
          found.emplace_back(SourceName(unit->path, user.position), &user);
      }
    }
  }
  return false;
}

// Whatever works out a constant by running a function must do it again. What
// only calls it as the program runs relies on what its code does, as with any
// other function.
bool ApplicationRecords::redoConstants(const std::string &path,
                                       const SourceFunction &function) {
  if (reachesMacro(path, function))
    return miss("a macro may use an edited constexpr function");
  const SourceName now(path, function.position);
  const Cause cause{
      "relies on a constant that '" + function.name + "' works out", true};
  for (const auto &unit : units_)
    for (const auto &[at, target] : unit.constants)
      if (placeNow(target) == now && !redoConstant(unit, at, cause))
        return false;
  return true;
}

// The code of `unit` that works out a constant at this place.
bool ApplicationRecords::redoConstant(const Unit &unit, std::size_t at,
                                      const Cause &cause) {
  if (unit.text.empty()) {
    // Generic code of a dependency, for a type of the application.
    const auto *text = sources_->find(unit.path);
    const auto source = text ? readSource(*text, unit.path) : std::nullopt;
    const auto *user = source ? source->around(at) : nullptr;
    if (!user || !user->generic)
      return miss("a declaration relies on a constant that an edited "
                  "function works out");
    return redoInstances({unit.path, user->position}, cause);
  }
  // Nothing if the edits changed or removed the code that it is in.
  const auto place = movedTo({unit.path, at});
  if (!place)
    return true;
  const auto *source = read(unit.path);
  if (!source)
    return miss("a file has errors");
  const auto *user = source->around(place->second);
  if (!user)
    return miss("a declaration relies on a constant that an edited "
                "function works out");
  // Its lambdas that do not work it out can stay.
  for (const auto &row : uses_.rows)
    if (row.name.first == unsigned(MirBodyKind::Lambda) && row.checked &&
        row.checked->written.path == unit.path) {
      const auto &written = row.checked->written;
      const auto creator = placeNow(outermost(row)->place);
      if (place->second == user->position
              ? creator == SourceName(unit.path, user->position)
              : written.start <= at && at < written.end)
        staleLambdas_.emplace(row.name, cause);
    }
  return edit(unit.path, *user, cause);
}

// What asks a type for the line that it, or a part of it, is declared on.
bool ApplicationRecords::redoLineReaders() {
  const Cause cause{"the line number that it reads changed"};
  const auto isMoved = [&](const SourceName &declaration) {
    if (!changedUnits_.contains(declaration.first))
      return false;
    const auto unit = std::ranges::find(units_, declaration.first, &Unit::path);
    const auto *text = sources_->find(declaration.first);
    const auto place = movedTo(declaration);
    return unit == units_.end() || !text || !place ||
           lineAt(unit->text, declaration.second) !=
               lineAt(*text, place->second);
  };
  for (const auto &unit : units_) {
    for (const auto &[position, reader] : unit.declarationReaders) {
      if (!isMoved({unit.path, position}))
        continue;
      const auto row = useRows_.find(reader);
      if (row == useRows_.end())
        return miss("code that reads the line of a declaration that moved has "
                    "no name");
      if (!redo(row->second, cause))
        return false;
    }
    for (const auto &[at, declaration] : unit.lineConstants)
      if (isMoved(declaration) && !redoConstant(unit, at, cause))
        return false;
  }
  return true;
}

bool ApplicationRecords::isOpaque(const std::string &name) const {
  return opaqueCallees_.contains(name) ||
         std::ranges::any_of(uses_.rows, [&](const auto &row) {
           return row.unwritten.contains(name);
         });
}

// Whatever uses a function must be compiled again.
bool ApplicationRecords::affect(const SourceFunction &function,
                                const Cause &cause, const std::string &path) {
  const auto &name = function.name;
  if (affected_.contains(name))
    return true;
  // Its declaration is as it was, so that each name still means what it did.
  const bool exact = !path.empty() && !redeclared_;
  const bool unwritten =
      function.unnamed || implicitlyNamed(name, function.method);
  if (function.constructor || function.destructor || function.macro ||
      (!exact && unwritten))
    return miss("functions that use an edited function cannot be found");
  if (!exact && isOpaque(name))
    return miss("a generated or implicit call uses an edited function");
  affectedNames_.emplace(name, cause);
  if (exact) {
    const SourceName now(path, function.position);
    if (!propagated_.insert(now).second)
      return true;
    // The record has every body that the last build lowered, and what each one
    // calls, also without writing its name. The names below are for the rest.
    for (UseIndex at = 0; at < uses_.rows.size(); ++at)
      if (const auto &row = uses_.rows[at]; row.place.first == path &&
                                            placeNow(row.place) == now &&
                                            !redoUsers(at, cause))
        return false;
    if (unwritten || isOpaque(name))
      for (const auto &unit : units_) {
        const auto *source = unit.text.empty() ? nullptr : read(unit.path);
        if (!source && !unit.text.empty())
          return miss("a file has errors");
        // The check of generic code itself is not lowered.
        for (std::size_t at = 0; source && at < source->functions.size(); ++at)
          if (const auto &user = source->functions[at];
              user.generic &&
              !edit(unit.path, user,
                    {"can use '" + name + "' without writing its name", false}))
            return false;
      }
  } else {
    affected_.insert(name);
  }
  for (const auto &unit : units_) {
    const auto *text = sources_->find(unit.path);
    if (!text)
      continue;
    if (unit.text.empty()) {
      // Only code that takes any type can use an application's method.
      if (!exact && function.method && contains(*text, name, true))
        return miss("a dependency may use '" + name + "'");
      continue;
    }
    // What an edited file still has is as it was, but may have moved. The rest
    // is in functions that are edited themselves.
    const bool replay = unit.indexedUses;
    const auto recorded = unit.functionUses.find(name);
    if (replay ? recorded == unit.functionUses.end() : !contains(*text, name))
      continue;

    const auto use = [&](const SourceText &source, std::size_t position,
                         bool call) {
      const auto next = std::ranges::upper_bound(source.functions, position, {},
                                                 &SourceFunction::start);
      const auto *user =
          next == source.functions.begin() ? nullptr : &*std::prev(next);
      if (user && position == user->position)
        return true;
      if (!user || position < user->body || position >= user->end)
        return miss("a declaration uses an edited function");
      // The users of a constructor work out what it keeps from this.
      if (position < user->block) {
        if (!user->initializerUses.contains(name))
          return true;
        pendingUsers_.emplace_back(SourceName(unit.path, user->position),
                                   cause);
      }
      // Code that the last build only checked is in no record of calls.
      const bool uses = call || (exact && asksFor({unit.path, user->position},
                                                  {path, function.position}));
      return edit(unit.path, *user,
                  uses ? cause
                       : Cause{"mentions the name '" + name + "'", false});
    };
    if (!replay) {
      const auto *source = read(unit.path);
      if (!source)
        return miss("a file has errors");
      for (const auto &token : source->tokens)
        if (token.kind == TokenKind::IDENTIFIER && token.lexeme == name &&
            token.position >= source->moduleEnd &&
            !use(*source, token.position, false))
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
      const auto now = movedTo({unit.path, row.position});
      if (now && !use(*source, now->second, exact && !file.empty()))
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
  return affect(function,
                {"the declaration of '" + function.name + "' changed", true});
}

void ApplicationRecords::restore(const Unit &unit, const Body &body,
                                 std::size_t position) {
  const SourceName name(unit.path, position);
  checked_.emplace(name, body.checked);
  if (body.constant)
    constants_.insert(name);
  if (body.recheck != Recheck::Compare)
    unrecorded_.emplace(name, body.recheck);
}

std::optional<SourceChange>
ApplicationRecords::findEdits(const Unit &unit, const std::string &after) {
  const auto before =
      readSource(unit.text, unit.path, unit.proceduralSourceGroups);
  const auto *now = read(unit.path);
  if (!before || !now)
    return miss("a file has errors"), std::nullopt;
  auto change = compareSources(*before, unit.text, *now, after);
  if (!change)
    return miss("code outside functions changed"), std::nullopt;
  for (const auto position : change->initializers)
    pendingUsers_.emplace_back(
        SourceName(unit.path, position),
        Cause{"what a constructor that it uses initializes changed", true});
  if (testSuite_ && (!change->added.empty() || !change->removed.empty()))
    return miss("a declaration in the test suite changed"), std::nullopt;
  for (const auto &body : unit.bodies)
    if (const auto found = change->kept.find(body.name);
        found != change->kept.end())
      restore(unit, body, found->second);
  // The entry of a test suite is written after the end of its source.
  if (testSuite_)
    change->moved.push_back(
        {.start = unit.text.size(),
         .end = std::numeric_limits<std::size_t>::max(),
         .lines = std::ranges::count(after, '\n') -
                  std::ranges::count(unit.text, '\n'),
         .bytes = static_cast<std::ptrdiff_t>(after.size()) -
                  static_cast<std::ptrdiff_t>(unit.text.size())});
  for (auto &row : change->moved) {
    row.logicalSource = unit.logicalName;
    if (row.lines != 0)
      moved_.push_back(row);
  }
  // Code that asks for its line has it built in. It can be anywhere on it.
  for (const auto &[end, reader] : unit.lineReaders) {
    const auto before =
        end == 0 ? std::string::npos : unit.text.rfind('\n', end - 1);
    const auto start = before == std::string::npos ? 0 : before + 1;
    if (std::ranges::any_of(change->moved, [&](const auto &row) {
          return row.lines != 0 && row.start <= end && start < row.end;
        }))
      movedReaders_.insert(reader);
  }
  for (const auto position : change->respaced)
    respaced_.emplace(unit.path, position);
  kept_[unit.path] = std::move(change->kept);
  remains_[unit.path] = std::move(change->moved);
  return change;
}

// Asks where the users of each edit are now, in any file.
bool ApplicationRecords::redoEdits(const std::string &path,
                                   const SourceChange &change) {
  const auto *now = read(path);
  for (const auto position : change.edited)
    if (!edit(path, *now->find(position)))
      return false;
  for (const auto &function : change.added) {
    added_.emplace(path, function.position);
    if (!redeclare(function) || !edit(path, function))
      return false;
  }
  for (const auto &function : change.removed) {
    removed_.emplace(path, function.position);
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
    if (!inputs.sourceValid ||
        !std::ranges::all_of(inputs.diagnostics, isRecordable) || !read())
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
      return miss("an embedded file changed");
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
    for (auto &unit : units_)
      unit.regionLinkSourceDigest.clear();
  }
  std::vector<SourceChange> edits;
  for (const auto &[i, text] : changed) {
    auto found = findEdits(units_[i], *text);
    if (!found)
      return false;
    edits.push_back(std::move(*found));
  }
  for (std::size_t i = 0; i < changed.size(); ++i)
    if (!redoEdits(units_[changed[i].first].path, edits[i]))
      return false;
  for (const auto &reader : movedReaders_) {
    const auto row = useRows_.find(reader);
    if (row == useRows_.end())
      return miss("code that reads its own line number moved");
    if (!redo(row->second, {"the line number that it reads changed"}))
      return false;
  }
  if (!redoLineReaders())
    return false;
  // The last build lists the line of each await.
  for (const auto &row : uses_.rows)
    if (const auto file = remains_.find(row.place.first);
        row.async && file != remains_.end() &&
        (respaced_.contains(row.place) ||
         std::ranges::any_of(file->second, [&](const MovedSource &part) {
           return part.lines != 0 && part.start <= row.place.second &&
                  row.place.second < part.end;
         })))
      return miss("an async function moved");
  if (!expandPending())
    return false;
  regionLinkInputsCurrent_ = changed.empty() && linkSourcesCurrent;
  return true;
}

// Close over known misses before spending a frontend pass discovering each
// one. Never infer a hit here: the fresh comparison remains authoritative.
// On the last widening step, close the remaining caller graph in one
// worklist traversal. edit() queues each source body at most once.
bool ApplicationRecords::expandPending(bool closeCallers) {
  while (!pending_.empty() || !pendingUsers_.empty()) {
    if (!pendingUsers_.empty()) {
      const auto [name, cause] = std::move(pendingUsers_.back());
      pendingUsers_.pop_back();
      for (UseIndex at = 0; at < uses_.rows.size(); ++at)
        if (const auto &row = uses_.rows[at]; row.place.first == name.first &&
                                              placeNow(row.place) == name &&
                                              !redoUsers(at, cause))
          return false;
      continue;
    }
    const auto name = std::move(pending_.back());
    pending_.pop_back();
    const auto &[path, position] = name;
    const auto *source = read(path);
    const auto *function = source ? source->find(position) : nullptr;
    if (!function)
      return miss("an edited function cannot be found");
    if (function->generic && !redoInstances(name, causes_.at(name)))
      return false;
    const auto found = unrecorded_.find(name);
    if (found == unrecorded_.end() && !closeCallers)
      continue;
    if (found != unrecorded_.end() && found->second == Recheck::Program)
      return miss("the entry has no reusable facts");
    // Only the entry itself is a terminal caller. The final pass still
    // compares its recorded failure contract and every dispatch target.
    if (closeCallers && function->name == "main" && !function->method)
      continue;
    const Cause cause =
        closeCallers
            ? Cause{"calls into the closure of an edit that spread too far",
                    false}
            : Cause{"uses '" + function->name +
                        "', whose facts were not recorded",
                    false};
    for (UseIndex at = 0; at < uses_.rows.size(); ++at)
      if (const auto &row = uses_.rows[at]; row.place.first == path &&
                                            placeNow(row.place) == name &&
                                            !redoUsers(at, cause))
        return false;
  }
  return true;
}

bool ApplicationRecords::wasEdited(const std::string &path, std::size_t at) {
  if (edited_.contains({path, at}))
    return true;
  const auto first = edited_.lower_bound({path, 0});
  if (first == edited_.end() || first->first != path)
    return false;
  const auto *source = read(path);
  return source && std::ranges::any_of(
                       source->functions, [&](const SourceFunction &function) {
                         return function.body <= at && at < function.end &&
                                edited_.contains({path, function.position});
                       });
}

const ApplicationRecords::Cause *
ApplicationRecords::mentions(const std::set<std::string> &names) const {
  for (const auto &[name, cause] : affectedNames_)
    if (names.contains(name))
      return &cause;
  return nullptr;
}

std::set<ApplicationRecords::UseIndex>
ApplicationRecords::lineReadingLambdas() const {
  std::set<UseIndex> result;
  for (const auto &unit : units_)
    for (const auto &[line, reader] : unit.lineReaders)
      if (const auto row = useRows_.find(reader); row != useRows_.end())
        for (auto at = std::optional(row->second);
             at && uses_.rows[*at].name.first == unsigned(MirBodyKind::Lambda);
             at = uses_.rows[*at].creator)
          result.insert(*at);
  return result;
}

std::set<ApplicationRecords::UseIndex>
ApplicationRecords::keepableLambdas() const {
  const auto isLambda = [&](UseIndex at) {
    return uses_.rows[at].name.first == unsigned(MirBodyKind::Lambda);
  };
  // One in another is only made by lowering the other.
  std::set<UseIndex> lowered;
  const auto lower = [&](std::optional<UseIndex> at) {
    while (at && isLambda(*at) && lowered.insert(*at).second)
      at = uses_.rows[*at].creator;
  };
  const auto lowerNamed = [&](const std::string &identity) {
    if (const auto row =
            useRows_.find({unsigned(MirBodyKind::Lambda), identity});
        row != useRows_.end())
      lower(row->second);
  };
  for (const auto &[name, cause] : staleLambdas_)
    lowerNamed(name.second);
  for (UseIndex at = 0; at < uses_.rows.size(); ++at)
    if (const auto &row = uses_.rows[at];
        isLambda(at) &&
        (row.async || (row.checked && mentions(row.checked->written.names))))
      lower(at);
  std::set<UseIndex> result;
  for (UseIndex at = 0; at < uses_.rows.size(); ++at) {
    const auto &row = uses_.rows[at];
    if (!isLambda(at) || !row.checked || !row.creator || lowered.contains(at))
      continue;
    const auto body = bodies_.find(row.name);
    if (body == bodies_.end() || body->second.lifecycle.contract.empty())
      continue;
    const auto *creator = outermost(row);
    if (const auto place = placeNow(creator->place);
        place && (edited_.contains(*place) ||
                  (creator->instance && stale_.contains(creator->name))))
      result.insert(at);
  }
  return result;
}

// An edited function no longer has the lambdas that its last build had in them.
bool ApplicationRecords::isKeptLambda(const BodyName &body) const {
  auto row = useRows_.find(body);
  if (row == useRows_.end())
    return false;
  for (auto at = std::optional(row->second); at; at = uses_.rows[*at].creator)
    if (keptLambdas_.contains(uses_.rows[*at].name))
      return true;
  return false;
}

bool ApplicationRecords::matchLambdas(const FrontendResult &built,
                                      const PersistentInstanceIdentities &ids,
                                      PackageInstanceKeys &keys) {
  keptLambdas_.clear();
  keptText_.clear();
  bool same = true;
  const auto regiven = regivenLambdas(built.mir);
  auto declared = declaredLambdas();
  for (const auto &row : built.hir.lambdaInstances()) {
    if (!row.bodyOmitted)
      continue;
    const auto *info = built.hir.lambdaCheck(row.id);
    const auto &kept = *info->kept;
    const BodyName name(unsigned(MirBodyKind::Lambda), kept.identity);
    if (!row.source) {
      if (ids.lambdas[row.id - 1] == kept.identity &&
          keys.lambda(row.id) == kept.contract)
        declared.erase(useRows_.at(name));
      continue;
    }
    if (ids.lambdas[row.id - 1] != kept.identity ||
        keys.lambda(row.id) != kept.contract || regiven.contains(row.id) ||
        !keptLambdas_.insert(name).second) {
      staleLambdas_.emplace(name, Cause{"what it captures changed"});
      same = false;
      continue;
    }
    const auto &then = kept.written;
    const auto &now = *info->written;
    const auto unit = std::ranges::find(units_, then.path, &Unit::path);
    // What follows a token moves with it.
    std::map<std::size_t, MovedSource> tokens;
    for (std::size_t at = 0; at < then.tokens.size(); ++at) {
      const auto &from = then.tokens[at], &to = now.tokens.at(at);
      tokens.emplace(
          from.start,
          MovedSource{.logicalSource = unit == units_.end() ? std::string()
                                                            : unit->logicalName,
                      .start = from.start,
                      .end = then.end,
                      .lines = to.line - from.line,
                      .bytes = static_cast<std::ptrdiff_t>(to.start) -
                               static_cast<std::ptrdiff_t>(from.start)});
    }
    auto &parts = keptText_[then.path];
    const auto first = parts.size();
    for (auto &[start, part] : tokens) {
      if (parts.size() != first) {
        if (parts.back().lines == part.lines &&
            parts.back().bytes == part.bytes)
          continue;
        parts.back().end = start;
      }
      parts.push_back(std::move(part));
    }
  }
  for (const auto at : declared)
    undeclarable_.insert(uses_.rows[at].name);
  return same && declared.empty();
}

std::shared_ptr<const LambdaNames> ApplicationRecords::lambdaNames() const {
  std::map<std::string_view, std::map<std::size_t, LambdaNames::Row>> bodies;
  for (const auto &row : uses_.rows)
    if (row.creator && row.order)
      if (const auto &creator = uses_.rows[*row.creator].name;
          demandKind(creator.first) ||
          creator.first == unsigned(MirBodyKind::Lambda))
        bodies[creator.second].emplace(row.order,
                                       LambdaNames::Row{row.code, row.number});
  auto result = std::make_shared<LambdaNames>();
  for (const auto &[body, rows] : bodies)
    if (!body.empty())
      for (const auto &[order, row] : rows)
        result->bodies[std::string(body)].push_back(row);
  return result;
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
  auto requested = std::make_shared<ApplicationInstanceRequests>();
  for (const auto &[name, cause] : stale_)
    if (const auto at = useRows_.find(name); at != useRows_.end())
      if (const auto &row = uses_.rows[at->second]; row.request)
        if (auto place = placeNow(row.place))
          requested->rows.push_back(
              {std::move(*place),
               requested->table.adopt(uses_.requests, row.request)});
  result->requested = std::move(requested);
  result->lambdaNames = lambdaNames();
  const auto keepable = keepableLambdas();
  const auto readsLine = lineReadingLambdas();
  const auto partial = leavingOut();
  const auto exported = [&](const Defined &row) {
    const auto &lifecycle = row.lifecycle;
    if (!row.raises)
      result->unfailing.insert(lifecycle.contract);
    result->symbols.insert(lifecycle.contract);
    result->definitions.emplace(lifecycle.contract, row.symbol);
    if (!lifecycle.storage.empty())
      result->accesses.emplace(lifecycle.contract, lifecycle.storage);
    if (!lifecycle.retention.empty())
      result->retentions.emplace(lifecycle.contract, lifecycle.retention);
    result->relations.emplace(lifecycle.contract, lifecycle.relations);
  };
  auto lambdas = std::make_shared<ApplicationLambdas>();
  lambdas->results = uses_.requests;
  const auto recorded = [&](UseIndex at) {
    const auto &row = uses_.rows[at];
    const auto &body = bodies_.at(row.name);
    auto checked = *row.checked;
    checked.code = row.code;
    checked.identity = row.name.second;
    checked.contract = body.lifecycle.contract;
    checked.readsLine = readsLine.contains(at);
    checked.leavesOut = partial.contains(at);
    checked.asks = asksNow(checked.asks);
    exported(body);
    return std::make_shared<const CheckedLambda>(std::move(checked));
  };
  for (const auto at : keepable)
    lambdas->functions[*placeNow(outermost(uses_.rows[at])->place)].push_back(
        recorded(at));
  for (const auto at : declaredLambdas()) {
    auto row = std::make_shared<CheckedLambda>(*recorded(at));
    const auto *creator = outermost(uses_.rows[at]);
    const auto add = [&](const SourceName &place) {
      if (auto now = ownUnit(place.first) ? placeNow(place) : std::nullopt)
        row->sources.insert(*std::move(now));
    };
    add(creator->place);
    if (const auto body = bodies_.find(creator->name); body != bodies_.end())
      std::ranges::for_each(body->second.lifecycle.code, add);
    if (creator->name.first == unsigned(MirBodyKind::Function))
      if (const auto function = functions_.find(creator->name.second);
          function != functions_.end())
        std::ranges::for_each(function->second.code, add);
    lambdas->declared.push_back(std::move(row));
  }
  for (auto &[place, rows] : lambdas->functions)
    std::ranges::stable_sort(rows, {}, [](const auto &row) {
      return std::tie(row->written.path, row->written.start);
    });
  result->lambdas = std::move(lambdas);
  result->asks = asksNow(asks_);
  result->startsThreads = startsThreads_;
  result->inventoryKnown = inventory_.has_value();
  if (inventory_)
    result->implementations = inventory_->implementations;
  for (const auto &[view, cleanup] : uses_.cleanups) {
    auto &row = result->viewCleanups[uses_.views[view]];
    for (const auto at : cleanup.destructors) {
      const auto &name = uses_.rows[at].name;
      const auto body = bodies_.find(name);
      // A package has only destructors that do nothing outside the object.
      // Unknown if it is empty.
      row.known &= !name.second.empty();
      row.destructors.emplace(name.second,
                              body == bodies_.end() ? "complete"
                              : stale_.contains(name)
                                  ? std::string()
                                  : body->second.lifecycle.retention);
    }
    for (const auto nested : cleanup.views)
      row.views.insert(uses_.views[nested]);
  }
  result->diagnosticInventoryKnown = diagnosticInventory_.has_value();
  result->diagnosticSuffixPresent = diagnosticSuffixPresent_;
  if (diagnosticInventory_)
    result->diagnosticImplementations = diagnosticInventory_->implementations;
  if (demandGraph_)
    result->applicationDemands =
        std::make_shared<const ApplicationDemandGraph>(*demandGraph_);
  for (const auto &target : pointerTargets()) {
    result->pointerTargets.emplace(target, storageOf(target));
  }
  std::map<std::string, CheckedPackageFunctions> checked;
  for (const auto &unit : units_)
    if (!unit.text.empty())
      checked[unit.path];
  // A constant may run a constexpr function, which takes its body.
  for (const auto &[name, row] : checked_)
    if (!edited_.contains(name) && !constants_.contains(name))
      checked[name.first].emplace(name.second, row);
  for (auto &[path, rows] : checked)
    result->checked.emplace(
        path, std::make_shared<const CheckedPackageFunctions>(std::move(rows)));
  for (const auto &unit : units_)
    if (auto rows = checksNow(unit);
        std::erase_if(rows,
                      [](const auto &row) { return !row.second.complete; }),
        !rows.empty())
      result->bodies.emplace(
          unit.path, std::make_shared<const CheckedBodies>(std::move(rows)));
  for (const auto &unit : units_)
    if (auto rows = staticsNow(unit); !rows.empty())
      result->statics.emplace(unit.path, std::move(rows));
  for (const auto &[identity, row] : functions_) {
    if (row.contract.empty() ||
        stale_.contains({unsigned(MirBodyKind::Function), identity}) ||
        bodies_.at({unsigned(MirBodyKind::Function), identity}).testSelector)
      continue;
    if (!row.mayRaiseDefinedFailure)
      result->unfailing.insert(row.contract);
    result->symbols.insert(row.contract);
    result->definitions.emplace(row.contract, row.symbol);
    if (!row.storage.empty())
      result->accesses.emplace(row.contract, row.storage);
    if (!row.retention.empty())
      result->retentions.emplace(row.contract, row.retention);
    if (!row.once.empty())
      result->once.emplace(row.contract, row.once);
    result->relations.emplace(row.contract, row.relations);
  }
  for (UseIndex at = 0; at < uses_.rows.size(); ++at) {
    const auto &row = uses_.rows[at];
    if (!demandKind(row.name.first) || row.instance ||
        stale_.contains(row.name))
      continue;
    const auto place = placeNow(row.place);
    auto uses = storageOf(row.name);
    if (partial.contains(at))
      uses.emplace(ApplicationStorageNames::anyStorage);
    if (place && !edited_.contains(*place))
      result->storageAt.emplace(*place, std::move(uses));
  }
  for (const auto &[name, row] : bodies_) {
    if (!row.lifecycle.contract.empty() && !stale_.contains(name) &&
        name.first != unsigned(MirBodyKind::Lambda))
      exported(row);
  }
  return result;
}

std::optional<LlvmReplacement>
ApplicationRecords::replacement(const FrontendResult &built,
                                bool closeCallers) {
  changedFacts_.clear();
  if (!firstInventory_)
    firstInventory_ = inventory_;
  if (!firstDiagnosticInventory_)
    firstDiagnosticInventory_ = diagnosticInventory_;
  widened_ = false;
  if (built.diagnosticInventoryMissing)
    return miss("what its uncalled functions create is not known"),
           std::nullopt;
  if (testSuite_ && built.testCases != testCases_)
    return miss("the test catalog changed"), std::nullopt;
  if (!std::ranges::includes(macroInputs_,
                             observedMacroInputs(built.sourceGraph)))
    return miss("a procedural macro file input changed"), std::nullopt;
  const auto &hir = built.hir;
  const auto ids = persistentInstanceIdentities(built.semantics, hir);
  base_.bodies.clear();
  LlvmReplacement result{.base = &base_,
                         .failures = &failures_,
                         .movedBefore = failuresMoved_,
                         .moved = moved_,
                         .layer = "__gti_failure_artifact." +
                                  std::to_string(nextLayer_)};
  for (const auto &[symbol, table] : layers_)
    result.layers.emplace_back(symbol, &table);
  std::set<BodyName> compiled;
  std::map<std::pair<MirBodyKind, std::size_t>, bool> raised;
  const auto match = [&](MirBodyKind kind, std::size_t owner,
                         const std::vector<std::string> &names, bool changed) {
    if (changed)
      result.bodies.emplace(kind, owner);
    if (owner > names.size() || names[owner - 1].empty())
      return;
    BodyName name(unsigned(kind), names[owner - 1]);
    if (const auto found = bodies_.find(name); found != bodies_.end()) {
      if (!isUncompiled(found->second.symbol))
        base_.bodies.emplace(std::pair(kind, owner), found->second.symbol);
      raised.emplace(std::pair(kind, owner), found->second.raises);
    }
    if (!base_.bodies.contains({kind, owner}))
      result.names.emplace(std::pair(kind, owner), addedSymbol(name));
    if (changed)
      compiled.insert(std::move(name));
  };
  const auto wasEdited = [&](const auto *declaration) {
    return declaration &&
           this->wasEdited(std::string(declaration->name().source.text()),
                           declaration->name().position);
  };
  // An instance has the code in it that its types name.
  PackageInstanceKeys keys(built.semantics, hir, true);
  if (!matchLambdas(built, ids, keys)) {
    // The functions around the others are redone.
    if (!undeclarable_.empty())
      for (const auto &[name, cause] : std::map(stale_))
        if (const auto row = useRows_.find(name);
            row != useRows_.end() && uses_.rows[row->second].request &&
            !redoCreators(row->second))
          return std::nullopt;
    widened_ = true;
    return std::nullopt;
  }
  for (const auto &[path, parts] : keptText_)
    for (const auto &part : parts)
      if (part.lines != 0)
        result.moved.push_back(part);
  keys.ignoreKeptLambdas();
  const auto edits = [&](const std::optional<CodeSources> &code) {
    return !code || std::ranges::any_of(*code, [&](const SourceName &name) {
      return this->wasEdited(name.first, name.second);
    });
  };
  const auto isStale = [&](MirBodyKind kind,
                           const std::vector<std::string> &names,
                           std::size_t owner) {
    return owner && owner <= names.size() &&
           stale_.contains({unsigned(kind), names[owner - 1]});
  };
  for (const auto &row : hir.classInstances()) {
    const bool changed = edits(applicationCode(keys, row));
    for (const auto kind :
         {MirBodyKind::FieldInitializers, MirBodyKind::StaticFieldInitializers})
      match(kind, row.id, ids.classes,
            changed || isStale(kind, ids.classes, row.id));
  }
  ApplicationBodyIds edited;
  std::set<HirFunctionInstanceId> generatedTests;
  for (const auto &row : hir.functionInstances()) {
    if (row.bodyOmitted)
      continue;
    bool changed = edits(applicationCode(keys, hir, row));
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
    } else if (wasEdited(row.source) ||
               isStale(MirBodyKind::Function, ids.functions, row.id)) {
      changed = true;
      edited.functions.insert(row.id);
    }
    match(MirBodyKind::Function, row.id, ids.functions, changed);
  }
  for (const auto &row : hir.constructorInstances()) {
    if (row.bodyOmitted)
      continue;
    const bool changed =
        wasEdited(row.source) ||
        isStale(MirBodyKind::Constructor, ids.constructors, row.id);
    if (changed)
      edited.constructors.insert(row.id);
    match(MirBodyKind::Constructor, row.id, ids.constructors,
          changed || edits(applicationCode(keys, hir, row)));
  }
  for (const auto &row : hir.destructorInstances()) {
    if (row.bodyOmitted)
      continue;
    const bool changed =
        wasEdited(row.source) ||
        isStale(MirBodyKind::Destructor, ids.destructors, row.id);
    if (changed)
      edited.destructors.insert(row.id);
    match(MirBodyKind::Destructor, row.id, ids.destructors,
          changed || edits(applicationCode(
                         keys, hir.classInstances()[row.owner - 1])));
  }
  // A lambda's creator lowers it again.
  std::set<HirLambdaId> staleLambdas;
  const auto creates = [&](const HirBody &body) {
    for (const auto &value : body.values)
      if (value.kind == HirValueKind::Lambda && value.lambdaTarget &&
          !hir.lambdaInstances()[*value.lambdaTarget - 1].bodyOmitted)
        staleLambdas.insert(*value.lambdaTarget);
  };
  for (const auto id : edited.functions)
    creates(hir.functionInstances()[id - 1].body);
  for (const auto id : edited.constructors)
    creates(hir.constructorInstances()[id - 1].body);
  for (const auto id : edited.destructors)
    creates(hir.destructorInstances()[id - 1].body);
  for (std::size_t before = 0; before != staleLambdas.size();) {
    before = staleLambdas.size();
    for (const auto id : std::vector(staleLambdas.begin(), staleLambdas.end()))
      creates(hir.lambdaInstances()[id - 1].body);
  }
  for (const auto &row : hir.lambdaInstances()) {
    const std::vector<SemanticType> own{row.type};
    const std::vector<SemanticType> *const lists[]{&own};
    match(MirBodyKind::Lambda, row.id, ids.lambdas,
          !row.bodyOmitted &&
              (staleLambdas.contains(row.id) || edits(keys.sourcesOf(lists))));
  }

  for (const auto &row : built.mir.classInstances())
    if (const auto found = polymorphic_.find(ids.classes[row.id - 1]);
        row.polymorphic && found != polymorphic_.end())
      (found->second ? result.owned : result.unowned).insert(row.id);
  result.baseRunsTasks = runsTasks_;
  // The code that initializes the program and that starts it. Its callers are
  // in no record, so both are redone together.
  const auto redoStart = [&] {
    const auto &plan = built.mir.hostedStartupPlan();
    if (!plan || startupSymbol_.empty())
      return false;
    const auto redone = [&](MirBodyKind kind, std::size_t owner,
                            const std::string &symbol) {
      if (symbol.empty())
        return;
      base_.bodies.emplace(std::pair(kind, owner), symbol);
      result.bodies.emplace(kind, owner);
    };
    redone(MirBodyKind::Module, 0, initializerSymbol_);
    redone(MirBodyKind::HostedStartup, plan->entry, startupSymbol_);
    return true;
  };
  if (built.mir.requiresCThreadRuntime() && !startsThreads_ && !redoStart())
    return miss("the program's entry changed"), std::nullopt;

  // An instance that names a lambda is gone with it. The program was asked for
  // all others.
  const std::set<std::string_view> lambdas(ids.lambdas.begin(),
                                           ids.lambdas.end());
  std::set<BodyName> gone;
  for (const auto &[name, cause] : stale_) {
    if (!bodies_.contains(name) || compiled.contains(name))
      continue;
    const auto row = useRows_.find(name);
    const auto request =
        row == useRows_.end() ? 0 : uses_.rows[row->second].request;
    if (!request || std::ranges::all_of(uses_.requests.closures(request),
                                        [&](const auto &lambda) {
                                          return lambdas.contains(lambda);
                                        })) {
      return miss("a generic instance that uses an edited function was not "
                  "found again"),
             std::nullopt;
    }
    gone.insert(name);
  }

  // Everything that an edited function was compiled to must be replaced.
  for (const auto &[name, row] : bodies_) {
    if (compiled.contains(name) || gone.contains(name))
      continue;
    if (row.testSelector)
      return miss("the generated test entry or case changed"), std::nullopt;
    if (row.source.first.empty() || isUncompiled(row.symbol))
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
  const auto before = edited_.size() + stale_.size();
  bool holds = true;
  const auto affectUsers = [&](const FunctionDecl &declaration, bool known) {
    const std::string path = declaration.name().source.text();
    const auto *source = read(path);
    const auto *function =
        source ? source->find(declaration.name().position) : nullptr;
    if (!function)
      return miss("an edited function cannot be found");
    const auto changed =
        factChanged("check " + path + ":" + std::to_string(function->position),
                    "what '" + function->name + "' does changed");
    if (affected_.contains(function->name) ||
        propagated_.contains({path, function->position}))
      return true;
    holds = false;
    return affect(*function,
                  known ? changed
                        : Cause{"uses '" + function->name +
                                    "', whose facts are not known",
                                false},
                  path);
  };
  // Whose address the program takes: in the bodies that it omits, and in those
  // that it lowered.
  auto targets = pointerTargets();
  auto wanted = edited;
  for (const auto &row : built.applicationUses->rows)
    for (const auto target : row.formed) {
      const auto &name = built.applicationUses->rows[target].name;
      targets.insert(name);
      if (name.first == unsigned(MirBodyKind::Function))
        if (const auto id = std::ranges::find(ids.functions, name.second);
            id != ids.functions.end())
          wanted.functions.insert(id - ids.functions.begin() + 1);
    }
  const auto now = applicationBodies(
      built.semantics, built.sourceGraph, hir, built.mir, &wanted,
      inventory_ ? &ids : nullptr, built.omittedInventory);
  // What implements the interfaces that omitted code uses.
  bool omitted = false;
  const auto worsen = [&](std::optional<ApplicationInventory> &known,
                          const std::optional<ApplicationInventory> &found) {
    const auto changes = known && found ? known->worsen(*found) : std::nullopt;
    if (!changes)
      return miss("the dynamic call targets could not be proved unchanged");
    omitted |= changes->omitted;
    if (changes->holds.empty() && changes->destroys.empty())
      return true;
    holds = false;
    Cause cause{"what an implementation of an interface does changed"};
    for (const auto *views : {&changes->holds, &changes->destroys})
      for (const auto &view : *views)
        cause.facts.insert("view " + view);
    return redoViewUsers(*changes, cause);
  };
  if (inventory_ && !worsen(inventory_, now.inventory))
    return std::nullopt;
  if (built.reusedDiagnosticInventory
          ? !worsen(diagnosticInventory_, built.diagnosticInventory)
          : diagnosticInventory_ && now.inventory &&
                !worsen(diagnosticInventory_, now.inventory))
    return std::nullopt;
  // The code that initializes the program changes only with which of those that
  // it calls can fail.
  for (const auto &[key, before] : raised)
    if (raises(built.mir, key.first, key.second) != before)
      if (const auto *names =
              key.first == MirBodyKind::Function      ? &ids.functions
              : key.first == MirBodyKind::Constructor ? &ids.constructors
              : key.first == MirBodyKind::Destructor  ? &ids.destructors
              : key.first == MirBodyKind::Lambda      ? &ids.lambdas
                                                      : nullptr;
          names &&
          initializesWith({unsigned(key.first), (*names)[key.second - 1]}) &&
          !redoStart())
        return miss("the program's initialization uses an edited function"),
               std::nullopt;
  // The bodies that call through a pointer were checked against what the
  // targets then used.
  {
    std::set<std::string> before, after;
    for (const auto &target : pointerTargets(true)) {
      const auto uses = storageOf(target);
      before.insert(uses.begin(), uses.end());
    }
    std::map<BodyName, std::set<std::string>> changed;
    for (const auto &[id, facts] : now.functions)
      changed.emplace(
          BodyName(unsigned(MirBodyKind::Function), ids.functions[id - 1]),
          facts.storage);
    for (const auto id : edited.functions)
      changed.emplace(
          BodyName(unsigned(MirBodyKind::Function), ids.functions[id - 1]),
          std::set{std::string(ApplicationStorageNames::anyStorage)});
    for (const auto &[id, facts] : now.lambdas)
      changed.emplace(
          BodyName(unsigned(MirBodyKind::Lambda), ids.lambdas[id - 1]),
          facts.storage);
    for (const auto &target : targets) {
      const auto found = changed.find(target);
      const auto uses =
          found == changed.end() ? storageOf(target) : found->second;
      after.insert(uses.begin(), uses.end());
    }
    after.erase(std::string(ApplicationStorageNames::pointerStorage));
    const bool any =
        before.contains(std::string(ApplicationStorageNames::anyStorage));
    if (!any && !std::ranges::includes(before, after)) {
      holds = false;
      if (!redoPointerCalls(factChanged(
              "pointer", "what code called through a pointer does changed")))
        return std::nullopt;
    }
  }
  if (const auto reordered = redoReordered(built); !reordered)
    return std::nullopt;
  else if (*reordered)
    holds = false;
  const auto checks = checkedBodies(built);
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
    // Of what its native code and checks do, for the bodies that rely on it.
    const std::pair key(MirBodyKind::Function, std::size_t{id});
    const auto fails = raised.find(key);
    const bool sameFailure =
        fails == raised.end() ||
        raises(built.mir, key.first, key.second) == fails->second;
    bool same =
        !recorded ||
        (was != functions_.end() && is != now.functions.end() && sameFailure &&
         // Nothing calls the entry.
         (entry || was->second.contract == is->second.contract) &&
         sameApplicationFacts(was->second, is->second, entry));
    const bool sameBody = same;
    if (const char *trace = std::getenv("GTI_TRACE_HIR_DEMANDS");
        !same && recorded && was != functions_.end() &&
        is != now.functions.end() && trace && std::string_view(trace) == "1")
      std::fprintf(stderr, "gti facts of %s changed\n  from: %s\n  to: %s\n",
                   ids.functions[id - 1].c_str(), was->second.facts.c_str(),
                   is->second.facts.c_str());
    if (entry && (!same || !recorded)) {
      if (!recorded || !redoStart())
        return miss("the program's entry changed"), std::nullopt;
      continue;
    }
    const auto *info = built.semantics.findFunction(*row.source);
    // Of its declaration, for every check that names it.
    bool sameCheck = true;
    const auto *own = ownUnit(name.first) ? read(name.first) : nullptr;
    const auto *declared = own ? own->find(name.second) : nullptr;
    // One that is new to the program has no users that an edit left alone.
    const auto *checkedThen = declared ? checkBefore(name) : nullptr;
    const CheckedBody *checkedNow = nullptr;
    if (const auto unit = checks.find(name.first); unit != checks.end())
      if (const auto body = unit->second.find(name.second);
          body != unit->second.end())
        checkedNow = &body->second;
    if (!entry && checkedThen && checkedThen->complete && checkedNow &&
        checkedNow->complete && !generatedTests.contains(id)) {
      sameCheck = *checkedThen == *checkedNow;
      same = same && sameCheck;
    } else if (!entry && declared && declared->generic) {
      sameCheck = !checkedThen && !checkedNow;
    } else if (!entry && declared && !generatedTests.contains(id)) {
      const auto checked = checked_.find(name);
      auto after =
          info ? compiled_module::checkedFunction(*info) : std::nullopt;
      if (after && checked != checked_.end())
        after->nativeEntry = checked->second.nativeEntry;
      sameCheck =
          after && checked != checked_.end() && *after == checked->second;
      same = same && sameCheck;
    }
    // Dispatch tables call a method as it was.
    if (row.virtualMethod && !sameFailure)
      return miss("what a virtual function can do changed"), std::nullopt;
    if (!same && generatedTests.contains(id))
      return miss("what a generated test case can do changed"), std::nullopt;
    if (!sameBody) {
      holds = false;
      const bool known = was != functions_.end() && is != now.functions.end();
      const std::string called =
          info ? info->qualifiedName : row.source->name().lexeme;
      if (!redoUsers(
              {unsigned(MirBodyKind::Function), ids.functions[id - 1]},
              known ? factChanged("function " + ids.functions[id - 1],
                                  "what '" + called + "' does changed")
                    : Cause{"uses '" + called + "', whose facts are not known",
                            false}))
        return std::nullopt;
    }
    if (!sameCheck &&
        !affectUsers(*row.source, info && (checked_.contains(name) ||
                                           (checkedThen && checkedNow))))
      return std::nullopt;
  }
  const auto held = [&](const auto &editedIds, MirBodyKind kind,
                        const std::vector<std::string> &names,
                        const auto &instances, const auto &facts) {
    return std::ranges::all_of(editedIds, [&](const auto id) {
      const auto was = bodies_.find({unsigned(kind), names[id - 1]});
      const auto is = facts.find(id);
      if (was == bodies_.end())
        return true; // The program had no use of it.
      const bool known = is != facts.end() && !is->second.facts.empty() &&
                         !was->second.lifecycle.facts.empty();
      if (known && is->second.facts == was->second.lifecycle.facts)
        return true;
      if (const char *trace = std::getenv("GTI_TRACE_HIR_DEMANDS");
          trace && std::string_view(trace) == "1")
        std::fprintf(
            stderr, "gti facts of %s (%s:%zu) changed\n  from: %s\n  to: %s\n",
            names[id - 1].c_str(), was->second.source.first.c_str(),
            was->second.source.second, was->second.lifecycle.facts.c_str(),
            is == facts.end() ? "none" : is->second.facts.c_str());
      holds = false;
      const auto *owner = built.semantics.findClassType(
          hir.classInstances()[instances[id - 1].owner - 1].declaration);
      const std::string called =
          std::string(kind == MirBodyKind::Constructor ? "the constructor"
                                                       : "the destructor") +
          " of '" + (owner ? owner->qualifiedName : std::string("?")) + "'";
      return redoUsers(
          {unsigned(kind), names[id - 1]},
          known
              ? factChanged(std::to_string(unsigned(kind)) + " " +
                                names[id - 1],
                            "what " + called + " does changed")
              : Cause{"uses " + called + ", whose facts are not known", false});
    });
  };
  if (!held(edited.constructors, MirBodyKind::Constructor, ids.constructors,
            hir.constructorInstances(), now.constructors) ||
      !held(edited.destructors, MirBodyKind::Destructor, ids.destructors,
            hir.destructorInstances(), now.destructors))
    return std::nullopt;
  // What a lambda does, for the instances that call it.
  for (const auto id : staleLambdas) {
    const auto &identity = ids.lambdas[id - 1];
    const auto was = bodies_.find({unsigned(MirBodyKind::Lambda), identity});
    if (identity.empty() || was == bodies_.end())
      continue;
    const auto is = now.lambdas.find(id);
    const bool known = is != now.lambdas.end() && !is->second.facts.empty() &&
                       !was->second.lifecycle.facts.empty();
    const std::pair key(MirBodyKind::Lambda, std::size_t{id});
    if (known && is->second.facts == was->second.lifecycle.facts &&
        raises(built.mir, key.first, key.second) == raised.at(key))
      continue;
    if (const char *trace = std::getenv("GTI_TRACE_HIR_DEMANDS");
        trace && std::string_view(trace) == "1")
      std::fprintf(
          stderr,
          "gti facts of lambda %s (%s:%zu) changed\n  from: %s\n  to: %s\n",
          identity.c_str(), was->second.source.first.c_str(),
          was->second.source.second, was->second.lifecycle.facts.c_str(),
          is == now.lambdas.end() ? "none" : is->second.facts.c_str());
    holds = false;
    if (!redoUsers(
            was->first,
            known ? factChanged("lambda " + identity,
                                "what a lambda that it calls does changed")
                  : Cause{"calls a lambda whose facts are not known", false}))
      return std::nullopt;
  }
  if (!holds) {
    if (!expandPending(closeCallers))
      return std::nullopt;
    widened_ = omitted || edited_.size() + stale_.size() != before;
    // One that was left alone may rely on what changed.
    const auto keepable = keepableLambdas();
    for (const auto &name : keptLambdas_)
      widened_ |= !keepable.contains(useRows_.at(name));
    if (widened_)
      return std::nullopt;
  }
  // A body that is not compiled again must be called as it was.
  for (const auto &[key, before] : raised)
    if (!result.bodies.contains(key) &&
        raises(built.mir, key.first, key.second) != before)
      return miss("code that uses an edited function cannot be found"),
             std::nullopt;
  const auto makesTasks = [&](MirBodyKind kind, const auto &instances) {
    return std::ranges::any_of(instances, [&](const auto &row) {
      return row.body.async && result.emits({.kind = kind, .owner = row.id});
    });
  };
  if (makesTasks(MirBodyKind::Function, built.mir.functionInstances()) ||
      makesTasks(MirBodyKind::Lambda, built.mir.lambdaInstances()))
    return miss("an edited function is async"), std::nullopt;
  if (!matchStorage(built, ids, result))
    return std::nullopt;
  if (result.bodies.contains({MirBodyKind::Module, 0}))
    data_.initializers = currentData_.initializers;
  newInventory_ = now.inventory;
  confirmViews({{&firstInventory_, now.inventory ? &*now.inventory : nullptr},
                {&firstDiagnosticInventory_, built.diagnosticInventory
                                                 ? &*built.diagnosticInventory
                                             : now.inventory ? &*now.inventory
                                                             : nullptr}});
  return result;
}

std::vector<Diagnostic>
ApplicationRecords::warnings(std::vector<Diagnostic> found) const {
  std::vector<Diagnostic> result;
  for (auto row : warnings_) {
    if (decidedAgain(row))
      continue;
    // False if it was about an edited body.
    const auto place = [&](SourceSpan &span) {
      if (!remains_.contains(span.source))
        return true;
      // Its parts can have moved apart.
      const auto *first = movedPart(span.source, span.start, span.start + 1);
      const auto *last = span.end > span.start
                             ? movedPart(span.source, span.end - 1, span.end)
                             : first;
      if (!first || !last)
        return false;
      span.start += static_cast<std::size_t>(first->bytes);
      span.end += static_cast<std::size_t>(last->bytes);
      span.line += static_cast<int>(first->lines);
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

bool ApplicationRecords::definesStorage(const ProgramData::Datum &datum) {
  if (datum.function.empty() || datum.threadLocal)
    return false;
  const auto *source = ownUnit(datum.file) ? read(datum.file) : nullptr;
  if (!source)
    return false;
  const auto function = std::ranges::find(source->functions, datum.function,
                                          &SourceFunction::signature);
  return function != source->functions.end() &&
         edited_.contains({datum.file, function->position});
}

// An edited program links to the recorded datum of the same identity, and
// leaves alone those that it does not compile the function of. It defines only
// what its edited functions declare.
bool ApplicationRecords::matchStorage(const FrontendResult &built,
                                      const PersistentInstanceIdentities &ids,
                                      LlvmReplacement &result) {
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
  removedStorage_.clear();
  // Apart from the symbols of any program.
  SymbolId next = SymbolId{1} << 40;
  for (const auto &datum : data_.storage)
    next = std::max(next, datum.symbol + 1);
  for (const auto &[identity, rows] : current) {
    const auto found = recorded.find(identity);
    if (found == recorded.end() && rows.size() == 1 &&
        definesStorage(currentData_.storage[rows.front()])) {
      const auto symbol = currentData_.storage[rows.front()].symbol;
      result.storage.emplace(symbol, next++);
      result.defined.insert(symbol);
      continue;
    }
    if (found == recorded.end() || found->second.size() != rows.size())
      return miss("static storage was added or removed");
    // The backend's facts must agree pair by pair, so any pairing will do.
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto symbol = currentData_.storage[rows[i]].symbol;
      storageMatches_.emplace_back(rows[i], found->second[i]);
      result.storage.emplace(symbol, data_.storage[found->second[i]].symbol);
      if (redefined_.contains(identity))
        result.defined.insert(symbol);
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
    if (datum.function.empty() || !read(datum.file))
      return miss("static storage was added or removed");
    // Nothing can name what only an edited or removed function declared.
    const auto &functions = read(datum.file)->functions;
    const auto function = std::ranges::find(functions, datum.function,
                                            &SourceFunction::signature);
    if (function == functions.end() ||
        edited_.contains({datum.file, function->position}))
      removedStorage_.insert(rows.begin(), rows.end());
  }
  return true;
}

bool ApplicationRecords::keepsStorage(const std::vector<LlvmStorage> &rows) {
  currentData_.describe(rows, currentIds_);
  bool same = true;
  for (const auto &[now, before] : storageMatches_) {
    const auto &datum = currentData_.storage[now];
    if (datum.facts.empty())
      return miss("the type or contents of static storage changed");
    if (datum.facts == data_.storage[before].facts ||
        redefined_.contains(datum.identity()))
      continue;
    if (!definesStorage(datum))
      return miss("the type or contents of static storage changed");
    redefined_.insert(datum.identity());
    same = false;
  }
  if (!same) {
    widened_ = true;
    return false;
  }
  return true;
}

// The record's storage becomes what the edited program has.
void ApplicationRecords::adoptStorage(const LlvmReplacement &replacement) {
  if (replacement.defined.empty() && removedStorage_.empty())
    return;
  for (const auto &[now, before] : storageMatches_)
    data_.storage[before].facts = currentData_.storage[now].facts;
  for (const auto symbol : replacement.defined) {
    const auto now = std::ranges::find(currentData_.storage, symbol,
                                       &ProgramData::Datum::symbol);
    if (redefined_.contains(now->identity()))
      continue;
    auto datum = *now;
    datum.symbol = replacement.storage.at(symbol);
    data_.storage.push_back(std::move(datum));
  }
  std::vector<ProgramData::Datum> kept;
  for (std::size_t at = 0; at < data_.storage.size(); ++at)
    if (!removedStorage_.contains(at))
      kept.push_back(std::move(data_.storage[at]));
  data_.storage = std::move(kept);
  data_.initializers = ProgramData::unknownCode;
  removedStorage_.clear();
}

bool ApplicationRecords::miss(std::string_view reason) {
  if (const char *trace = std::getenv("GTI_TRACE_HIR_DEMANDS");
      trace && std::string_view(trace) == "1")
    std::fprintf(stderr, "gti edit miss: %.*s\n",
                 static_cast<int>(reason.size()), reason.data());
  redone_ = {};
  regionLinkInputsCurrent_ = false;
  outcome_ = "compiled every function, because ";
  outcome_ += reason;
  return false;
}

// The last build found no error in any function, so one can only be in what the
// edit redid, unless the edit changed what the others rely on. What a check
// takes from a body that it calls is in the record of that body's check.
bool ApplicationRecords::settles(const FrontendResult &built) {
  if (!built.sourceValid || !built.syntaxValid || built.cancelled ||
      !built.stoppedAtPrimaryCheck || built.hadSuppressedDiagnostics ||
      !built.constantUses || built.constantUses->outOfOrder)
    return false;
  bool errors = false;
  for (const auto &row : built.diagnostics) {
    if (isRecordable(row))
      continue;
    const auto &file = row.primary.source;
    const auto *source = ownUnit(file) ? read(file) : nullptr;
    const auto *function = source ? source->around(row.primary.start) : nullptr;
    if (row.severity != DiagnosticSeverity::Error ||
        row.phase != DiagnosticPhase::Semantics || !function ||
        !edited_.contains({file, function->position}))
      return false;
    errors = true;
  }
  if (!errors)
    return false;
  const auto checks = checkedBodies(built);
  return std::ranges::all_of(edited_, [&](const SourceName &name) {
    const auto *source = read(name.first);
    const auto *function = source ? source->find(name.second) : nullptr;
    if (!function)
      return false;
    // The users of a new one are redone too.
    if (added_.contains(name))
      return true;
    const auto *then = checkBefore(name);
    if (function->constructor || function->destructor)
      return then != nullptr;
    const CheckedBody *now = nullptr;
    if (const auto unit = checks.find(name.first); unit != checks.end())
      if (const auto row = unit->second.find(name.second);
          row != unit->second.end())
        now = &row->second;
    if (!then && !now)
      return function->generic;
    return then && now && then->complete && now->complete && *then == *now;
  });
}

std::vector<Diagnostic> ApplicationRecords::refuse(FrontendResult &&built) {
  outcome_ = "checked only " + std::to_string(edited_.size()) +
             (edited_.size() == 1 ? " edited function" : " edited functions") +
             ", because the program has errors";
  explainRefusal();
  // A program with an error gets no advice on what it need not write.
  std::erase_if(warnings_, [](const Diagnostic &row) {
    return row.group == "unused-mut" || row.group == "unused-unsafe";
  });
  return warnings_.empty() ? std::move(built.diagnostics)
                           : warnings(std::move(built.diagnostics));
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
      // What the compiler could not do names no user mistake. Keep its text.
      constexpr std::size_t detailLimit = 400;
      if (row.code == "GTI-B0001")
        examples += ": " + row.message.substr(0, detailLimit);
      if (!row.group.empty())
        examples += " (" + bounded(row.group) + ")";
    }
    ++rejected;
  }
  if (!rejected) {
    if (frontend.diagnosticInventoryMissing)
      return miss("what its uncalled functions create is not known");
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

bool ApplicationRecords::compileFirst(const std::vector<std::string> &names) {
  const Cause cause{"the edit is the first to run it", false};
  std::vector<UseIndex> pending;
  for (const auto &name : names) {
    const auto start = LlvmReplacement::uncompiled.size();
    const auto split = name.find('.', start);
    if (split == std::string::npos)
      return miss("the last build is damaged");
    const BodyName body(std::stoul(name.substr(start, split - start)),
                        name.substr(split + 1));
    const auto row = useRows_.find(body);
    if (row == useRows_.end() || redone(uses_.rows[row->second]))
      return miss("the code of a function cannot be found");
    pending.push_back(row->second);
  }
  // Their code is the first to need that of what they use.
  std::set<UseIndex> seen;
  while (!pending.empty()) {
    const auto at = pending.back();
    pending.pop_back();
    if (!seen.insert(at).second)
      continue;
    if (!redone(uses_.rows[at]) && !redo(at, cause))
      return false;
    for (const auto used : uses_.rows[at].uses)
      if (const auto known = bodies_.find(uses_.rows[used].name);
          known != bodies_.end() && isUncompiled(known->second.symbol))
        pending.push_back(used);
  }
  return !names.empty() && expandPending();
}

std::vector<std::string>
ApplicationRecords::link(std::vector<std::string> made,
                         std::vector<std::string> symbols) {
  newSymbols_ = std::move(symbols);
  linked_ = true;
  outcome_ = "compiled only " + std::to_string(edited_.size()) +
             (edited_.size() == 1 ? " edited function" : " edited functions");
  auto result = objects_;
  result.push_back(std::move(made.front()));
  newObjects_.assign(std::make_move_iterator(std::next(made.begin())),
                     std::make_move_iterator(made.end()));
  for (const auto &[symbol, overlay] : overlays_)
    if (!std::ranges::binary_search(newSymbols_, symbol))
      result.push_back(overlay.object);
  result.insert(result.end(), newObjects_.begin(), newObjects_.end());
  return result;
}

} // namespace lang::driver::detail
