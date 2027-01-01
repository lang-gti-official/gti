#include "gti/frontend.h"
#include "gti/ast_clone.h"
#include "gti/background_release.h"
#include "gti/instance_identities.h"
#include "gti/mir_printer.h"
#include "gti/native_region_proof.h"
#include "mir_loan_records.h"
#include "mir_native_verification.h"
#include "mir_verification_support.h"
#include "native_region_proof_support.h"

#include "application_body_cache.h"
#include "diagnostic_registry.h"
#include "gti/compiled_template_body.h"
#include "gti/diagnostic.h"
#include "gti/hir.h"
#include "gti/lexer.h"
#include "gti/mir_lowering.h"
#include "gti/mir_verifier.h"
#include "gti/parser.h"
#include "gti/project_template.h"
#include "gti/region_check.h"
#include "gti/semantic_analyzer.h"
#include "gti/source_loader.h"
#include "gti/source_owner.h"
#include "gti/support.h"
#include "gti/syntax_capture.h"
#include "gti/test_case.h"
#include "gti/work_census.h"
#include "hir_mir_reuse.h"
#include "mir_body_verification_key.h"
#include "mir_borrow_audit_diagnostics.h"
#include "mir_carrier_flow.h"
#include "mir_storage_effects.h"
#include "mir_text_contracts.h"
#include "mir_verification_session.h"
#include "verified_macro_unit.h"
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace lang {
namespace {
// Whether a function may be declared and called without a definition, as in the
// request of an editor. Every build reports it instead.
bool mayLackDefinitions(const FrontendOptions &options) {
  return !options.retainApplicationBodies &&
         !options.requireFunctionDefinitions && !options.requireEntryPoint &&
         options.program.kind != ProgramKind::Library;
}

// Whether a GTI program can use what is analysed here. It is then judged again
// as a part of that program. A library for C has no such program.
RegionProgram judgedProgram(const FrontendOptions &options) {
  return !options.requireEntryPoint && !options.program.testSuite &&
                 options.program.kind != ProgramKind::Library
             ? RegionProgram::Library
             : RegionProgram::Whole;
}

// Whether an analysis of the entry unit alone leaves out code of the program:
// that of its imports, and of the files that import a unit without `main`.
bool leavesOutBodies(const FrontendOptions &options, const SourceGraph &graph) {
  if (options.lowerEntryUnitOnly && !options.requireEntryPoint)
    return true;
  return options.lowerEntryUnitOnly &&
         std::ranges::any_of(graph.sourceUnits(), [&](const SourceUnit &unit) {
           return !unit.entry && unit.declarationCount != 0 &&
                  !graph.isCompilerTrusted(unit.id);
         });
}

bool wasCancelled(const FrontendOptions &options) {
  return options.cancellation &&
         options.cancellation->load(std::memory_order_relaxed);
}

// What an analysis found, from its `first` diagnostic on.
std::vector<Diagnostic> notOverlooked(const std::vector<Diagnostic> &found,
                                      std::size_t first,
                                      const FrontendOptions &options) {
  std::vector<Diagnostic> kept;
  for (std::size_t index = first; index < found.size(); ++index)
    if (!options.overlook || !options.overlook(found[index]))
      kept.push_back(found[index]);
  return kept;
}

std::optional<DiagnosticPointerReceipt>
captureDiagnosticPointers(const SourceGraph &graph, const SemanticModel &model,
                          const HirProgram &hir, const MirProgram &mir,
                          bool whole) {
  DiagnosticPointerReceipt receipt;
  using BodyName = DiagnosticPointerReceipt::BodyName;
  const auto ids = persistentInstanceIdentities(model, hir);
  auto indirect = indirectTargets(graph, hir, mir, ids);
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!indirect || !entry)
    return std::nullopt;
  receipt.indirect = std::move(*indirect);
  receipt.functions = receipt.indirect.pointerFunctions;
  receipt.lambdas = receipt.indirect.addressTakenLambdas;

  const auto names = [&](MirBodyKind kind) -> const std::vector<std::string> * {
    switch (kind) {
    case MirBodyKind::Function:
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
  std::set<BodyName> unique;
  for (const auto address : enumerateMirBodyAddresses(mir)) {
    const auto *rows = names(address.kind);
    if (!rows || !address.owner || address.owner > rows->size())
      continue;
    const auto &identity = (*rows)[address.owner - 1];
    if (identity.empty())
      continue;
    BodyName key{unsigned(address.kind), identity};
    if (!unique.insert(key).second)
      receipt.ambiguousBodies.insert(key);
    if (const auto *body = findMirBody(mir, address);
        body && !body->blocks.empty())
      receipt.visibleBodies.insert(std::move(key));
  }

  std::map<std::string, const SourceUnit *, std::less<>> units;
  for (const auto &key : receipt.ambiguousBodies)
    receipt.visibleBodies.erase(key);
  for (const auto &unit : graph.sourceUnits()) {
    auto [found, uniquePath] = units.try_emplace(unit.path.string(), &unit);
    if (!uniquePath)
      found->second = nullptr;
  }
  const auto writtenUnit = [&](const Token &token,
                               const std::optional<SourceSpan> &extent,
                               const SourceUnit *expected = nullptr) {
    const auto path = token.source.text();
    if (token.generated || token.expansion != 0 || path.empty() || !extent ||
        extent->source != path || token.position < extent->start ||
        token.position >= extent->end)
      return static_cast<const SourceUnit *>(nullptr);
    const auto found = units.find(path);
    if (found == units.end() || (expected && expected != found->second))
      return static_cast<const SourceUnit *>(nullptr);
    return found->second;
  };
  constexpr auto wholeFile = std::numeric_limits<std::size_t>::max();
  const auto keyFor = [&](MirBodyAddress address,
                          bool guard) -> std::optional<BodyName> {
    const auto *rows = names(address.kind);
    if (!rows || !address.owner || address.owner > rows->size())
      return std::nullopt;
    const auto i = address.owner - 1;
    BodyName key{unsigned(address.kind), (*rows)[i]};
    if (key.second.empty() || receipt.ambiguousBodies.contains(key))
      return std::nullopt;
    if (!guard || receipt.applicationOwners.contains(key))
      return key;
    const SourceUnit *unit = nullptr;
    std::size_t position = wholeFile;
    switch (address.kind) {
    case MirBodyKind::Function: {
      const auto &fn = hir.functionInstances()[i];
      const auto *expected = graph.findUnit(fn.sourceUnit);
      if (!expected || !fn.source)
        break;
      unit = writtenUnit(fn.source->name(), fn.source->extent(), expected);
      if (const auto &body = fn.source->body();
          body && (!body->extent() ||
                   body->extent()->source != fn.source->name().source.text()))
        return std::nullopt;
      position = fn.source->name().position;
      break;
    }
    case MirBodyKind::Constructor: {
      const auto &ctor = hir.constructorInstances()[i];
      const auto *expected = graph.findUnit(ctor.sourceUnit);
      if (!expected)
        break;
      if (ctor.source) {
        unit =
            writtenUnit(ctor.source->name(), ctor.source->extent(), expected);
      } else if (ctor.generatedDefault && ctor.owner &&
                 ctor.owner <= hir.classInstances().size()) {
        const auto *source = hir.classInstances()[ctor.owner - 1].source;
        if (source)
          unit = writtenUnit(source->name(), source->extent(), expected);
      }
      break;
    }
    case MirBodyKind::Destructor: {
      const auto &dtor = hir.destructorInstances()[i];
      const auto *expected = graph.findUnit(dtor.sourceUnit);
      if (dtor.source && expected)
        unit =
            writtenUnit(dtor.source->name(), dtor.source->extent(), expected);
      break;
    }
    case MirBodyKind::Lambda: {
      const auto *lambda = hir.lambdaInstances()[i].source;
      if (!lambda)
        break;
      const auto &bracket = lambda->bracket();
      const auto &arrow = lambda->arrow();
      if (bracket.generated || bracket.expansion != 0 || arrow.generated ||
          arrow.expansion != 0 || bracket.source.text() != arrow.source.text())
        break;
      const auto found = units.find(bracket.source.text());
      if (found != units.end())
        unit = found->second;
      if (!unit || unit->role != SourceUnitRole::Application ||
          unit->packageIdentity != entry->packageIdentity)
        break;
      const FunctionDecl *owner = nullptr;
      bool ambiguousOwner = false;
      for (const auto &fn : hir.functionInstances()) {
        if (!fn.source || !fn.source->body() || fn.sourceUnit != unit->id ||
            !writtenUnit(fn.source->name(), fn.source->extent(), unit))
          continue;
        const auto &extent = fn.source->body()->extent();
        if (!extent || extent->source != bracket.source.text() ||
            bracket.position < extent->start || bracket.position >= extent->end)
          continue;
        if (!owner || extent->start > owner->body()->extent()->start) {
          owner = fn.source;
          ambiguousOwner = false;
        } else if (extent->start == owner->body()->extent()->start &&
                   fn.source != owner) {
          ambiguousOwner = true;
        }
      }
      if (owner && !ambiguousOwner)
        position = owner->name().position;
      break;
    }
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers: {
      const auto &type = hir.classInstances()[i];
      const auto *expected = graph.findUnit(type.sourceUnit);
      if (type.source && expected)
        unit =
            writtenUnit(type.source->name(), type.source->extent(), expected);
      break;
    }
    default:
      break;
    }
    if (!unit)
      return std::nullopt;
    if (unit->role == SourceUnitRole::Application &&
        unit->packageIdentity == entry->packageIdentity)
      receipt.applicationOwners.emplace(
          key, std::pair(unit->path.string(), position));
    return key;
  };
  for (const auto address : enumerateMirBodyAddresses(mir)) {
    const auto *body = findMirBody(mir, address);
    if (!body)
      continue;
    for (const auto &block : body->blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        const auto record = [&](auto &rows, MirBodyKind kind, auto owner) {
          const auto from = keyFor(address, whole);
          const auto to = keyFor({kind, owner}, whole);
          if (!from || !to)
            return false;
          rows[*to].insert(*from);
          return true;
        };
        if (instruction.functionPointerFunctionTarget &&
            !record(receipt.formations, MirBodyKind::Function,
                    *instruction.functionPointerFunctionTarget))
          return std::nullopt;
        if (instruction.functionPointerLambdaTarget &&
            !record(receipt.formations, MirBodyKind::Lambda,
                    *instruction.functionPointerLambdaTarget))
          return std::nullopt;
        if (instruction.nativeCallbackAdapter) {
          const auto *adapter =
              mir.findNativeCallbackAdapter(*instruction.nativeCallbackAdapter);
          if (!adapter || !record(receipt.adapterFormations,
                                  MirBodyKind::Function, adapter->target))
            return std::nullopt;
        }
        if (instruction.threadTaskAdapter) {
          const auto *adapter =
              mir.findThreadTaskAdapter(*instruction.threadTaskAdapter);
          if (!adapter ||
              (adapter->functionTarget &&
               !record(receipt.adapterFormations, MirBodyKind::Function,
                       *adapter->functionTarget)) ||
              (adapter->lambdaTarget &&
               !record(receipt.adapterFormations, MirBodyKind::Lambda,
                       *adapter->lambdaTarget)))
            return std::nullopt;
        }
      }
  }

  const std::vector<MirBodyAddress> partial;
  const auto summaries =
      packageStorageSummaries(mir, whole ? nullptr : &partial);
  if (summaries.storageFreePointerClosure) {
    receipt.storageFreeClosure.emplace();
    for (const auto address : *summaries.storageFreePointerClosure) {
      const auto key = keyFor(address, true);
      if (!key) {
        receipt.storageFreeClosure.reset();
        break;
      }
      receipt.storageFreeClosure->insert(*key);
    }
  }
  for (const auto address : summaries.storageFreeBodies)
    if (const auto key = keyFor(address, false))
      receipt.storageFreeBodies.insert(*key);
  return receipt;
}

std::string testCaseName(const std::string &scope, const FunctionDecl &function,
                         const FunctionAttribute &attribute) {
  auto name = scope + function.name().lexeme;
  if (attribute.argument)
    name += "/" + std::get<std::string>(attribute.argument->literal);
  return name;
}

// Only namespace functions can be tests. Follow the same active branches
// as declaration registration. This walk must never evaluate test arguments
// or expand a procedural call just to decide whether to build a suite.
bool collectWrittenTests(const StmtList &statements, const std::string &scope,
                         const TargetInfo &target, bool entry, bool &hasMain,
                         std::vector<std::string> &names) {
  for (const auto &statement : statements) {
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      if (!collectWrittenTests(space->declarations(),
                               scope + space->name().lexeme + "::", target,
                               entry, hasMain, names))
        return false;
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(statement.get())) {
      if (const auto *branch = conditional->activeBranch(target))
        if (!collectWrittenTests(*branch, scope, target, entry, hasMain, names))
          return false;
    } else if (const auto *function = stmtAs<FunctionDecl>(statement.get())) {
      if (entry && scope.empty() && function->name().lexeme == "main")
        hasMain = true;
      for (const auto &attribute : function->functionAttributes()) {
        if (attribute.name.lexeme != "test")
          continue;
        if (function->definitionOwner() || !function->body() ||
            (attribute.argument && !validTestCaseLabel(std::get<std::string>(
                                       attribute.argument->literal))))
          return false;
        names.push_back(testCaseName(scope, *function, attribute));
      }
    }
  }
  return true;
}

// Desugar named cases to ordinary zero-argument functions in the declaration's
// own source unit and namespace. Parsed/cache-owned AST stays immutable. All
// argument typing, borrowing, cleanup and execution use the normal pipeline.
StmtList expandNamedTestCases(const StmtList &written, const std::string &scope,
                              const SourceGraph &graph,
                              std::unordered_set<std::string> &occupied,
                              bool &collectedNames, std::size_t &serial) {
  StmtList result;
  for (const auto &statement : written) {
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      auto children = expandNamedTestCases(
          space->declarations(), scope + space->name().lexeme + "::", graph,
          occupied, collectedNames, serial);
      if (children == space->declarations()) {
        result.push_back(statement);
        continue;
      }
      auto replacement =
          std::make_shared<NamespaceDecl>(space->name(), std::move(children));
      if (space->extent())
        replacement->setExtent(*space->extent());
      if (space->exportKeyword())
        replacement->setExportKeyword(*space->exportKeyword());
      if (space->documentationMarkdown())
        replacement->setDocumentationMarkdown(*space->documentationMarkdown());
      result.push_back(std::move(replacement));
      continue;
    }
    if (const auto *conditional = stmtAs<ConditionalStmt>(statement.get())) {
      std::vector<ConditionalBranch> branches;
      bool changed = false;
      for (const auto &branch : conditional->branches()) {
        ConditionalBranch copy;
        if (branch.condition)
          copy.condition = cloneCompileCondition(*branch.condition);
        copy.statements = expandNamedTestCases(
            branch.statements, scope, graph, occupied, collectedNames, serial);
        changed = changed || copy.statements != branch.statements;
        branches.push_back(std::move(copy));
      }
      if (!changed) {
        result.push_back(statement);
        continue;
      }
      auto replacement = std::make_shared<ConditionalStmt>(
          conditional->directive(), std::move(branches));
      if (conditional->extent())
        replacement->setExtent(*conditional->extent());
      result.push_back(std::move(replacement));
      continue;
    }
    result.push_back(statement);
    const auto *function = stmtAs<FunctionDecl>(statement.get());
    if (!function)
      continue;
    for (const auto &attribute : function->functionAttributes()) {
      if (attribute.name.lexeme != "test" || !attribute.argument)
        continue;
      if (!collectedNames) {
        for (const auto &unit : graph.sourceUnits())
          if (unit.tokens)
            for (const Token &token : *unit.tokens)
              if (token.kind == TokenKind::IDENTIFIER)
                occupied.insert(token.lexeme);
        collectedNames = true;
      }
      Token name = attribute.name;
      name.generated = true;
      name.kind = TokenKind::IDENTIFIER;
      do {
        name.lexeme = "gti_generated_test_case_" + std::to_string(serial++);
      } while (!occupied.insert(name.lexeme).second);
      name.sourceLength =
          static_cast<std::uint32_t>(attribute.name.lexeme.size());
      Token voidToken = name;
      voidToken.kind = TokenKind::VOID;
      voidToken.lexeme = "void";
      Token close = *attribute.testClose;
      Token callee = function->name();
      callee.position = attribute.name.position;
      callee.line = attribute.name.line;
      callee.sourceLength =
          static_cast<std::uint32_t>(attribute.name.lexeme.size());
      callee.generated = true;
      ExprList arguments;
      for (const auto &argument : attribute.testArguments)
        arguments.push_back(cloneExpr(*argument));
      // Keep the written callee identity and argument spans for diagnostics and
      // editor references; only the wrapper declaration itself is synthetic.
      auto call = std::make_unique<Call>(std::make_unique<Variable>(callee),
                                         std::vector<TypeRef>{}, close,
                                         std::move(arguments));
      StmtList body;
      body.push_back(
          std::make_shared<ExpressionStmt>(attribute.name, std::move(call)));
      auto wrapper = std::make_shared<FunctionDecl>(
          TypeRef(voidToken), name, std::vector<GenericParameter>{},
          std::vector<Parameter>{},
          std::make_unique<BlockStmt>(std::move(body)));
      wrapper->markGeneratedTestCase(testCaseName(scope, *function, attribute),
                                     function);
      result.push_back(std::move(wrapper));
    }
  }
  return result;
}

using TestCaseFunctions = std::unordered_map<std::string, std::string>;

bool isSuiteUnit(const SourceGraph &graph, const SourceUnit &entry,
                 const SourceUnit &unit) {
  return !graph.isCompilerTrusted(unit.id) &&
         unit.packageIdentity == entry.packageIdentity;
}

// Propose the dispatcher calls from expanded syntax. The checked catalog
// below still owns eligibility, uniqueness and the callable for each case.
bool predictTestCases(std::span<const StmtPtr> statements,
                      const std::string &scope, const TargetInfo &target,
                      bool inEntryUnit, TestCaseFunctions &cases) {
  for (const auto &statement : statements) {
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      if (!predictTestCases(space->declarations(),
                            scope + space->name().lexeme + "::", target,
                            inEntryUnit, cases))
        return false;
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(statement.get())) {
      if (const StmtList *branch = conditional->activeBranch(target))
        if (!predictTestCases(*branch, scope, target, inEntryUnit, cases))
          return false;
    } else if (const auto *function = stmtAs<FunctionDecl>(statement.get())) {
      // Let ordinary checking diagnose a written hosted entry and any
      // annotated cases together.
      if (inEntryUnit && scope.empty() && function->name().lexeme == "main")
        return false;
      const auto &generatedCase = function->generatedTestCaseName();
      if (generatedCase.empty() &&
          std::ranges::none_of(function->functionAttributes(),
                               [](const auto &a) {
                                 return a.name.lexeme == "test" && !a.argument;
                               }))
        continue;
      const std::string qualified = scope + function->name().lexeme;
      if (!cases
               .emplace(generatedCase.empty() ? qualified : generatedCase,
                        qualified)
               .second)
        return false;
    }
  }
  return true;
}

std::string testSelectorLiteral(std::string_view value) {
  std::string result = "\"";
  for (char c : value) {
    if (c == '\\' || c == '"')
      result += '\\';
    result += c;
  }
  return result + "\"";
}

// The loader has already applied target/configuration directives. Keep its
// exact declaration tokens and parse only the shells of recorded bodies.
static std::optional<CachedParsedUnit>
readParsedBodies(std::string_view bytes, const SourceUnit &unit,
                 std::string_view source) {
  try {
    auto archive = decodeTemplateModule(bytes);
    if (archive.bodies.empty() ||
        archive.declarations.size() != source.size() || archive.projectSyntax ||
        !archive.embeddedFiles.empty() || !unit.tokens)
      return std::nullopt;
    std::vector<Token> shell;
    std::size_t depth = 0;
    for (const auto &token : *unit.tokens) {
      if (depth) {
        if (token.kind == TokenKind::LEFT_BRACE)
          ++depth;
        if (token.kind != TokenKind::RIGHT_BRACE || --depth)
          continue;
      } else if (token.kind == TokenKind::LEFT_BRACE &&
                 archive.bodies.contains(token.position)) {
        depth = 1;
      }
      shell.push_back(token);
    }
    if (depth)
      return std::nullopt;
    Parser parser(std::move(shell), archive.declarations);
    Program parsed = parser.parse();
    if (parser.hadError() || !parser.errors().empty())
      return std::nullopt;
    auto declarations = parsed.declarations();
    (void)restoreTemplateBodies(declarations, archive, unit.path.string());
    auto names = compiledTemplateLifetimeNames(archive, unit.path.string());
    return CachedParsedUnit{
        .declarations = std::move(declarations),
        .lifetimeNames = names.empty() ? nullptr
                                       : std::make_shared<const LifetimeNames>(
                                             std::move(names))};
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
}

const FunctionDecl *editedFunction(const StmtList &items, std::string_view path,
                                   std::size_t start, std::size_t end,
                                   bool includeHeader = false) {
  for (const auto &item : items) {
    if (!item)
      continue;
    if (const auto *fn = stmtAs<FunctionDecl>(item.get())) {
      if (!fn->body() || !fn->body()->extent())
        continue;
      const auto &span = *fn->body()->extent();
      if (span.source != path)
        continue;
      if (span.start < start && end < span.end)
        return fn;
      // Only registration-time lookup sees a newly parsed header. An edit
      // against a retained body must stay strictly inside its braces.
      if (includeHeader && fn->extent() && fn->extent()->start <= start &&
          end <= span.start)
        return fn;
    } else if (const auto *space = stmtAs<NamespaceDecl>(item.get())) {
      if (const auto *fn = editedFunction(space->declarations(), path, start,
                                          end, includeHeader))
        return fn;
    } else if (const auto *owner = stmtAs<ClassDecl>(item.get())) {
      if (const auto *fn =
              editedFunction(owner->members(), path, start, end, includeHeader))
        return fn;
    }
  }
  return nullptr;
}

// A never-before-seen identifier is a cheap candidate for lookup in the
// registered declaration environment. A spelling elsewhere in the parsed
// inputs could introduce a lexical value during body checking. Leave those
// cases to the ordinary walk. Membership alone never produces a diagnostic.
const Token *editedLookupToken(const SourceGraph &graph, EditedLookupRange edit,
                               bool &uniqueSpelling) {
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!entry || !entry->tokens)
    return nullptr;
  const auto &tokens = *entry->tokens;
  for (auto it = tokens.begin(); it != tokens.end(); ++it) {
    if (edit.construction && it->kind == TokenKind::RIGHT_PAREN &&
        !it->generated && it->position == edit.start &&
        it->position + it->lexeme.size() == edit.end)
      return &*it;
    if (edit.construction || it->position > edit.start ||
        it->kind != TokenKind::IDENTIFIER || it->generated ||
        it->position + it->lexeme.size() < edit.end)
      continue;
    if (edit.recheck && (it->position != edit.start ||
                         it->position + it->lexeme.size() != edit.end))
      continue;
    uniqueSpelling = true;
    for (const auto id : graph.compilationOrder()) {
      const auto *unit = graph.findUnit(id);
      if (!unit || !unit->tokens || unit->compiledTemplate)
        return nullptr;
      if (std::ranges::any_of(*unit->tokens, [&](const Token &other) {
            return &other != &*it && other.lexeme == it->lexeme;
          })) {
        uniqueSpelling = false;
        break;
      }
    }
    return uniqueSpelling || edit.recheck ? &*it : nullptr;
  }
  return nullptr;
}

// The source diagnostics of MIR's borrow rejections. `internal` reports that
// some error was not a classified borrow rejection.
struct MirBorrowCheck {
  std::vector<Diagnostic> diagnostics;
  bool internal = false;
};

// Whether the rejected instruction passes move-only storage as a call's
// mutable receiver: the call may reallocate or replace that storage.
const MirBody *findMirBody(const MirProgram &program, MirBodyKind kind,
                           std::size_t owner) {
  const MirBody *body = nullptr;
  const auto search = [&](const auto &instances) {
    for (const auto &candidate : instances)
      if (candidate.id == owner)
        body = &candidate.body;
  };
  if (kind == MirBodyKind::Function)
    search(program.functionInstances());
  else if (kind == MirBodyKind::Constructor)
    search(program.constructorInstances());
  else if (kind == MirBodyKind::Destructor)
    search(program.destructorInstances());
  else if (kind == MirBodyKind::Lambda)
    search(program.lambdaInstances());
  return body;
}

bool moveOnlyMutableReceiver(const MirProgram &program, MirBodyKind kind,
                             std::size_t owner, MirBlockId blockId,
                             MirInstructionId instructionId,
                             const MirBorrowRejection &borrow) {
  if (!borrow.write || borrow.instruction != MirInstructionKind::CallInput)
    return false;
  const MirBody *body = findMirBody(program, kind, owner);
  const MirBlock *block = body ? body->findBlock(blockId) : nullptr;
  if (block == nullptr)
    return false;
  for (const MirInstruction &instruction : block->instructions) {
    if (instruction.id != instructionId ||
        instruction.callInputRole != MirCallInputRole::Receiver ||
        instruction.callInputKind != HirCallInputKind::MutableBorrow)
      continue;
    MirPlaceId place = 0;
    if (instruction.loan)
      if (const MirLoan *loan = body->findLoan(*instruction.loan))
        place = loan->source;
    if (place == 0 && !instruction.operands.empty())
      place = instruction.operands.front().place;
    const MirPlace *receiver = body->findPlace(place);
    return receiver != nullptr && receiver->access == AccessMode::Mutable &&
           !receiver->traits.copyable && receiver->traits.movable;
  }
  return false;
}

std::string conflictMessage(const MirBorrowRejection &borrow,
                            bool moveOnlyReceiver = false) {
  if (moveOnlyReceiver)
    return "Mutable method cannot use move-only storage while a reference "
           "borrowed from it may still be live.";
  if (borrow.kind == MirBorrowRejectionKind::ParentUse)
    return "Cannot use a parent loan while an overlapping child reborrow may "
           "still be live.";
  if (borrow.instruction == MirInstructionKind::Borrow && !borrow.write &&
      borrow.exclusiveLoan)
    return "Cannot borrow storage while a reference obtained through a "
           "mutable borrow of it may still be live.";
  if (borrow.instruction == MirInstructionKind::Borrow)
    return borrow.write || borrow.loanAccess == AccessMode::ReadOnly
               ? "Cannot create a mutable borrow while an overlapping borrow "
                 "may still be live."
               : "Cannot create a read-only borrow while an overlapping "
                 "mutable borrow may still be live.";
  // A mutable call (its receiver or a mutable argument) uses the storage a
  // live loan still borrows.
  if (borrow.write && (borrow.instruction == MirInstructionKind::CallInput ||
                       borrow.instruction == MirInstructionKind::Call))
    return "A mutable call cannot use storage while a reference borrowed "
           "from it may still be live.";
  if (borrow.instruction == MirInstructionKind::Move)
    return "Cannot move storage while an overlapping borrow may still be "
           "live.";
  if (borrow.write)
    return "Cannot assign to storage while an overlapping borrow may still "
           "be live.";
  if (borrow.exclusiveLoan)
    return "Cannot read storage while a reference obtained through a mutable "
           "borrow of it may still be live.";
  return "Cannot read storage while an overlapping mutable borrow may still "
         "be live.";
}

constexpr const char *escapeMessage =
    "A returned borrow does not outlive the function: it depends on storage "
    "the function owns.";

using RetentionBody = std::pair<MirBodyKind, std::size_t>;
using RetentionSite = std::pair<RetentionBody, HirValueId>;

struct RetentionDiagnostic {
  const MirLoweringError &error;
  std::size_t diagnostic;
};

bool trustedLibraryDiagnosticSpan(const SourceGraph &graph,
                                  const SourceSpan &span) {
  const auto unit = graph.sourceUnitForPath(span.source);
  return unit != graph.entryUnit() && graph.isCompilerTrusted(unit);
}

// These rejections are published after instance discovery, so the ordinary
// instance diagnostic path cannot see them. Walk exact selected bodies back
// to the application calls and constructions that required them. The syntax
// of a generic body alone cannot identify its callers or its specialization.
void locateRetentionDiagnostics(
    std::vector<Diagnostic> &diagnostics,
    const std::vector<RetentionDiagnostic> &retentions, const MirProgram &mir,
    const HirProgram &hir, const SourceGraph &graph) {
  const auto trusted = [&](const SourceSpan &span) {
    return trustedLibraryDiagnosticSpan(graph, span);
  };
  if (std::ranges::none_of(retentions, [&](const auto &retention) {
        return trusted(diagnostics[retention.diagnostic].primary);
      }))
    return;

  struct Request {
    RetentionSite site;
    bool trusted;
    const Expr *expression;
  };
  std::map<RetentionBody, std::vector<Request>> incoming;
  std::map<RetentionBody, std::vector<RetentionBody>> outgoing;
  // A virtual call does not name the override it runs. What asked for one is
  // what made the object, such as the callable built from a callback.
  std::map<HirClassInstanceId, std::vector<std::size_t>> overrides;
  for (const auto &function : hir.functionInstances())
    if (function.owner && function.overrideMethod)
      overrides[*function.owner].push_back(function.id);
  const auto recordBody = [&](RetentionBody caller, SourceUnitId unit,
                              const HirBody &body) {
    for (const HirValue &value : body.values) {
      const auto record = [&](MirBodyKind kind,
                              std::optional<std::size_t> target) {
        if (!target)
          return;
        const Expr *expression = value.source;
        if (expression == nullptr && kind == MirBodyKind::Constructor)
          for (const auto &initialization : body.contextualConstructions)
            if (initialization.value == value.id) {
              expression = initialization.source;
              break;
            }
        outgoing[caller].push_back({kind, *target});
        incoming[{kind, *target}].push_back(
            {{caller, value.id}, graph.isCompilerTrusted(unit), expression});
      };
      if (value.constructorTarget)
        if (const auto *constructor =
                hir.findConstructorInstance(*value.constructorTarget))
          if (const auto found = overrides.find(constructor->owner);
              found != overrides.end())
            for (const auto id : found->second)
              record(MirBodyKind::Function, id);
      if (value.dispatch == CallDispatch::Static)
        record(MirBodyKind::Function, value.functionTarget);
      record(MirBodyKind::Constructor, value.constructorTarget);
      record(MirBodyKind::Lambda, value.lambdaTarget);
      record(MirBodyKind::Function, value.functionPointerFunctionTarget);
      record(MirBodyKind::Lambda, value.functionPointerLambdaTarget);
    }
  };
  recordBody({MirBodyKind::Module, 0}, 0, hir.module());
  for (const auto &instance : hir.classInstances()) {
    recordBody({MirBodyKind::FieldInitializers, instance.id},
               instance.sourceUnit, instance.fieldInitializers);
    recordBody({MirBodyKind::StaticFieldInitializers, instance.id},
               instance.sourceUnit, instance.staticFieldInitializers);
  }
  for (const auto &function : hir.functionInstances())
    recordBody({MirBodyKind::Function, function.id}, function.sourceUnit,
               function.body);
  for (const auto &constructor : hir.constructorInstances())
    recordBody({MirBodyKind::Constructor, constructor.id},
               constructor.sourceUnit, constructor.body);
  for (const auto &destructor : hir.destructorInstances())
    recordBody({MirBodyKind::Destructor, destructor.id}, destructor.sourceUnit,
               destructor.body);
  for (const auto &lambda : hir.lambdaInstances())
    recordBody({MirBodyKind::Lambda, lambda.id},
               lambda.source
                   ? graph.sourceUnitForPath(
                         expressionAnchorToken(*lambda.source).source.text())
                   : 0,
               lambda.body);

  // Name a source target's retaining arguments. Incomplete summaries name
  // possible destinations; complete non-retaining targets add no note.
  MirCarrierAnalysis carriers(mir);
  for (const auto &[error, index] : retentions) {
    if (error.borrow.kind != MirBorrowRejectionKind::ErasedRetention)
      continue;
    std::vector<RetentionBody> pending{{error.body.kind, error.body.owner}};
    std::set<RetentionBody> visited;
    for (std::size_t step = 0; step < pending.size(); ++step) {
      const auto body = pending[step];
      if (!visited.insert(body).second)
        continue;
      const auto describe = [&](const auto *lowered, const auto *instance,
                                const auto &targets) {
        if (!lowered || !instance || !instance->source)
          return;
        std::set<std::size_t> parameters;
        if (targets) {
          for (const auto &target : *targets)
            if (const auto parameter = mirRetainingParameterIndex(
                    lowered->body, lowered->parameterTypes,
                    lowered->parameterBindings, target))
              parameters.insert(*parameter);
        } else {
          // Unknown effects cannot certify a particular store. Identify the
          // mutable retaining destinations which make erasure unprovable.
          for (std::size_t parameter = 0;
               parameter < lowered->parameterTypes.size(); ++parameter) {
            const auto &type = lowered->parameterTypes[parameter];
            if (type.kind == SemanticType::Reference &&
                type.referenceAccess == AccessMode::Mutable &&
                mir_detail::mirTypeMayCarryTextOrReference(mir, type))
              parameters.insert(parameter);
          }
        }
        for (const auto parameter : parameters) {
          if (parameter >= instance->source->parameters().size())
            continue;
          const Token &name = instance->source->parameters()[parameter].name;
          const SourceSpan span = tokenSpan(name);
          if (trusted(span))
            continue;
          RelatedDiagnostic note{
              span, "This target may retain borrowed input through argument '" +
                        name.lexeme + "'."};
          auto &related = diagnostics[index].related;
          if (std::ranges::find(related, note) == related.end())
            related.push_back(std::move(note));
        }
      };
      if (body.first == MirBodyKind::Function)
        describe(mir.findFunctionInstance(body.second),
                 hir.findFunctionInstance(body.second),
                 carriers.functionTargets(body.second));
      else if (body.first == MirBodyKind::Lambda)
        describe(mir.findLambda(body.second), hir.findLambda(body.second),
                 carriers.lambdaTargets(body.second));
      if (const auto targets = outgoing.find(body); targets != outgoing.end())
        pending.insert(pending.end(), targets->second.begin(),
                       targets->second.end());
    }
  }

  using ReportKey = std::pair<RetentionSite, MirBorrowRejectionKind>;
  std::map<ReportKey, std::size_t> primary;
  for (const auto &[error, index] : retentions) {
    if (trusted(diagnostics[index].primary))
      continue;
    const auto *body = findMirBody(mir, error.body);
    const auto *block = body ? body->findBlock(error.block) : nullptr;
    if (block != nullptr)
      for (const auto &instruction : block->instructions)
        if (instruction.id == error.instruction && instruction.hirValue != 0)
          primary.try_emplace(ReportKey{{{error.body.kind, error.body.owner},
                                         instruction.hirValue},
                                        error.borrow.kind},
                              index);
  }

  std::set<std::size_t> relocated;
  for (const auto &[error, index] : retentions) {
    if (!trusted(diagnostics[index].primary))
      continue;
    // A single instantiated body may be required at several independent
    // sites. Stop at each first application edge and keep all those reports.
    std::vector<RetentionBody> pending{{error.body.kind, error.body.owner}};
    std::set<RetentionBody> visited;
    for (std::size_t step = 0; step < pending.size(); ++step) {
      const auto body = pending[step];
      if (!visited.insert(body).second)
        continue;
      const auto requests = incoming.find(body);
      if (requests == incoming.end())
        continue;
      for (const auto &request : requests->second) {
        if (request.trusted) {
          pending.push_back(request.site.first);
          continue;
        }
        if (!request.expression)
          continue;
        const auto &written = request.expression->writtenOrigin();
        SourceSpan span;
        if (written) {
          span = *written;
        } else if (const auto *initializer =
                       exprAs<DirectInitializer>(request.expression)) {
          const Token &open = initializer->brace();
          const Token &close = initializer->closingBrace();
          if (open.generated || close.generated ||
              open.source.text() != close.source.text())
            continue;
          span = tokenSpan(open);
          span.end = tokenSpan(close).end;
        } else {
          continue;
        }
        if (span.start >= span.end || !graph.sourceUnitForPath(span.source) ||
            trusted(span))
          continue;
        const auto [report, inserted] = primary.try_emplace(
            ReportKey{request.site, error.borrow.kind}, diagnostics.size());
        const Diagnostic original = diagnostics[index];
        if (inserted) {
          diagnostics.push_back(original);
          diagnostics.back().primary = span;
        }
        auto &related = diagnostics[report->second].related;
        const auto retain = [&](const RelatedDiagnostic &note) {
          if (std::ranges::find(related, note) == related.end())
            related.push_back(note);
        };
        retain({original.primary, "Reported inside this library instance."});
        for (const auto &note : original.related)
          retain(note);
        relocated.insert(index);
      }
    }
  }
  for (auto index = relocated.rbegin(); index != relocated.rend(); ++index)
    diagnostics.erase(diagnostics.begin() + *index);
}

MirBorrowCheck mirBorrowDiagnostics(const MirLoweringResult &mir,
                                    const MirProgram &program,
                                    const HirProgram &hir,
                                    const SourceGraph &graph) {
  MirBorrowCheck check;
  std::vector<RetentionDiagnostic> retentionDiagnostics;
  const auto add = [&](SourceSpan span, std::string message,
                       const char *code = "GTI-S2017",
                       const MirLoweringError *explained = nullptr,
                       bool keepInstance = false) {
    Diagnostic diagnostic = makeDiagnostic(code, DiagnosticPhase::Semantics,
                                           span, std::move(message));
    if (explained != nullptr) {
      if (explained->loanOrigin)
        diagnostic.related.push_back(
            {*explained->loanOrigin,
             "Retained borrow originates here." +
                 (explained->borrowedBindingName.empty()
                      ? std::string{}
                      : " This borrows '" + explained->borrowedBindingName +
                            "'.")});
      if (explained->lifecycleBound)
        diagnostic.hints.emplace_back(
            "This borrow protects a resource until its carrier is destroyed, "
            "not merely until its last read. End the carrier's scope before "
            "accessing the owner again.");
      else if (explained->laterUse) {
        diagnostic.related.push_back(
            {*explained->laterUse,
             explained->laterIteration
                 ? "The borrowed value can be used again here on a later "
                   "loop iteration."
                 : "The borrowed value is used later here."});
        diagnostic.hints.emplace_back(
            explained->temporaryDestroyed
                ? "Store the temporary in a named local that outlives every "
                  "use of the borrowed value."
                : "Finish using the borrowed value before changing or moving "
                  "its owner, or perform the owner operation before creating "
                  "the borrow. Choose an order that preserves the intended "
                  "effects.");
      } else if (explained->loanOrigin && !explained->temporaryDestroyed)
        diagnostic.hints.emplace_back(
            "Place the borrowed value in a narrower block when an explicit "
            "lexical end is required across control flow.");
    }
    if (keepInstance ||
        std::none_of(check.diagnostics.begin(), check.diagnostics.end(),
                     [&](const Diagnostic &existing) {
                       return existing.primary == diagnostic.primary &&
                              existing.message == diagnostic.message;
                     }))
      check.diagnostics.push_back(std::move(diagnostic));
  };
  // Program-level rejections (escapes through a return) anchor at the
  // returned expression of the function body that publishes them.
  const auto escapeSpan = [&](const auto &self, MirBodyKind kind,
                              std::size_t owner, MirBlockId blockId,
                              bool anyReturn) -> std::optional<SourceSpan> {
    if (kind != MirBodyKind::Function)
      return std::nullopt;
    const MirFunctionInstance *function = nullptr;
    for (const auto &candidate : program.functionInstances())
      if (candidate.id == owner)
        function = &candidate;
    const HirFunctionInstance *source = nullptr;
    for (const auto &candidate : hir.functionInstances())
      if (candidate.id == owner)
        source = &candidate;
    const MirBlock *block =
        function ? function->body.findBlock(blockId) : nullptr;
    // An exit drop runs in the return's cleanup chain: follow its
    // normal-successor edges to the return it precedes.
    for (std::size_t step = 0;
         block != nullptr && step < function->body.blocks.size() &&
         (block->terminator.kind == MirTerminatorKind::Goto ||
          block->terminator.kind == MirTerminatorKind::Invoke);
         ++step)
      block = function->body.findBlock(block->terminator.target);
    const HirValue *returned =
        block && source ? source->body.findValue(block->terminator.hirValue)
                        : nullptr;
    // A reference return names its value through the return statement.
    if (returned == nullptr && block && source)
      if (const HirStatement *statement =
              source->body.findStatement(block->terminator.hirStatement);
          statement != nullptr && statement->value)
        returned = source->body.findValue(*statement->value);
    // A returned carrier names its value through the MIR value it returns.
    if (returned == nullptr && block && source && block->terminator.value &&
        block->terminator.value->kind == MirOperandKind::Value)
      if (const MirValue *value =
              function->body.findValue(block->terminator.value->value))
        returned = source->body.findValue(value->sourceValue);
    // An implicit carrier construction has no expression of its own; it
    // names the converted value.
    while (returned != nullptr && returned->source == nullptr &&
           returned->operands.size() == 1 && source)
      returned = source->body.findValue(returned->operands.front());
    if (returned != nullptr && returned->source != nullptr)
      if (const Token token = expressionAnchorToken(*returned->source);
          !token.lexeme.empty())
        return tokenSpan(token);
    // A rejection at an exit drop names the function's returned value.
    if (anyReturn && function != nullptr)
      for (const MirBlock &candidate : function->body.blocks)
        if (candidate.terminator.kind == MirTerminatorKind::Return &&
            candidate.id != blockId)
          if (auto span = self(self, kind, owner, candidate.id, false))
            return span;
    return std::nullopt;
  };
  // A result declared `static` names its region: an escape from it is a
  // region relationship failure, not an elision one.
  const auto staticResult = [&](MirBodyKind kind, std::size_t owner) {
    if (kind != MirBodyKind::Function)
      return false;
    for (const auto &candidate : hir.functionInstances())
      if (candidate.id == owner && candidate.source != nullptr) {
        const TypeRef &result = candidate.source->returnType();
        return result.referenceLifetime &&
               result.referenceLifetime->name.lexeme == "static";
      }
    return false;
  };
  // RFC 0004: a carrier result no input supplies is implicitly `static`. A
  // task's contract comes from the body instead.
  const auto implicitStaticResult = [&](MirBodyKind kind, std::size_t owner) {
    if (kind != MirBodyKind::Function)
      return false;
    const auto *function = program.findFunctionInstance(owner);
    return function != nullptr && !function->explicitReturnBorrowOrigin &&
           function->returnBorrowOrigin == BorrowOriginKind::Global &&
           !function->returnBorrowPlace &&
           function->returnType.kind != SemanticType::Reference;
  };
  const auto addEscape = [&](SourceSpan span, MirBodyKind kind,
                             std::size_t owner) {
    if (staticResult(kind, owner))
      add(span,
          "The result is declared 'static', but a return borrows storage "
          "that does not live for 'static'.",
          "GTI-S2127");
    else if (implicitStaticResult(kind, owner))
      add(span,
          "No input supplies this borrowed result, so it is implicitly "
          "'static', but a return borrows storage that does not live for "
          "'static'.",
          "GTI-S2127");
    else
      add(span, escapeMessage);
  };
  // A result region names its suppliers: a region shared by several
  // parameters names all of them, and each region of a result naming
  // several supplies only its own parts. The flow MIR follows may be wider
  // than the body's, as through a generic relay, so the owner is possible.
  const auto addUnnamedResultSupplier = [&](SourceSpan span) {
    add(span,
        "Returned value may borrow an owner that its result's regions do not "
        "name for that part of the result.",
        "GTI-S2127");
  };
  // A result naming several regions claims one owner per part. When MIR
  // cannot reconstruct the parts' owners, that claim has no evidence.
  const auto addUnprovedResultPath = [&](SourceSpan span) {
    const std::size_t before = check.diagnostics.size();
    add(span,
        "Cannot show which owner this return puts in each part of a result "
        "whose regions name different suppliers for different parts.",
        "GTI-S2127");
    if (check.diagnostics.size() > before)
      check.diagnostics.back().hints.emplace_back(
          "Construct the result from its suppliers in the returned "
          "expression, or give the parts one region.");
  };
  // A return relays a formal the signature does not name as its supplier.
  const auto addSupplier = [&](SourceSpan span, MirBodyKind kind,
                               std::size_t owner) {
    std::string supplier;
    std::string description = "value";
    if (kind == MirBodyKind::Function)
      for (const auto &candidate : hir.functionInstances())
        if (candidate.id == owner && candidate.source != nullptr) {
          const auto &parameters = candidate.source->parameters();
          if (candidate.returnBorrowParameter < parameters.size())
            supplier = parameters[candidate.returnBorrowParameter].name.lexeme;
          if (candidate.source->returnType().reference)
            description = "reference";
        }
    add(span,
        "Returned " + description +
            " does not relay the exact external owner dependency carried by " +
            (supplier.empty() ? std::string("its declared supplier")
                              : "parameter '" + supplier + "'") +
            ".",
        "GTI-S2085");
  };
  // A write conflict anchored at the declaration rather than in its body is
  // the function's exit drop of storage it owns. A returned borrow stays live
  // there: it depends on storage that does not outlive the call, and under a
  // `static` result that storage does not live for 'static'.
  const auto escapingLoan = [&](const MirLoweringError &error) {
    const MirBody *body =
        findMirBody(program, error.body.kind, error.body.owner);
    const MirLoan *loan = body ? body->findLoan(error.borrow.loan) : nullptr;
    return loan != nullptr && loan->escapes ? loan : nullptr;
  };
  // The escaping loan borrows a by-value parameter that carries borrowed
  // state, or a projection of it: the parameter's shell, not the owner it
  // borrows. A whole-shell borrow counts only when the body returns a
  // reference; a returned carrier value transfers the shell instead. Yields
  // the parameter's declaration.
  const auto byValueCarrierShell =
      [&](const MirLoweringError &error) -> std::optional<SourceSpan> {
    const MirLoan *loan = escapingLoan(error);
    const MirBody *body =
        findMirBody(program, error.body.kind, error.body.owner);
    const MirPlace *source = loan ? body->findPlace(loan->source) : nullptr;
    if (source == nullptr || source->root != MirPlaceRootKind::Binding ||
        (source->projections.empty() &&
         body->returnType.kind != SemanticType::Reference))
      return std::nullopt;
    for (const auto &function : program.functionInstances())
      if (function.id == error.body.owner)
        for (std::size_t index = 0; index < function.parameterBindings.size();
             ++index)
          if (function.parameterBindings[index] == source->binding)
            for (const MirPlace &place : body->places)
              if (place.root == MirPlaceRootKind::Binding &&
                  place.binding == source->binding &&
                  place.projections.empty()) {
                if (place.type.kind == SemanticType::Reference ||
                    !place.traits.containsBorrowedState)
                  return std::nullopt;
                const auto *declared = hir.findFunctionInstance(function.id);
                if (declared != nullptr && declared->source != nullptr &&
                    index < declared->source->parameters().size())
                  return tokenSpan(declared->source->parameters()[index].name);
                return *error.source;
              }
    return std::nullopt;
  };
  const auto exitDropUnderReturnedBorrow = [&](const MirLoweringError &error) {
    if (!error.borrow.write || !error.source ||
        error.body.kind != MirBodyKind::Function ||
        (!staticResult(error.body.kind, error.body.owner) &&
         !implicitStaticResult(error.body.kind, error.body.owner) &&
         escapingLoan(error) == nullptr && !error.borrow.returned))
      return false;
    for (const auto &candidate : hir.functionInstances())
      if (candidate.id == error.body.owner && candidate.source != nullptr) {
        const SourceSpan name = tokenSpan(candidate.source->name());
        return error.source->source == name.source &&
               error.source->start <= name.start;
      }
    return false;
  };
  // The MIR and HIR bodies a borrow rejection belongs to.
  const auto bodiesOf =
      [&](MirBodyKind kind,
          std::size_t owner) -> std::pair<const MirBody *, const HirBody *> {
    const auto find =
        [&](const auto &mirs,
            const auto &hirs) -> std::pair<const MirBody *, const HirBody *> {
      const MirBody *lowered = nullptr;
      const HirBody *source = nullptr;
      for (const auto &candidate : mirs)
        if (candidate.id == owner)
          lowered = &candidate.body;
      for (const auto &candidate : hirs)
        if (candidate.id == owner)
          source = &candidate.body;
      return {lowered, source};
    };
    switch (kind) {
    case MirBodyKind::Function:
      return find(program.functionInstances(), hir.functionInstances());
    case MirBodyKind::Constructor:
      return find(program.constructorInstances(), hir.constructorInstances());
    case MirBodyKind::Destructor:
      return find(program.destructorInstances(), hir.destructorInstances());
    case MirBodyKind::Lambda:
      return find(program.lambdaInstances(), hir.lambdaInstances());
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers: {
      const auto *lowered = program.findClassInstance(owner);
      const auto &classes = hir.classInstances();
      const auto source =
          std::find_if(classes.begin(), classes.end(),
                       [&](const auto &item) { return item.id == owner; });
      if (!lowered || source == classes.end())
        return {nullptr, nullptr};
      return kind == MirBodyKind::FieldInitializers
                 ? std::pair{&lowered->fieldInitializers,
                             &source->fieldInitializers}
                 : std::pair{&lowered->staticFieldInitializers,
                             &source->staticFieldInitializers};
    }
    default:
      return {nullptr, nullptr};
    }
  };
  // An implicit constructor has no expression of its own. Its contextual
  // construction record identifies the initializer that supplied the input.
  const auto borrowSite =
      [](const HirBody &source,
         const MirInstruction &instruction) -> const Expr * {
    const auto id =
        instruction.hirValue ? instruction.hirValue : instruction.callSite;
    const auto *value = source.findValue(id);
    if (!value || value->source)
      return value ? value->source : nullptr;
    for (const auto &entry : source.contextualConstructions)
      if (entry.value == id)
        return entry.source;
    return nullptr;
  };
  // Explain only concrete storage retained by the rejected return loan. A
  // reference binding is an alias, not evidence that its referent dies here.
  const auto addExplainedEscape = [&](SourceSpan span, MirBodyKind kind,
                                      std::size_t owner,
                                      const MirBorrowRejection &rejection) {
    const std::size_t before = check.diagnostics.size();
    addEscape(span, kind, owner);
    if (check.diagnostics.size() == before)
      return;
    const auto [lowered, source] = bodiesOf(kind, owner);
    const MirLoan *loan = lowered ? lowered->findLoan(rejection.loan) : nullptr;
    if (loan == nullptr || source == nullptr)
      return;
    std::vector<MirPlaceId> places{loan->source};
    for (const auto &dependency : loan->additionalDependencies)
      places.push_back(dependency.source);
    auto &diagnostic = check.diagnostics.back();
    std::vector<HirBindingId> explained;
    for (const MirPlaceId id : places) {
      const MirPlace *place = lowered->findPlace(id);
      if (place == nullptr || place->root != MirPlaceRootKind::Binding ||
          !place->projections.empty() ||
          std::find(explained.begin(), explained.end(), place->binding) !=
              explained.end())
        continue;
      for (const HirBinding &binding : source->bindings) {
        if (binding.id != place->binding || binding.variable == nullptr ||
            binding.info.staticStorage || binding.info.threadLocal)
          continue;
        const auto root =
            std::find_if(lowered->places.begin(), lowered->places.end(),
                         [&](const MirPlace &candidate) {
                           return candidate.root == MirPlaceRootKind::Binding &&
                                  candidate.binding == place->binding &&
                                  candidate.projections.empty();
                         });
        if (root == lowered->places.end() ||
            root->type.kind == SemanticType::Reference)
          continue;
        const Token &name = binding.variable->name();
        diagnostic.related.push_back(
            {tokenSpan(name),
             "Local '" + name.lexeme +
                 "' supplies storage retained by this result "
                 "and is destroyed when the function returns."});
        explained.push_back(binding.id);
      }
    }
    if (!explained.empty())
      diagnostic.hints.emplace_back(
          "Return an owned value, or borrow storage supplied by the caller. "
          "A lifetime annotation cannot extend local storage past the return.");
  };
  // A conflict names where the live borrow it overlaps originates.
  const auto relateLoan = [&](const MirBodyAddress &address,
                              const MirBorrowRejection &borrow) {
    if (borrow.kind == MirBorrowRejectionKind::None || borrow.loan == 0 ||
        check.diagnostics.empty())
      return;
    const auto [lowered, source] = bodiesOf(address.kind, address.owner);
    const MirLoan *loan = lowered ? lowered->findLoan(borrow.loan) : nullptr;
    const HirValue *produced = loan && source && loan->producedBy != 0
                                   ? source->findValue(loan->producedBy)
                                   : nullptr;
    if (produced == nullptr || produced->source == nullptr)
      return;
    const Token token = expressionAnchorToken(*produced->source);
    if (token.lexeme.empty())
      return;
    auto &related = check.diagnostics.back().related;
    if (related.empty())
      related.push_back(
          {tokenSpan(token), "The overlapping borrow originates here."});
  };
  const auto addGuarded = [&](SourceSpan span) {
    const std::size_t before = check.diagnostics.size();
    add(span,
        "A guard cannot store borrowed text or references, because they could "
        "be read after their owner changes.",
        "GTI-S2017");
    if (check.diagnostics.size() > before)
      check.diagnostics.back().hints.emplace_back(
          "Store a copy instead, such as a std::string.");
  };
  const std::string expiredBorrow =
      "Cannot use a borrowed value after its owner or retained dependency has "
      "become unavailable.";
  // A body's user rejection explains why its construction stopped; any
  // structural failure it caused in the same body is a consequence of that
  // rejection, not an internal error.
  std::vector<MirBodyAddress> rejectedBodies;
  for (const MirLoweringError &error : mir.errors)
    if (error.borrow.kind != MirBorrowRejectionKind::None && error.source)
      rejectedBodies.push_back(error.body);
  for (const MirLoweringError &error : mir.errors) {
    if (error.borrow.kind == MirBorrowRejectionKind::None &&
        std::any_of(rejectedBodies.begin(), rejectedBodies.end(),
                    [&](const MirBodyAddress &body) {
                      return body.kind == error.body.kind &&
                             body.owner == error.body.owner;
                    }))
      continue;
    if (error.borrow.kind == MirBorrowRejectionKind::UnrepresentedRetention ||
        error.borrow.kind == MirBorrowRejectionKind::CallerRetention ||
        error.borrow.kind == MirBorrowRejectionKind::StaticRetention ||
        error.borrow.kind == MirBorrowRejectionKind::UndeclaredStore ||
        error.borrow.kind == MirBorrowRejectionKind::UnprotectedStore ||
        error.borrow.kind ==
            MirBorrowRejectionKind::ContainedConstructorStore ||
        error.borrow.kind ==
            MirBorrowRejectionKind::ConstructorStoreElementBorrow ||
        error.borrow.kind == MirBorrowRejectionKind::PayloadUnresolvedBorrows ||
        error.borrow.kind == MirBorrowRejectionKind::PayloadTextOwners ||
        error.borrow.kind == MirBorrowRejectionKind::UnresolvedStore ||
        error.borrow.kind == MirBorrowRejectionKind::CallerReference ||
        error.borrow.kind == MirBorrowRejectionKind::ErasedRetention ||
        error.borrow.kind == MirBorrowRejectionKind::DispatchedRetention ||
        error.borrow.kind == MirBorrowRejectionKind::AwaitedBorrow) {
      std::optional<SourceSpan> span = error.source;
      const auto [lowered, source] =
          bodiesOf(error.body.kind, error.body.owner);
      if (!span && lowered && source)
        if (const auto *block = lowered->findBlock(error.block))
          for (const auto &instruction : block->instructions)
            if (instruction.id == error.instruction) {
              if (const Expr *site = borrowSite(*source, instruction)) {
                const Token token = expressionAnchorToken(*site);
                if (!token.lexeme.empty())
                  span = tokenSpan(token);
              }
            }
      if (span && error.borrow.kind == MirBorrowRejectionKind::AwaitedBorrow) {
        add(*span, [&]() -> std::string {
          switch (error.borrow.awaited) {
          case MirAwaitedBorrow::Task:
            return "Cannot tell what this awaited result borrows, because its "
                   "task was not started here. Await the call that starts it, "
                   "or return an owned value.";
          case MirAwaitedBorrow::Object:
            return "This awaited result may be a borrow that an object given "
                   "to its task holds, and its owner cannot be told. Give the "
                   "task that borrow itself, or return an owned value.";
          case MirAwaitedBorrow::Text:
            return "This awaited result may be text of an object given to its "
                   "task, and its owner cannot be told. Give the task the text "
                   "itself, or return an owned value.";
          }
          return "Cannot tell what this awaited result borrows.";
        }());
        continue;
      }
      // A rejection of a whole override names the function.
      if (!span &&
          error.borrow.kind == MirBorrowRejectionKind::DispatchedRetention &&
          error.body.kind == MirBodyKind::Function)
        if (const auto *instance = hir.findFunctionInstance(error.body.owner);
            instance != nullptr && instance->source != nullptr)
          span = tokenSpan(instance->source->name());
      if (span &&
          error.borrow.kind == MirBorrowRejectionKind::UnresolvedStore) {
        add(*span,
            "This call might store an argument where the function's lifetimes "
            "do not allow it. What it stores could not be determined.",
            "GTI-S2127");
        continue;
      }
      if (span &&
          error.borrow.kind == MirBorrowRejectionKind::UndeclaredStore) {
        const auto name = [&](std::size_t input) -> std::string {
          if (input == 0)
            return "this";
          for (const auto &candidate : hir.functionInstances())
            if (candidate.id == error.body.owner &&
                candidate.source != nullptr &&
                input <= candidate.source->parameters().size())
              return candidate.source->parameters()[input - 1].name.lexeme;
          return "parameter " + std::to_string(input);
        };
        const std::string destination = name(error.borrow.storeDestination);
        const std::string source = name(error.borrow.storeSource);
        const std::size_t before = check.diagnostics.size();
        add(*span,
            "This stores '" + source + "' in '" + destination +
                "', but the function's lifetimes do not say that '" + source +
                "' lives as long as what '" + destination + "' holds.",
            "GTI-S2127");
        if (check.diagnostics.size() > before)
          check.diagnostics.back().hints.emplace_back(
              "Give '" + source + "' the lifetime that '" + destination +
              "' holds, or require 'outlives' between their lifetimes.");
        continue;
      }
      if (span && error.borrow.kind ==
                      MirBorrowRejectionKind::ConstructorStoreElementBorrow) {
        const std::size_t before = check.diagnostics.size();
        add(*span,
            "This borrows through a container element that a constructor "
            "filled with borrowed references. The borrow checker cannot yet "
            "tell which of the constructor's arguments it borrows.",
            "GTI-S2045");
        if (check.diagnostics.size() > before)
          check.diagnostics.back().hints.emplace_back(
              "Read the element's value, such as `items[0].get()`, instead "
              "of a reference from it.");
        continue;
      }
      if (span && error.borrow.kind ==
                      MirBorrowRejectionKind::PayloadUnresolvedBorrows) {
        const std::size_t before = check.diagnostics.size();
        add(*span,
            "An enum payload cannot hold this object, because the borrow "
            "checker cannot follow all of its borrows into the enum.",
            "GTI-S2045");
        if (check.diagnostics.size() > before)
          check.diagnostics.back().hints.emplace_back(
              "This happens when an object that stores a reference is later "
              "given a text view or another borrow. Store owned text, such as "
              "a std::string, or keep the object outside the enum.");
        continue;
      }
      if (span &&
          error.borrow.kind == MirBorrowRejectionKind::PayloadTextOwners) {
        const std::size_t before = check.diagnostics.size();
        add(*span,
            "An enum payload cannot hold this text, because it may view the "
            "text of different owners.",
            "GTI-S2045");
        if (check.diagnostics.size() > before)
          check.diagnostics.back().hints.emplace_back(
              "Construct the enum in each branch, where the text has one "
              "owner, or store owned text, such as a std::string.");
        continue;
      }
      if (span && error.borrow.kind ==
                      MirBorrowRejectionKind::ContainedConstructorStore) {
        const std::size_t before = check.diagnostics.size();
        add(*span,
            "This puts an object into a container while it holds a borrow "
            "that its constructor stored. The container would not keep that "
            "borrow's owner unchanged.",
            "GTI-S2045");
        if (check.diagnostics.size() > before)
          check.diagnostics.back().hints.emplace_back(
              "Keep the object in a local outside the container while its "
              "borrows are needed.");
        continue;
      }
      if (span) {
        const bool locateAtRequest =
            error.borrow.kind == MirBorrowRejectionKind::ErasedRetention ||
            error.borrow.kind ==
                MirBorrowRejectionKind::UnrepresentedRetention ||
            // A library's callable wrapper overrides its own interface: the
            // callback given to it is what keeps the input.
            error.borrow.kind == MirBorrowRejectionKind::DispatchedRetention;
        const bool callback =
            error.borrow.kind == MirBorrowRejectionKind::DispatchedRetention &&
            trustedLibraryDiagnosticSpan(graph, *span);
        const std::size_t before = check.diagnostics.size();
        add(*span,
            error.borrow.kind == MirBorrowRejectionKind::ErasedRetention
                ? "This callable type cannot represent the input lifetimes "
                  "retained by its target. Use a direct call that preserves "
                  "the target's retention contract."
            : error.borrow.kind == MirBorrowRejectionKind::UnprotectedStore
                ? "The called function's lifetimes let it keep a borrow of an "
                  "argument here, but nothing keeps that argument's owner "
                  "unchanged. Pass a local variable kept in another local, or "
                  "a reference parameter with a matching lifetime."
            : callback
                ? "This callback may keep text or references it is passed, "
                  "but its callable type cannot tell callers that it does."
            : error.borrow.kind == MirBorrowRejectionKind::DispatchedRetention
                ? "An override cannot keep text or references it was passed, "
                  "because a call through the base type cannot tell that it "
                  "does."
            : error.borrow.kind == MirBorrowRejectionKind::StaticRetention
                ? "This stores text in something that outlives this function. "
                  "Static storage requires a view with a static lifetime."
            : error.borrow.kind == MirBorrowRejectionKind::CallerRetention
                ? "The stored view can outlive its owner. Declare a lifetime "
                  "that keeps the owner borrowed or store owned text."
            : error.borrow.kind == MirBorrowRejectionKind::CallerReference
                ? "This stores a reference in something that outlives this "
                  "function, but nothing there keeps its referent unchanged. "
                  "Let the caller make the borrowing object and pass it in."
                : "This call may retain a borrow beyond its owner's lifetime.",
            error.borrow.kind == MirBorrowRejectionKind::StaticRetention ||
                    error.borrow.kind ==
                        MirBorrowRejectionKind::CallerReference ||
                    error.borrow.kind ==
                        MirBorrowRejectionKind::UnprotectedStore
                ? "GTI-S2045"
                : "GTI-S2017",
            nullptr,
            locateAtRequest && trustedLibraryDiagnosticSpan(graph, *span));
        if (error.borrow.kind == MirBorrowRejectionKind::StaticRetention &&
            check.diagnostics.size() > before && lowered) {
          if (const auto *block = lowered->findBlock(error.block))
            for (const auto &step : block->instructions) {
              if (step.id != error.instruction || !step.functionTarget)
                continue;
              const auto *target =
                  hir.findFunctionInstance(*step.functionTarget);
              if (target && target->source)
                check.diagnostics.back().related.push_back(
                    {tokenSpan(target->source->name()),
                     "This function can retain text in static storage."});
            }
        }
        if (error.borrow.kind == MirBorrowRejectionKind::DispatchedRetention &&
            check.diagnostics.size() > before)
          check.diagnostics.back().hints.emplace_back(
              callback
                  ? "Store a copy instead, such as a std::string."
                  : "Store a copy instead, such as a std::string, or give the "
                    "base method and the override lifetimes that allow the "
                    "store.");
        if (check.diagnostics.size() > before && locateAtRequest)
          retentionDiagnostics.push_back({error, before});
        continue;
      }
    }
    // The provisional program proof reports an escape without a body source.
    if ((error.borrow.kind == MirBorrowRejectionKind::Escape ||
         error.borrow.kind == MirBorrowRejectionKind::Supplier ||
         error.borrow.kind == MirBorrowRejectionKind::UnprovedResultPath ||
         error.borrow.kind == MirBorrowRejectionKind::UnnamedResultSupplier) &&
        !error.source)
      if (const auto span = escapeSpan(escapeSpan, error.body.kind,
                                       error.body.owner, error.block, true)) {
        if (error.borrow.kind == MirBorrowRejectionKind::UnprovedResultPath)
          addUnprovedResultPath(*span);
        else if (error.borrow.kind ==
                 MirBorrowRejectionKind::UnnamedResultSupplier)
          addUnnamedResultSupplier(*span);
        else if (error.borrow.kind == MirBorrowRejectionKind::Supplier)
          addSupplier(*span, error.body.kind, error.body.owner);
        else
          addExplainedEscape(*span, error.body.kind, error.body.owner,
                             error.borrow);
        continue;
      }
    // So does its report of an element whose borrow ended: name the read.
    if (error.borrow.kind == MirBorrowRejectionKind::ExpiredDependency &&
        !error.source) {
      const auto [lowered, source] =
          bodiesOf(error.body.kind, error.body.owner);
      const auto *block = lowered ? lowered->findBlock(error.block) : nullptr;
      const HirValue *read = nullptr;
      if (block && source)
        for (const MirInstruction &instruction : block->instructions)
          if (instruction.id == error.instruction && instruction.hirValue)
            read = source->findValue(instruction.hirValue);
      if (read && read->source) {
        add(tokenSpan(expressionAnchorToken(*read->source)), expiredBorrow,
            "GTI-S2017");
        continue;
      }
    }
    if (error.borrow.kind == MirBorrowRejectionKind::None || !error.source) {
      check.internal = true;
      continue;
    }
    if (error.borrow.kind == MirBorrowRejectionKind::Supplier) {
      add(*error.source,
          "Cannot return this reference because the stored view does not "
          "identify an exact external owner for the result.",
          "GTI-S2085");
    } else if (error.borrow.kind == MirBorrowRejectionKind::NestedCapture) {
      const std::size_t before = check.diagnostics.size();
      add(*error.source,
          "A lambda cannot borrow an enclosing lambda's by-reference "
          "capture.",
          "GTI-S2045");
      if (check.diagnostics.size() > before)
        check.diagnostics.back().hints.emplace_back(
            "Capture the original owner in the enclosing lambda by value, or "
            "pass the borrowed value to the inner lambda as a parameter.");
    } else if (error.borrow.kind ==
               MirBorrowRejectionKind::SharedConsumedGroup) {
      add(*error.source,
          "A consuming borrowed payload requires one exact active carrier "
          "with independently transferable dependencies.",
          "GTI-S2067");
    } else if (error.borrow.kind == MirBorrowRejectionKind::ExpiredDependency) {
      // A guard's cleanup meets text that was stored through it. Say that at
      // the text instead.
      const auto [lowered, source] =
          bodiesOf(error.body.kind, error.body.owner);
      const auto *block = lowered ? lowered->findBlock(error.block) : nullptr;
      const auto *loan =
          lowered ? lowered->findLoan(error.borrow.loan) : nullptr;
      const auto *stored =
          loan && source ? source->findValue(loan->producedBy) : nullptr;
      if (block && stored && stored->source && !loan->lifecycleBound &&
          std::any_of(block->instructions.begin(), block->instructions.end(),
                      [&](const MirInstruction &instruction) {
                        const auto *place =
                            instruction.id == error.instruction &&
                                    instruction.kind ==
                                        MirInstructionKind::Drop &&
                                    instruction.destination
                                ? lowered->findPlace(*instruction.destination)
                                : nullptr;
                        return place &&
                               mir_detail::mirGuardType(program, place->type);
                      })) {
        addGuarded(tokenSpan(expressionAnchorToken(*stored->source)));
        continue;
      }
      add(*error.source, expiredBorrow, "GTI-S2017", &error);
    } else if (error.borrow.kind == MirBorrowRejectionKind::Escape)
      addExplainedEscape(*error.source, error.body.kind, error.body.owner,
                         error.borrow);
    else if (exitDropUnderReturnedBorrow(error)) {
      // The exit drop sits in a cleanup block; name the return that
      // publishes the escaping loan instead.
      std::optional<SourceSpan> returned = escapeSpan(
          escapeSpan, error.body.kind, error.body.owner, error.block, false);
      if (!returned)
        if (const MirBody *body =
                findMirBody(program, error.body.kind, error.body.owner))
          for (const MirBlock &block : body->blocks)
            if (!returned &&
                block.terminator.kind == MirTerminatorKind::Return &&
                block.terminator.returnLoan == error.borrow.loan)
              returned = escapeSpan(escapeSpan, error.body.kind,
                                    error.body.owner, block.id, false);
      if (!returned)
        returned = escapeSpan(escapeSpan, error.body.kind, error.body.owner,
                              error.block, true);
      const SourceSpan span = returned.value_or(*error.source);
      // An exclusive reference result retained by a cleanup-bound carrier
      // is rejected for the carrier's cleanup, not as a shell projection.
      const MirLoan *exclusive = escapingLoan(error);
      const auto [exitBody, exitSource] =
          bodiesOf(error.body.kind, error.body.owner);
      (void)exitSource;
      const bool cleanupBoundResult =
          error.borrow.cleanupWrite ||
          (exclusive != nullptr && exclusive->access == AccessMode::Mutable &&
           exitBody != nullptr &&
           exitBody->returnType.kind == SemanticType::Reference &&
           std::any_of(
               exitBody->loans.begin(), exitBody->loans.end(),
               [](const MirLoan &loan) { return loan.lifecycleBound; }));
      const auto shell =
          staticResult(error.body.kind, error.body.owner) || cleanupBoundResult
              ? std::nullopt
              : byValueCarrierShell(error);
      if (shell) {
        const MirBody *body =
            findMirBody(program, error.body.kind, error.body.owner);
        const MirLoan *loan = escapingLoan(error);
        const MirPlace *source =
            body && loan ? body->findPlace(loan->source) : nullptr;
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2085", DiagnosticPhase::Semantics, span,
            source != nullptr && source->projections.empty()
                ? "Returned reference refers to the by-value carrier shell "
                  "rather than its external owner dependency."
                : "Returned reference is a projection of the by-value "
                  "carrier shell rather than its external owner dependency.");
        diagnostic.related.push_back(
            {*shell, "Stored owner dependency enters here."});
        diagnostic.hints.emplace_back(
            "Return the carrier value itself, or return its one exact stored "
            "referent with the same type; ordinary carrier fields and shell "
            "projections cannot escape.");
        check.diagnostics.push_back(std::move(diagnostic));
      } else {
        // Name the function-owned storage whose exit drop the returned
        // borrow cannot survive.
        const auto [lowered, source] =
            bodiesOf(error.body.kind, error.body.owner);
        const MirBlock *block =
            lowered ? lowered->findBlock(error.block) : nullptr;
        const MirInstruction *drop = nullptr;
        if (block != nullptr)
          for (const MirInstruction &instruction : block->instructions)
            if (instruction.id == error.instruction)
              drop = &instruction;
        const MirPlace *dropped = drop && drop->destination
                                      ? lowered->findPlace(*drop->destination)
                                      : nullptr;
        const Token *name = nullptr;
        if (dropped != nullptr && source != nullptr &&
            dropped->root == MirPlaceRootKind::Binding)
          for (const HirBinding &binding : source->bindings)
            if (binding.id == dropped->binding)
              name = binding.variable    ? &binding.variable->name()
                     : binding.parameter ? &binding.parameter->name
                                         : nullptr;
        // An exclusive result of a cleanup-bound carrier: the carrier's own
        // cleanup still uses the referent the result would hand out.
        const MirLoan *escaping = escapingLoan(error);
        const bool cleanupBound =
            escaping != nullptr && escaping->access == AccessMode::Mutable &&
            lowered->returnType.kind == SemanticType::Reference &&
            dropped != nullptr && dropped->root == MirPlaceRootKind::Binding &&
            std::any_of(lowered->loans.begin(), lowered->loans.end(),
                        [&](const MirLoan &loan) {
                          return loan.lifecycleBound &&
                                 std::find(
                                     loan.carriers.begin(), loan.carriers.end(),
                                     dropped->binding) != loan.carriers.end();
                        });
        const std::size_t before = check.diagnostics.size();
        if (error.borrow.cleanupWrite)
          add(span,
              "Cannot return a borrow of storage that a destructor may still "
              "change as the function returns.");
        else if (cleanupBound)
          add(span,
              "An exclusive borrow retained by a cleanup-bound carrier cannot "
              "escape through a reference return.");
        else
          addEscape(span, error.body.kind, error.body.owner);
        if (check.diagnostics.size() > before && name != nullptr &&
            !name->lexeme.empty()) {
          auto &diagnostic = check.diagnostics.back();
          diagnostic.related.push_back(
              {tokenSpan(*name),
               "'" + name->lexeme +
                   "' is destroyed when the function returns." +
                   (error.borrow.cleanupWrite
                        ? " Its destructor can write through the 'mut' "
                          "reference it holds."
                    : cleanupBound ? " Its cleanup still uses the borrow."
                                   : "")});
          diagnostic.hints.emplace_back(
              cleanupBound || error.borrow.cleanupWrite
                  ? "Keep the borrow within the carrier's lifetime, or return "
                    "an owned value."
                  : "Return an owned value, or return a borrow of storage the "
                    "caller provides.");
        }
      }
    } else if (error.borrow.cleanupWrite) {
      const std::size_t before = check.diagnostics.size();
      add(*error.source,
          "Cannot store a borrow that outlives the function: a destructor may "
          "still change what it refers to when the function returns.");
      if (check.diagnostics.size() > before)
        check.diagnostics.back().hints.emplace_back(
            "Store an owned value, or make the borrow from its owner "
            "directly.");
      const auto [lowered, source] =
          bodiesOf(error.body.kind, error.body.owner);
      const MirLoan *loan =
          lowered ? lowered->findLoan(error.borrow.loan) : nullptr;
      const MirPlace *object =
          loan ? lowered->findPlace(loan->source) : nullptr;
      if (check.diagnostics.size() > before && object && source &&
          object->root == MirPlaceRootKind::Binding)
        for (const HirBinding &binding : source->bindings)
          if (binding.id == object->binding)
            if (const Token *name = binding.variable ? &binding.variable->name()
                                    : binding.parameter
                                        ? &binding.parameter->name
                                        : nullptr;
                name != nullptr && !name->lexeme.empty())
              check.diagnostics.back().related.push_back(
                  {tokenSpan(*name),
                   "'" + name->lexeme +
                       "' is destroyed when the function returns. Its "
                       "destructor can write through the 'mut' reference it "
                       "holds."});
    } else if (error.temporaryDestroyed) {
      add(*error.source,
          "Borrowed value is derived from temporary storage that is destroyed "
          "while the borrow may still be live.",
          "GTI-S2045", &error);
    } else {
      add(*error.source,
          conflictMessage(error.borrow,
                          moveOnlyMutableReceiver(
                              program, error.body.kind, error.body.owner,
                              error.block, error.instruction, error.borrow)),
          "GTI-S2017", &error);
      if (!error.loanOrigin)
        relateLoan(error.body, error.borrow);
    }
  }
  if (!mir.errors.empty()) {
    locateRetentionDiagnostics(check.diagnostics, retentionDiagnostics, program,
                               hir, graph);
    return check;
  }
  for (const MirVerificationError &error : verifyMirProgram(program).errors) {
    if (error.message == "MIR program is marked invalid")
      continue;
    const auto span =
        error.borrow.kind == MirBorrowRejectionKind::Escape ||
                error.borrow.kind == MirBorrowRejectionKind::Supplier ||
                error.borrow.kind ==
                    MirBorrowRejectionKind::UnprovedResultPath ||
                error.borrow.kind ==
                    MirBorrowRejectionKind::UnnamedResultSupplier
            ? escapeSpan(escapeSpan, error.bodyKind, error.owner, error.block,
                         true)
            : std::nullopt;
    if (!span) {
      check.internal = true;
      continue;
    }
    if (error.borrow.kind == MirBorrowRejectionKind::UnprovedResultPath)
      addUnprovedResultPath(*span);
    else if (error.borrow.kind == MirBorrowRejectionKind::UnnamedResultSupplier)
      addUnnamedResultSupplier(*span);
    else if (error.borrow.kind == MirBorrowRejectionKind::Supplier)
      addSupplier(*span, error.bodyKind, error.owner);
    else
      addExplainedEscape(*span, error.bodyKind, error.owner, error.borrow);
  }
  return check;
}

// Adds the MIR stage's elapsed time to the caller's work metrics when the
// stage returns, whichever of its exits it takes.
class MirStageTimer {
public:
  explicit MirStageTimer(FrontendWorkMetrics *metrics)
      : metrics(metrics), start(std::chrono::steady_clock::now()) {}
  MirStageTimer(const MirStageTimer &) = delete;
  MirStageTimer &operator=(const MirStageTimer &) = delete;
  ~MirStageTimer() {
    if (metrics != nullptr)
      metrics->mirMicroseconds += static_cast<std::size_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - start)
              .count());
  }

private:
  FrontendWorkMetrics *metrics;
  std::chrono::steady_clock::time_point start;
};

bool isRawAuditDiagnostic(const Diagnostic &diagnostic) {
  return diagnostic.code == "GTI-S2101" || diagnostic.code == "GTI-S2102" ||
         diagnostic.code == "GTI-S2103";
}

// The audit analyses the whole program, because application provenance flows
// through standard-library bodies, but by default it reports only what the
// application can act on. A finding located inside a compiler-trusted unit
// (the prelude or the standard library) describes that library's own
// implementation, which the library's maintainers check with the library unit
// itself as the entry; it is dropped unless that unit is this compilation's
// entry unit or `reportLibraryAuditFindings` opts in. Findings in application
// code that calls into the library are unaffected.
void dropTrustedAuditFindings(std::vector<Diagnostic> &diagnostics,
                              const SourceGraph &sourceGraph) {
  const SourceUnitId entry = sourceGraph.entryUnit();
  std::erase_if(diagnostics, [&](const Diagnostic &diagnostic) {
    if (!isRawAuditDiagnostic(diagnostic))
      return false;
    const SourceUnitId unit =
        sourceGraph.sourceUnitForPath(diagnostic.primary.source);
    return unit != entry && sourceGraph.isCompilerTrusted(unit);
  });
}

bool promoteRawAuditDiagnostics(std::vector<Diagnostic> &diagnostics,
                                RawPointerAuditMode mode) {
  if (mode != RawPointerAuditMode::Strict)
    return false;
  bool promoted = false;
  for (auto &diagnostic : diagnostics) {
    if (diagnostic.severity == DiagnosticSeverity::Warning &&
        isRawAuditDiagnostic(diagnostic)) {
      diagnostic.severity = DiagnosticSeverity::Error;
      promoted = true;
    }
  }
  return promoted;
}

// These are syntax requests, not a second declaration catalog. Semantic
// publication validates export eligibility and uses exact declaration names.
bool collectExportRequests(const StmtList &statements, SourceUnit &unit,
                           const TargetInfo &target, bool inherited = false) {
  bool any = false;
  for (const StmtPtr &statement : statements) {
    if (!statement) {
      continue;
    }
    const bool exported = inherited || statement->exportKeyword().has_value();
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      if (collectExportRequests(space->declarations(), unit, target,
                                exported) ||
          exported) {
        unit.exportedNamespaces.push_back(tokenSpan(space->name()));
        any = true;
      }
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(statement.get())) {
      if (const StmtList *branch = conditional->activeBranch(target)) {
        any = collectExportRequests(*branch, unit, target, exported) || any;
      }
    } else if (const auto *linkage = stmtAs<ExternCDecl>(statement.get())) {
      any = collectExportRequests(linkage->declarations(), unit, target,
                                  exported) ||
            any;
    } else if (exported && statement->extent()) {
      unit.exportedDeclarations.push_back(*statement->extent());
      any = true;
    }
  }
  return any;
}

std::string syntaxCacheContext(const FrontendOptions &options) {
  ConfigurationFlags flags = options.configurationFlags;
  normalizeConfigurationFlags(flags);
  std::string result =
      options.target.arch + '\n' + options.target.vendor + '\n' +
      options.target.os + '\n' +
      std::string(executionProfileName(options.target.executionProfile)) +
      '\n' +
      (options.target.runtimeCapabilities.threads ? "threads:1" : "threads:0") +
      '\n' +
      std::string(
          targetEndiannessName(options.target.dataLayout.endianness())) +
      '\n' + std::to_string(options.target.dataLayout.pointerWidthBits());
  result += "\nbuild:" + options.target.build.key();
  result += "\nsource-debug:";
  result += sourceDebugProfileName(options.sourceDebugProfile);
  for (const std::string &flag : flags) {
    result += '\n';
    result += flag;
  }
  ConfigurationFlags declaredFlags = options.declaredConfigurationFlags;
  normalizeConfigurationFlags(declaredFlags);
  for (const auto &flag : declaredFlags) {
    result += "\ndeclared-flag:" + flag;
  }
  result += '\n';
  result += options.target.dataLayout.supported() ? "layout:supported"
                                                  : "layout:unsupported";
  for (std::size_t index = 0; index < targetScalarKindCount; ++index) {
    result += '\n';
    const auto layout = options.target.dataLayout.scalarLayout(
        static_cast<TargetScalarKind>(index));
    if (!layout) {
      result += '-';
      continue;
    }
    result += std::to_string(layout->sizeBytes) + ':' +
              std::to_string(layout->abiAlignmentBytes) + ':' +
              std::to_string(layout->preferredAlignmentBytes);
  }
  return result;
}

std::string semanticCacheContext(const FrontendOptions &options) {
  // These policies are applied after parsing. Keep them in semantic reuse
  // identities without making identical imported syntax depend on whether an
  // editor opened an executable root, library fragment or test target.
  std::string result = syntaxCacheContext(options);
  result += options.requireEntryPoint ? "\nentry:required" : "\nentry:optional";
  result += options.program.testSuite ? "\ntests:enabled" : "\ntests:disabled";
  result += options.synthesizeTestEntry ? "\ntest-entry:generated"
                                        : "\ntest-entry:source-only";
  result += options.program.kind == ProgramKind::Library
                ? "\nprogram:library"
                : "\nprogram:executable";
  std::vector<std::pair<std::string, std::string>> exports;
  exports.reserve(options.program.exports.size());
  for (const EmbeddingExportRequest &exportRequest : options.program.exports) {
    exports.emplace_back(exportRequest.symbol, exportRequest.function);
  }
  std::sort(exports.begin(), exports.end());
  for (const auto &[symbol, function] : exports) {
    result += "\nexport:" + symbol + '=' + function;
  }
  return result;
}

std::uint64_t sourceGeneration(const FrontendOptions &options,
                               std::string_view path) {
  const auto found = options.sourceGenerations.find(std::string(path));
  return found == options.sourceGenerations.end() ? 0 : found->second;
}

void digestInteger(std::uint64_t &digest, std::uint64_t value) {
  for (unsigned shift = 0; shift < 64; shift += 8) {
    digest ^= static_cast<unsigned char>(value >> shift);
    digest *= 1099511628211ULL;
  }
}

void digestText(std::uint64_t &digest, std::string_view value) {
  digestInteger(digest, value.size());
  for (const unsigned char byte : value) {
    digest ^= byte;
    digest *= 1099511628211ULL;
  }
}

class DependencyDigestBuilder final {
public:
  DependencyDigestBuilder(const SourceGraph &graph,
                          const FrontendOptions &options)
      : graph(graph), options(options),
        dependenciesBySource(graph.sourceUnits().size() + 1) {
    for (const SourceDependency &dependency : graph.dependencyEdges()) {
      if (dependency.source < dependenciesBySource.size()) {
        dependenciesBySource[dependency.source].push_back(&dependency);
      }
    }
  }

  [[nodiscard]] std::unordered_map<SourceUnitId, std::uint64_t> build() {
    for (const SourceUnit &unit : graph.sourceUnits()) {
      static_cast<void>(digestFor(unit.id));
    }
    return std::move(memoized);
  }

private:
  [[nodiscard]] std::uint64_t digestFor(SourceUnitId source) {
    if (const auto found = memoized.find(source); found != memoized.end()) {
      return found->second;
    }

    std::uint64_t result = 14695981039346656037ULL;
    if (!visiting.insert(source).second) {
      // SourceLoader diagnoses import cycles. Retain a deterministic marker
      // so a recovered graph cannot recurse indefinitely while computing a
      // cache identity.
      digestText(result, "dependency-cycle");
      digestInteger(result, source);
      return result;
    }

    if (source >= dependenciesBySource.size()) {
      visiting.erase(source);
      memoized.emplace(source, result);
      return result;
    }
    for (const SourceDependency *dependency : dependenciesBySource[source]) {
      const SourceUnit *target = graph.findUnit(dependency->target);
      if (target == nullptr) {
        continue;
      }
      digestInteger(result, static_cast<std::uint64_t>(dependency->kind));
      digestText(result, dependency->includeSpelling);
      digestInteger(result, dependency->includeOccurrence);
      digestText(result, target->path.string());
      digestInteger(result, sourceGeneration(options, target->path.string()));
      digestInteger(result, target->sourceDigest);
      digestInteger(result, target->syntaxDigest);
      digestInteger(result, digestFor(target->id));
    }

    visiting.erase(source);
    // Zero is reserved as the identity of a raw lexical cache row.
    if (result == 0) {
      result = 1;
    }
    memoized.emplace(source, result);
    return result;
  }

  const SourceGraph &graph;
  const FrontendOptions &options;
  std::unordered_map<SourceUnitId, std::uint64_t> memoized;
  std::unordered_set<SourceUnitId> visiting;
  std::vector<std::vector<const SourceDependency *>> dependenciesBySource;
};

// The postfix macro forms take '(' or '{' after the bang. A free or
// qualified callee ends in an identifier, or in a generic parameter list
// before the bang. This also covers source groups captured by the lexer.
bool hasMacroInvocation(std::span<const Token> tokens) {
  for (std::size_t i = 1; i + 1 < tokens.size(); ++i) {
    if (tokens[i].kind != TokenKind::BANG ||
        (tokens[i + 1].kind != TokenKind::LEFT_PAREN &&
         tokens[i + 1].kind != TokenKind::LEFT_BRACE))
      continue;
    const auto before = tokens[i - 1].kind;
    if (before == TokenKind::IDENTIFIER || before == TokenKind::GREATER ||
        before == TokenKind::SHIFT_RIGHT)
      return true;
  }
  return false;
}

FrontendUnitCacheKey unitCacheKey(const FrontendOptions &options,
                                  const SourceUnit &unit,
                                  std::string_view context,
                                  std::uint64_t dependencyDigest) {
  return {.canonicalPath = unit.path.string(),
          .sourceGeneration = sourceGeneration(options, unit.path.string()),
          .sourceDigest = unit.sourceDigest,
          .syntaxDigest = unit.syntaxDigest,
          .dependencyDigest = dependencyDigest,
          .context = std::string(context),
          .completionOffset =
              unit.entry ? options.completionOffset : std::nullopt};
}

StmtPtr embeddedArrayDeclaration(const EmbeddedFile &file) {
  const auto token = [&](TokenKind kind, std::string spelling) {
    auto result = file.storageName();
    result.kind = kind;
    result.lexeme = std::move(spelling);
    return result;
  };
  TypeRef type(token(TokenKind::UINT8, "uint8_t"));
  auto extent =
      token(TokenKind::INT_LITERAL, std::to_string(file.bytes->size()));
  extent.literal = static_cast<std::uint64_t>(file.bytes->size());
  type.arrayExtents.emplace_back(
      std::make_shared<const ArrayExtentExpr>(std::move(extent)));
  auto initializer = std::make_unique<ArrayInitializer>(
      token(TokenKind::LEFT_BRACE, "{"), ExprList{},
      token(TokenKind::RIGHT_BRACE, "}"), file.bytes);
  return std::make_shared<VariableDecl>(
      Mutability::Immutable, std::move(type), file.storageName(),
      std::move(initializer), token(TokenKind::STATIC, "static"), false,
      token(TokenKind::CONSTEXPR, "constexpr"));
}

std::size_t estimatedTokenBytes(const std::vector<Token> &tokens) {
  std::size_t result = tokens.size() * sizeof(Token);
  for (const Token &token : tokens) {
    result += token.lexeme.size() + token.source.text().size();
    if (const auto *text = std::get_if<std::string>(&token.literal)) {
      result += text->size();
    }
    if (token.leadingDocumentationMarkdown) {
      result += token.leadingDocumentationMarkdown->size();
    }
  }
  return result;
}

} // namespace

std::optional<std::vector<std::string>>
writtenTestCases(const SourceGraph &graph, const SourceManager &sources,
                 const TargetInfo &target) {
  const auto *entry = graph.findUnit(graph.entryUnit());
  if (!entry)
    return std::nullopt;
  bool hasMain = false;
  std::vector<std::string> names;
  for (const auto id : graph.compilationOrder()) {
    const auto *unit = graph.findUnit(id);
    if (!unit)
      return std::nullopt;
    if (graph.isCompilerTrusted(id) ||
        unit->packageIdentity != entry->packageIdentity)
      continue;
    const auto *source = sources.find(unit->path.string());
    if (!source || !unit->tokens || unit->compiledTemplate)
      return std::nullopt;
    Parser parser(*unit->tokens, *source);
    parser.setErrorLimit(1);
    auto parsed = parser.parse();
    if (parser.hadError() ||
        !collectWrittenTests(parsed.declarations(), "", target, unit == entry,
                             hasMain, names))
      return std::nullopt;
  }
  std::sort(names.begin(), names.end());
  if (hasMain != names.empty() ||
      std::adjacent_find(names.begin(), names.end()) != names.end())
    return std::nullopt;
  return names;
}

std::string frontendCacheContext(const FrontendOptions &options) {
  // Lexical and parsed cache rows are keyed by the syntax identity alone.
  return syntaxCacheContext(options);
}

// An importer can be checked against its already checked imports when the
// entry is the only unit outside that prefix. Implementation units can
// complete declarations across files, even without an import edge.
static bool canReuseImportedModules(const SourceGraph &graph) {
  if (!graph.sourceOwners())
    return false;
  // Pairs wholly inside the prefix are checked together. Never split
  // declarations from an implementation provided by the edited entry.
  if (std::ranges::any_of(graph.moduleImplementations(), [&](const auto &pair) {
        return pair.interfaceUnit == graph.entryUnit() ||
               pair.implementationUnit == graph.entryUnit();
      }))
    return false;
  const auto order = graph.compilationOrder();
  if (order.empty() || order.back() != graph.entryUnit())
    return false;
  for (const SourceUnit &unit : graph.sourceUnits()) {
    if (unit.entry || graph.isCompilerTrusted(unit.id))
      continue;
    if ((!unit.moduleDeclaration && !unit.implementationDeclaration) ||
        !unit.moduleId || graph.isVisible(unit.id, graph.entryUnit()))
      return false;
  }
  return true;
}

struct SemanticPreambleBuild::State {
  SemanticPreambleKey key;
  Program prefix;
  std::size_t trustedPrefixSize = 0;
  SourceGraph sourceGraph;
  SourceManager sources;
  TargetInfo target;
  bool toolingOccurrences = true;
  bool requireDefinitions = false;
  SourceDebugProfile sourceDebugProfile = SourceDebugProfile::None;
  CompileLimits limits;
  bool reuseConstantEvaluations = true;
  bool recordsLambdaSchemes = false;
  bool nativeBorrowCheck = false;
  bool deferConstexprBodies = true;
  std::shared_ptr<SemanticPreambleCache> cache;
  // A deferred build first looks for a preamble another build stored since
  // the analysis that deferred it missed the cache.
  bool deferred = false;
  bool ran = false;
  bool cancelled = false;
};

SemanticPreambleBuild::SemanticPreambleBuild(std::unique_ptr<State> state)
    : state(std::move(state)) {}

SemanticPreambleBuild::~SemanticPreambleBuild() = default;

const SemanticPreambleKey &SemanticPreambleBuild::key() const {
  return state->key;
}

bool SemanticPreambleBuild::cancelled() const { return state->cancelled; }

std::shared_ptr<const SemanticPreamble>
SemanticPreambleBuild::run(const std::atomic<bool> *cancellation,
                           FrontendWorkMetrics *workMetrics) {
  if (state->deferred)
    if (std::shared_ptr<const SemanticPreamble> cached =
            state->cache->lookup(state->key);
        cached &&
        semanticPreambleSupportsSourceDebug(*cached, state->sourceDebugProfile))
      return cached;
  if (state->ran)
    return nullptr;
  state->ran = true;
  // Background preambles can run outside the requesting frontend.
  const WorkContextScope workContext(
      {.request = workMetrics ? &workMetrics->programWork : nullptr});
  const auto buildStart = std::chrono::steady_clock::now();
  const auto build = [&](Program prefix) {
    SemanticVisitor builder(state->target, &state->sourceGraph,
                            state->toolingOccurrences, nullptr, &state->sources,
                            RawPointerAuditMode::Off, state->requireDefinitions,
                            TrustedBodyAnalysis::Complete,
                            state->sourceDebugProfile, state->limits);
    builder.setConstantEvaluationReuse(state->reuseConstantEvaluations);
    builder.setLambdaSchemeRecording(state->recordsLambdaSchemes);
    builder.setNativeBorrowCheck(state->nativeBorrowCheck);
    builder.setConstexprBodyDeferral(state->deferConstexprBodies);
    builder.setCancellation(cancellation);
    auto preamble = builder.buildPreamble(std::move(prefix));
    state->cancelled = builder.cancelled();
    return preamble;
  };
  const auto &declarations = state->prefix.declarations();
  StmtList fallback;
  if (state->trustedPrefixSize < declarations.size())
    fallback.assign(declarations.begin(),
                    declarations.begin() +
                        static_cast<std::ptrdiff_t>(state->trustedPrefixSize));
  auto preamble = build(std::move(state->prefix));
  // An invalid imported module still benefits from the normal standard
  // library cache. Adoption resumes at the actual checked prefix length.
  if (!preamble && !state->cancelled && !fallback.empty())
    preamble = build(Program(std::move(fallback)));
  if (state->cancelled)
    return nullptr;
  state->cache->store(state->key, preamble);
  if (workMetrics != nullptr) {
    ++workMetrics->semanticPreambleBuilds;
    workMetrics->semanticPreambleBuildMicroseconds += static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - buildStart)
            .count());
  }
  return preamble;
}

struct Frontend::TestDispatcherPrediction {
  TestCaseFunctions cases;
  bool verified = false;
};

// Both syntax prediction and ordinary discovery construct the same
// compiler-generated entry through the normal checking pipeline.
bool Frontend::appendTestDispatcher(
    FrontendResult &result, SourceUnit &entry,
    const std::unordered_map<std::string, std::string> &caseFunctions) {
  const std::string *original = result.sources.find(entry.path.string());
  const std::string prefix = original == nullptr ? std::string{} : *original;
  std::vector<const TestCaseFunctions::value_type *> orderedCases;
  orderedCases.reserve(caseFunctions.size());
  for (const auto &testCase : caseFunctions)
    orderedCases.push_back(&testCase);
  std::ranges::sort(orderedCases, {}, [](const auto *testCase) {
    return std::string_view(testCase->first);
  });
  // Generated locals must not collide with an annotated global
  // function: generated-call lookup may cross source-unit boundaries.
  const auto freshLocal = [&](std::string candidate) {
    while (caseFunctions.contains(candidate))
      candidate += '_';
    return candidate;
  };
  const std::string argcName = freshLocal("gti_test_argc");
  const std::string argvName = freshLocal("gti_test_argv");
  std::string dispatcher = "\nint main(int " + argcName +
                           ", std::vector<std::string> " + argvName +
                           ") {\n  if (" + argcName + " != 2) { return 2; }\n";
  for (const auto *testCase : orderedCases) {
    const auto &[name, function] = *testCase;
    dispatcher += "  if (" + argvName +
                  "[std::size_t(1)] == " + testSelectorLiteral(name) + ") { " +
                  function + "(); return 0; }\n";
  }
  dispatcher += "  return 2;\n}\n";
  const std::string expanded = prefix + dispatcher;
  Lexer lexer;
  std::vector<Token> tokens = lexer.scan(dispatcher, entry.path.string());
  const int lineOffset =
      static_cast<int>(std::count(prefix.begin(), prefix.end(), '\n'));
  for (Token &token : tokens) {
    token.position += prefix.size();
    token.line += lineOffset;
    token.generated = true;
  }
  // Keep the synthetic entry out of written name lookup, as with the
  // parser's generated async entry. Diagnostics still refer to its "main"
  // spelling in the generated source.
  tokens.at(1).lexeme = "annotated test entry";
  tokens.at(1).sourceLength = 4;
  Parser parser(std::move(tokens), expanded);
  Program generated = parser.parse();
  for (const StmtPtr &statement : generated.declarations()) {
    if (stmtAs<FunctionDecl>(statement.get()) != nullptr)
      static_cast<FunctionDecl *>(statement.get())->markGeneratedTestEntry();
  }
  if (lexer.hadError() || parser.hadError()) {
    result.diagnostics.push_back(makeDiagnostic(
        DiagnosticId::InvalidFunctionContract,
        SourceSpan{entry.path.string(), 0, 0, 1},
        {"The compiler could not construct the "
         "annotated test dispatcher: " +
         (parser.errors().empty() ? std::string("invalid generated tokens")
                                  : parser.errors().front().message)}));
    return false;
  } else {
    StmtList statements = result.program.takeDeclarations();
    const std::size_t insertion =
        entry.declarationStart + entry.declarationCount;
    const std::size_t count = generated.declarations().size();
    statements.insert(
        statements.begin() + static_cast<std::ptrdiff_t>(insertion),
        generated.declarations().begin(), generated.declarations().end());
    for (auto &unit : result.sourceGraph.units) {
      if (unit.id != entry.id && unit.declarationStart >= insertion)
        unit.declarationStart += count;
    }
    entry.declarationCount += count;
    entry.sourceDigest = sourceTextDigest(expanded);
    result.sources.set(entry.path.string(), expanded);
    result.program = Program(std::move(statements));
    return true;
  }
}

Frontend::Frontend(FrontendOptions request) : options(std::move(request)) {
  // Enforcing needs the complete proof, and keeps it.
  options.borrowCheck.require |= options.borrowCheck.enforce;
  options.retainNativeProof |= options.borrowCheck.enforce;
  if (options.borrowCheck.require) {
    // Qualification must see the original errors and the full definitions.
    // A saved analysis without a checked region row cannot certify a body.
    // An analysis for an observer alone qualifies nothing.
    if (!options.inspectMir || !options.inspectionOnly)
      options.overlook = {};
    options.reuseApplicationBodies = false;
    options.lowerLibraryOnlyInstanceBodies = true;
    options.instanceCache = nullptr;
    options.hirExpressions = nullptr;
    options.mirVerificationCache = nullptr;
    options.bodyStore = nullptr;
  }
}

FrontendResult Frontend::analyze(
    const std::filesystem::path &entryPath,
    std::optional<std::string> entrySource,
    const std::vector<std::filesystem::path> &preludePaths,
    const std::unordered_map<std::string, std::string> &sourceOverrides,
    const std::vector<std::filesystem::path> &standardLibraryRoots,
    const std::vector<PackageSourceRoot> &packageSourceRoots) const {
  FrontendResult result;
  if (options.workMetrics != nullptr) {
    options.workMetrics->clear();
  }
  const std::string frontendCacheContext = syntaxCacheContext(options);
  SourceLoader sourceLoader(options.workMetrics, options.cache,
                            &options.sourceGenerations, &options.sourceDigests,
                            frontendCacheContext);
  sourceLoader.setCompileLimits(options.limits, [&] {
    return options.cancellation && options.cancellation->load();
  });
  const auto sourceLoadStart = std::chrono::steady_clock::now();
  {
    const PhaseTimeScope timeScope("gti-source-load");
    const ProgressScope loadProgress(options.progress, ProgressPhase::Loading);
    result.sourceGraph = sourceLoader.load(
        entryPath, std::move(entrySource), preludePaths, sourceOverrides,
        standardLibraryRoots, options.completionOffset, packageSourceRoots,
        options.target, options.configurationFlags,
        options.declaredConfigurationFlags);
    loadProgress.update({}, result.sourceGraph.sourceUnits().size(),
                        result.sourceGraph.sourceUnits().size());
  }
  if (options.workMetrics != nullptr) {
    options.workMetrics->sourceLoadMicroseconds = static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - sourceLoadStart)
            .count());
  }
  result.sources = sourceLoader.sources();
  append(result.diagnostics, sourceLoader.errors());
  result.sourceValid = !sourceLoader.hadError();
  result = finishAnalysis(entryPath, std::move(result));
  applyErrorLimit(result.diagnostics, options.limits.errorLimit);
  if (!errorLimitReached(result.diagnostics, options.limits.errorLimit) &&
      options.suggestIncludes && !options.completionOffset &&
      options.stopAfter != FrontendPhase::Parsing) {
    addIncludeSuggestions(result, options, entryPath, preludePaths,
                          sourceOverrides, standardLibraryRoots,
                          packageSourceRoots);
  }
  return result;
}

// Continues the canonical frontend pipeline from a graph produced by the
// compiler's SourceLoader. Build orchestration uses this entry point after
// computing a content identity for the exact loaded inputs; it does not
// maintain a second include parser or semantic representation.
FrontendResult
Frontend::analyzeLoaded(const std::filesystem::path &entryPath,
                        SourceGraph sourceGraph, SourceManager sources,
                        std::vector<Diagnostic> sourceDiagnostics,
                        bool sourceValid) const {
  FrontendResult result;
  result.sourceGraph = std::move(sourceGraph);
  result.sources = std::move(sources);
  result.diagnostics = std::move(sourceDiagnostics);
  result.sourceValid = sourceValid;
  result = finishAnalysis(entryPath, std::move(result));
  applyErrorLimit(result.diagnostics, options.limits.errorLimit);
  return result;
}

FrontendResult Frontend::finishAnalysis(const std::filesystem::path &entryPath,
                                        FrontendResult result) const {
  // Named import completion reads the loader's module registry and source
  // spans. It needs no parsed bodies or semantic facts from this graph.
  if (options.completionOffset &&
      result.sourceGraph.namedImportAt(result.sourceGraph.entryUnit(),
                                       *options.completionOffset))
    return result;
  if (applyErrorLimit(result.diagnostics, options.limits.errorLimit))
    return result;
  if (!result.sourceValid && !options.analyzeRecoveredSourceGraph) {
    return result;
  }

  if (!options.target.supported()) {
    const SourceUnit *entry =
        result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2062", DiagnosticPhase::Semantics,
        SourceSpan{entry == nullptr ? entryPath.string() : entry->path.string(),
                   0, 0, 1},
        "Selected target '" + options.target.arch + "-" +
            options.target.vendor + "-" + options.target.os +
            "' has no supported GTI data layout.");
    diagnostic.hints.emplace_back(
        "Select a 64-bit little-endian arm64 or x86_64 target for macOS, "
        "Linux, or Windows.");
    result.diagnostics.emplace_back(std::move(diagnostic));
    return result;
  }

  StmtList declarations;
  bool syntaxValid = true;
  const std::string syntaxContext = syntaxCacheContext(options);
  const std::unordered_map<SourceUnitId, std::uint64_t> dependencyDigests =
      DependencyDigestBuilder(result.sourceGraph, options).build();
  // The parser consumes unshared unit tokens. Retain only the candidate
  // and the entry tokens until its enclosing declaration is known.
  std::shared_ptr<const std::vector<Token>> lookupTokens;
  if (options.editedRange) {
    bool uniqueSpelling = false;
    if (const auto *token = editedLookupToken(
            result.sourceGraph, *options.editedRange, uniqueSpelling)) {
      result.editedLookup.emplace(*token, uniqueSpelling,
                                  options.editedRange->recheck);
      lookupTokens =
          result.sourceGraph.findUnit(result.sourceGraph.entryUnit())->tokens;
    }
  }
  auto *macroStore = options.mirVerificationCache
                         ? options.mirVerificationCache->stagedMacroStore()
                         : nullptr;
  // A source-defined macro has a #macro declaration in its parser input.
  // Avoid constructing per-unit fingerprints on ordinary builds. Missing
  // input or a compiled-only declaration simply makes restoration ineligible.
  if (macroStore && !macroStore->cachesPackageConstants() &&
      !std::ranges::any_of(
          result.sourceGraph.sourceUnits(), [](const SourceUnit &unit) {
            return unit.tokens &&
                   std::ranges::any_of(*unit.tokens, [](const Token &token) {
                     return token.kind == TokenKind::HASH_MACRO;
                   });
          }))
    macroStore = nullptr;
  const bool proofInputs =
      macroProofAccess() && options.reuseConstantEvaluations;
  const auto parseStart = std::chrono::steady_clock::now();
  {
    const PhaseTimeScope timeScope("gti-parse");
    const ProgressScope progress(options.progress, ProgressPhase::Parsing, {},
                                 result.sourceGraph.compilationOrder().size());
    std::size_t completed = 0;
    // What a previous build kept of each unit is read on several threads.
    struct Kept {
      std::string sourceKey;
      std::string bodyKey;
      std::optional<CachedParsedUnit> parsed;
    };
    const auto &order = result.sourceGraph.compilationOrder();
    std::vector<Kept> kept(order.size());
    const auto readKept = [&](std::size_t index, MirCarrierAnalysis *) {
      const SourceUnit *unit =
          std::as_const(result.sourceGraph).findUnit(order[index]);
      const auto *source =
          unit ? result.sources.find(unit->path.string()) : nullptr;
      if (!source)
        return;
      auto &row = kept[index];
      if (macroStore || proofInputs)
        row.sourceKey = mir_detail::stagedSourceKey(*unit, *source);
      if (!options.cache && options.bodyStore && !unit->compiledTemplate &&
          unit->embeddedFiles.empty() && unit->tokens &&
          source->size() <= compiledTemplateSyntaxLimit &&
          !options.completionOffset && result.sourceValid) {
        row.bodyKey = options.bodyStore->keyFor(*unit, *source);
        if (!row.bodyKey.empty())
          if (const auto bytes = options.bodyStore->read(row.bodyKey))
            row.parsed = readParsedBodies(*bytes, *unit, *source);
      }
    };
    if (macroStore || proofInputs || (options.bodyStore && !options.cache))
      MirBodyWorkers::run(
          std::min<unsigned>(
              {static_cast<unsigned>(std::max<std::size_t>(order.size(), 1)),
               8u, std::max(1u, std::thread::hardware_concurrency())}),
          order.size(), nullptr, MirBodyWorkers::Input::Detached, readKept);
    for (std::size_t at = 0; at < order.size(); ++at) {
      const SourceUnitId unitId = order[at];
      SourceUnit *unit = result.sourceGraph.findUnit(unitId);
      if (unit == nullptr) {
        continue;
      }
      if (options.progress != nullptr) {
        progress.update(unit->path.string(), completed);
      }
      unit->declarationStart = declarations.size();
      unit->stagedMacroCallsKnownAbsent = unit->tokens &&
                                          !unit->compiledScalarInterface &&
                                          !hasMacroInvocation(*unit->tokens);
      StmtList unitDeclarations;
      const auto dependencyDigest = dependencyDigests.find(unitId);
      const FrontendUnitCacheKey key =
          unitCacheKey(options, *unit, syntaxContext,
                       dependencyDigest == dependencyDigests.end()
                           ? 0
                           : dependencyDigest->second);
      std::optional<CachedParsedUnit> cached =
          options.cache && !unit->compiledTemplate
              ? options.cache->lookupParsed(key)
              : std::nullopt;
      std::string bodyKey;
      const auto *bodySource = result.sources.find(unit->path.string());
      if ((macroStore || proofInputs) && bodySource)
        unit->stagedMacroSourceKey = std::move(kept[at].sourceKey);
      const auto definitionTokens =
          (macroStore || proofInputs) && bodySource && unit->tokens &&
                  unit->hashDirectiveFree && !unit->compiledTemplate &&
                  unit->stagedMacroCallsKnownAbsent &&
                  std::ranges::count(*unit->tokens, TokenKind::HASH_MACRO,
                                     &Token::kind) > 1
              ? unit->tokens
              : nullptr;
      if (!cached) {
        bodyKey = std::move(kept[at].bodyKey);
        if ((cached = std::move(kept[at].parsed))) {
          ++options.bodyStore->reusedUnits;
          unit->tokens.reset();
        }
      }
      if (cached) {
        unitDeclarations = std::move(cached->declarations);
        unit->lifetimeNames = cached->lifetimeNames;
        if (cached->completionContext) {
          result.syntaxCompletion = cached->completionContext;
        }
        appendParserDiagnostics(result.diagnostics, cached->diagnostics,
                                result.sourceGraph, unitId);
        syntaxValid = syntaxValid && !cached->hadError;
        if (options.workMetrics != nullptr) {
          options.workMetrics->parseCacheHits.push_back(unit->path.string());
        }
      } else {
        if (options.workMetrics != nullptr) {
          options.workMetrics->parsedUnits.push_back(unit->path.string());
        }
        static const std::vector<Token> noTokens;
        const std::vector<Token> &unitTokens =
            unit->tokens ? *unit->tokens : noTokens;
        std::size_t estimatedInputBytes = estimatedTokenBytes(unitTokens);
        const std::string *source = result.sources.find(unit->path.string());
        if (source != nullptr) {
          estimatedInputBytes += source->size();
        }
        // Token vectors are created as mutable objects and published as
        // const; when no cache row or other unit shares this one, the parser
        // takes it instead of copying the unit's whole token stream.
        std::vector<Token> parserTokens =
            unit->tokens.use_count() == 1
                ? std::move(const_cast<std::vector<Token> &>(*unit->tokens))
                : unitTokens;
        unit->tokens.reset();
        const auto &recipe = unit->compiledTemplate;
        if (recipe && recipe->projectSyntax) {
          parserTokens =
              projectTemplateTokens(*recipe, parserTokens, unit->path.string());
          source = &*recipe->projectSyntax;
        }
        if (recipe)
          unit->stagedMacroCallsKnownAbsent = !unit->compiledScalarInterface &&
                                              !hasMacroInvocation(parserTokens);
        Parser parser(std::move(parserTokens),
                      source ? std::string_view(*source) : std::string_view{});
        const std::size_t parseErrorLimit =
            options.limits.errorLimit == 0
                ? 0
                : options.limits.errorLimit -
                      errorDiagnosticCount(result.diagnostics);
        parser.setErrorLimit(parseErrorLimit);
        Program parsed = parser.parse();
        if (parser.completionContext()) {
          result.syntaxCompletion = parser.completionContext();
        }
        appendParserDiagnostics(result.diagnostics, parser.errors(),
                                result.sourceGraph, unitId);
        syntaxValid = syntaxValid && !parser.hadError();
        unitDeclarations = parsed.takeDeclarations();
        if (recipe && !parser.hadError()) {
          if (recipe->projectSyntax) {
            verifyProjectTemplate(*recipe, unitDeclarations,
                                  parser.lifetimeNames());
            result.sources.set(unit->path.string(), *recipe->projectSyntax);
          } else if (auto spelling = restoreTemplateBodies(
                         unitDeclarations, *recipe, unit->path.string())) {
            // Restored bodies supply spelling only when they contain a
            // macro capture. Their original tokens were not parsed above.
            unit->stagedMacroCallsKnownAbsent = false;
            result.sources.set(unit->path.string(), std::move(*spelling));
          }
        }
        if (recipe && !recipe->projectSyntax && !parser.hadError()) {
          auto names =
              compiledTemplateLifetimeNames(*recipe, unit->path.string());
          unit->lifetimeNames =
              names.empty()
                  ? nullptr
                  : std::make_shared<const LifetimeNames>(std::move(names));
        } else {
          unit->lifetimeNames = parser.lifetimeNames().empty()
                                    ? nullptr
                                    : std::make_shared<const LifetimeNames>(
                                          parser.lifetimeNames());
        }
        if (!bodyKey.empty() && !parser.hadError() && parser.errors().empty()) {
          try {
            auto archive = compileTemplateModule(unitDeclarations, *bodySource,
                                                 parser.lifetimeNames());
            if (!archive.bodies.empty())
              options.bodyStore->write(bodyKey, encodeTemplateModule(archive));
          } catch (const std::invalid_argument &) {
            // Some valid syntax has no portable recipe. Its normal parse
            // stands.
          }
        }
        StmtList embeddedDeclarations;
        for (const auto &file : unit->embeddedFiles) {
          if (!file.bytes || file.storageOffset != file.keyword.position)
            continue;
          embeddedDeclarations.push_back(embeddedArrayDeclaration(file));
          estimatedInputBytes += file.bytes->size();
        }
        unitDeclarations.insert(
            unitDeclarations.begin(),
            std::make_move_iterator(embeddedDeclarations.begin()),
            std::make_move_iterator(embeddedDeclarations.end()));
        if (options.cache && !unit->compiledTemplate &&
            !errorLimitReached(parser.errors(), parseErrorLimit)) {
          options.cache->storeParsed(
              key, estimatedInputBytes,
              {.declarations = unitDeclarations,
               .diagnostics = parser.errors(),
               .hadError = parser.hadError(),
               .completionContext = parser.completionContext(),
               .lifetimeNames = unit->lifetimeNames});
        }
      }
      if (definitionTokens && unit->stagedMacroCallsKnownAbsent)
        mir_detail::stagedMacroDefinitions(*unit, *bodySource,
                                           *definitionTokens, unitDeclarations);
      unit->declarationCount = unitDeclarations.size();
      unit->exportedDeclarations.clear();
      unit->exportedNamespaces.clear();
      collectExportRequests(unitDeclarations, *unit, options.target);
      declarations.insert(declarations.end(), unitDeclarations.begin(),
                          unitDeclarations.end());
      if (applyErrorLimit(result.diagnostics, options.limits.errorLimit)) {
        // Source-unit declaration ranges still describe the completed prefix.
        // Keep that AST alive for syntax-only editor queries.
        result.program = Program(std::move(declarations));
        return result;
      }
      ++completed;
      if (options.progress != nullptr) {
        progress.update(unit->path.string(), completed);
      }
    }
  }
  if (options.workMetrics != nullptr) {
    options.workMetrics->parseMicroseconds = static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - parseStart)
            .count());
  }
  result.program = Program(std::move(declarations));
  if (result.editedLookup) {
    // Until the lexical walk reaches this declaration, a discarded branch or
    // source macro may depend on body facts that are still unavailable.
    const Token &token = result.editedLookup->token;
    result.editedLookup->function = editedFunction(
        result.program.declarations(), token.source.text(), token.position,
        token.position + token.lexeme.size(), true);
    if (const auto *fn = result.editedLookup->function) {
      const auto &extent = *fn->body()->extent();
      for (auto it = lookupTokens->begin(); it != lookupTokens->end(); ++it) {
        if (it->position < extent.start || it->position >= extent.end)
          continue;
        const bool macroCall = it->kind == TokenKind::BANG &&
                               it != lookupTokens->begin() &&
                               (std::prev(it)->kind == TokenKind::IDENTIFIER ||
                                std::prev(it)->kind == TokenKind::GREATER);
        if (it->kind == TokenKind::CONSTEXPR ||
            it->kind == TokenKind::HASH_MACRO || macroCall) {
          result.editedLookup.reset();
          break;
        }
      }
    }
  }

  result.syntaxValid = syntaxValid;
  if (options.stopAfter == FrontendPhase::Parsing) {
    result.parsingComplete = true;
    return result;
  }
  return checkParsed(entryPath, std::move(result));
}

FrontendResult Frontend::analyzeParsed(const std::filesystem::path &entryPath,
                                       FrontendResult result) const {
  return analyzeParsed(entryPath, std::move(result), {});
}

FrontendResult
Frontend::analyzeParsed(const std::filesystem::path &entryPath,
                        FrontendResult result,
                        const DiagnosticCheckpoint &observer) const {
  if (!result.parsingComplete)
    return result;
  result.parsingComplete = false;
  result = checkParsed(entryPath, std::move(result), observer);
  applyErrorLimit(result.diagnostics, options.limits.errorLimit);
  return result;
}

FrontendResult
Frontend::checkParsed(const std::filesystem::path &entryPath,
                      FrontendResult result,
                      const DiagnosticCheckpoint &observer) const {
  const WorkContextScope workContext(
      {.request =
           options.workMetrics ? &options.workMetrics->programWork : nullptr});
  if (!result.syntaxValid && !options.analyzeRecoveredProgram)
    return result;
  if (options.cancellation &&
      options.cancellation->load(std::memory_order_relaxed)) {
    result.cancelled = true;
    return result;
  }
  {
    StmtList expanded;
    std::unordered_set<std::string> occupied;
    bool collectedNames = false;
    std::size_t serial = 0;
    for (SourceUnitId id : result.sourceGraph.compilationOrder()) {
      SourceUnit *unit = result.sourceGraph.findUnit(id);
      if (!unit)
        continue;
      const auto first = result.program.declarations().begin() +
                         static_cast<std::ptrdiff_t>(unit->declarationStart);
      StmtList written(
          first, first + static_cast<std::ptrdiff_t>(unit->declarationCount));
      auto local = expandNamedTestCases(written, "", result.sourceGraph,
                                        occupied, collectedNames, serial);
      unit->declarationStart = expanded.size();
      unit->declarationCount = local.size();
      expanded.insert(expanded.end(), local.begin(), local.end());
    }
    result.program = Program(std::move(expanded));
  }

  // Editor checkpoints must report only the ordinary, authoritative pass.
  if (!options.program.testSuite || !options.synthesizeTestEntry ||
      options.program.kind != ProgramKind::Executable || observer ||
      !result.sourceValid || !result.syntaxValid || options.completionOffset)
    return checkExpanded(entryPath, std::move(result), observer);

  TestDispatcherPrediction prediction;
  SourceUnit *entry =
      result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
  if (entry == nullptr)
    return checkExpanded(entryPath, std::move(result), observer);
  const std::span<const StmtPtr> declarations(result.program.declarations());
  for (const SourceUnit &unit : result.sourceGraph.sourceUnits()) {
    if (isSuiteUnit(result.sourceGraph, *entry, unit) &&
        !predictTestCases(
            declarations.subspan(unit.declarationStart, unit.declarationCount),
            "", options.target, unit.id == entry->id, prediction.cases))
      return checkExpanded(entryPath, std::move(result), observer);
  }

  const std::string entrySourcePath = entry->path.string();
  const std::string *source = result.sources.find(entrySourcePath);
  if (prediction.cases.empty() || source == nullptr)
    return checkExpanded(entryPath, std::move(result), observer);

  const std::string writtenSource = *source;
  const auto writtenDigest = entry->sourceDigest;
  const std::size_t writtenCount = entry->declarationCount;
  const std::size_t insertion = entry->declarationStart + writtenCount;
  const std::size_t diagnosticCount = result.diagnostics.size();
  if (appendTestDispatcher(result, *entry, prediction.cases)) {
    result = checkExpanded(entryPath, std::move(result), observer, &prediction);
    if (result.cancelled || prediction.verified)
      return result;

    // Discard the speculative entry before asking ordinary discovery for
    // diagnostics. Keep the already expanded source declarations and undo
    // only the entry-unit changes, without copying the source graph.
    entry = result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
    StmtList written = result.program.takeDeclarations();
    const auto first = written.begin() + static_cast<std::ptrdiff_t>(insertion);
    const std::size_t inserted = entry->declarationCount - writtenCount;
    written.erase(first, first + static_cast<std::ptrdiff_t>(inserted));
    for (auto &unit : result.sourceGraph.units) {
      if (unit.id != entry->id && unit.declarationStart >= insertion)
        unit.declarationStart -= inserted;
    }
    entry->declarationCount = writtenCount;
    entry->sourceDigest = writtenDigest;
    result.program = Program(std::move(written));
    result.sources.set(entrySourcePath, writtenSource);
    result.deferredPreambleBuild.reset();
    result.testCases.clear();
  }
  result.diagnostics.resize(diagnosticCount);
  return checkExpanded(entryPath, std::move(result), observer);
}

FrontendResult
Frontend::checkExpanded(const std::filesystem::path &entryPath,
                        FrontendResult result,
                        const DiagnosticCheckpoint &observer,
                        TestDispatcherPrediction *prediction) const {
  // Compile limits decide which constant, macro and expansion requests
  // succeed, so every semantic reuse (preamble, instance analysis) keys on
  // them; lexing and parsing do not depend on them.
  std::string frontendCacheContext =
      semanticCacheContext(options) +
      "\nlimits:" + compileLimitsIdentity(options.limits) +
      "\nmacro-engine:" + proceduralEngine() +
      (options.reuseConstantEvaluations ? "" : "\nconstant-reuse:off") +
      (options.inspectSemantics ||
               (options.borrowCheck.require ||
                (options.inspectMir && options.inspectionOnly))
           ? "\nlambda-schemes"
           : "") +
      (options.deferConstexprBodies ? "" : "\nconstexpr-bodies:eager") +
      (options.declarationsOnly ? "\nbodies:declarations" : "") +
      "\nsource-owners:" +
      (result.sourceGraph.sourceOwners()
           ? result.sourceGraph.sourceOwners()->resolutionIdentity()
           : std::string{});
  // Logical maps are relocatable, but a loaded file's containment, module
  // membership and compiler trust also affect semantic meaning. Never reuse
  // a preamble merely because its source bytes and public map are unchanged.
  const auto appendIdentity = [&](std::string_view value) {
    frontendCacheContext += std::to_string(value.size()) + ":";
    frontendCacheContext += value;
  };
  for (const auto &unit : result.sourceGraph.sourceUnits()) {
    appendIdentity(unit.path.generic_string());
    const auto owners = result.sourceGraph.sourceOwners();
    const auto *owner = owners ? owners->ownerForPath(unit.path) : nullptr;
    appendIdentity(owner ? owner->identity : std::string{});
    const auto *module = result.sourceGraph.findModule(unit.moduleId);
    appendIdentity(module ? module->ownerIdentity : std::string{});
    appendIdentity(module ? module->name : std::string{});
    appendIdentity(std::to_string(static_cast<int>(unit.role)));
    appendIdentity(unit.prelude ? "prelude" : "source");
  }
  // Concrete generic discovery can select bodies which were not visible to
  // declaration-time analysis. With bounded trusted-body analysis the
  // semantic visitor completes such a body while HIR runs (late demand): it
  // only appends records for that body and fills its own declaration facts,
  // and HIR re-runs any concrete instance that consulted it. When late demand
  // cannot stay equivalent to analysing the body in the pass, discovery
  // requests a fresh, more complete analysis instead.
  for (const auto &unit : result.sourceGraph.sourceUnits())
    if (unit.compiledScalarInterface) {
      frontendCacheContext += "\ncompiled-scalar:" + std::to_string(unit.id);
      for (const auto offset : unit.compiledDeclarations.noAmbientStorage)
        frontendCacheContext += ":" + std::to_string(offset);
      for (const auto &[offset, positions] :
           unit.compiledDeclarations.relationPositions)
        frontendCacheContext += ":" + std::to_string(offset) + "=" + positions;
    }
  const std::size_t preSemanticDiagnostics = result.diagnostics.size();
  // Trusted prefix preamble: the leading compiler-trusted units of the
  // compilation order, analysed once per configuration and shared through
  // the caller's SemanticPreambleCache; see SemanticPreamble.
  std::shared_ptr<const SemanticPreamble> preamble;
  std::size_t preambleDeclarations = 0;
  bool reuseImports = false;
  const bool requireDefinitions = options.requireFunctionDefinitions ||
                                  options.requireEntryPoint ||
                                  options.program.kind == ProgramKind::Library;
  if (result.sourceValid && options.preambleCache != nullptr &&
      options.rawPointerAudit == RawPointerAuditMode::Off) {
    SemanticPreambleKey key;
    key.context = frontendCacheContext + "\npreamble:" +
                  (options.toolingOccurrences ? "tooling" : "plain") +
                  (requireDefinitions ? ":definitions" : ":fragments") +
                  (options.needsRegionFacts() ? "\nlambda-schemes" : "") +
                  (options.borrowCheck.enforce ? "\nnative-borrow-check" : "");
    std::size_t trustedPrefixSize = 0;
    bool trustedPrefix = true;
    reuseImports = options.lowerEntryUnitOnly &&
                   options.trustedBodies == TrustedBodyAnalysis::Reachable &&
                   canReuseImportedModules(result.sourceGraph);
    const StmtList &declarations = result.program.declarations();
    for (const SourceUnitId unitId : result.sourceGraph.compilationOrder()) {
      const SourceUnit *unit = result.sourceGraph.findUnit(unitId);
      if (unit == nullptr || unit->entry ||
          (!reuseImports && !result.sourceGraph.isCompilerTrusted(unitId)) ||
          unit->declarationStart != preambleDeclarations ||
          unit->declarationStart + unit->declarationCount > declarations.size())
        break;
      SemanticPreambleKey::Unit identity{.id = unitId,
                                         .path = unit->path.string(),
                                         .sourceDigest = unit->sourceDigest,
                                         .syntaxDigest = unit->syntaxDigest};
      for (std::size_t index = unit->declarationStart;
           index < unit->declarationStart + unit->declarationCount; ++index)
        identity.declarations.push_back(declarations[index]);
      key.units.push_back(std::move(identity));
      preambleDeclarations = unit->declarationStart + unit->declarationCount;
      trustedPrefix =
          trustedPrefix && result.sourceGraph.isCompilerTrusted(unitId);
      if (trustedPrefix)
        trustedPrefixSize = preambleDeclarations;
    }
    if (key.units.size() + 1 != result.sourceGraph.compilationOrder().size())
      reuseImports = false;
    for (const SourceUnitId unitId : result.sourceGraph.compilationOrder())
      if (const SourceUnit *unit = result.sourceGraph.findUnit(unitId))
        key.graphUnits.emplace_back(unitId, unit->path.string());
    for (const SourceDependency &edge : result.sourceGraph.dependencyEdges())
      key.graphEdges.emplace_back(edge.source, edge.target);
    if (reuseImports)
      for (const auto &pair : result.sourceGraph.moduleImplementations())
        key.context +=
            "\nimplementation:" + std::to_string(pair.interfaceUnit) + ":" +
            std::to_string(pair.implementationUnit);
    if (!key.units.empty()) {
      preamble = options.preambleCache->lookup(key);
      if (preamble && !semanticPreambleSupportsSourceDebug(
                          *preamble, options.sourceDebugProfile))
        preamble.reset();
      if (preamble == nullptr) {
        auto build = std::make_shared<SemanticPreambleBuild>(
            std::make_unique<SemanticPreambleBuild::State>(
                SemanticPreambleBuild::State{
                    .key = std::move(key),
                    .prefix = Program(StmtList(
                        declarations.begin(),
                        declarations.begin() +
                            static_cast<std::ptrdiff_t>(preambleDeclarations))),
                    .trustedPrefixSize = trustedPrefixSize,
                    .sourceGraph = result.sourceGraph,
                    .sources = result.sources,
                    .target = options.target,
                    .toolingOccurrences = options.toolingOccurrences,
                    .requireDefinitions = requireDefinitions,
                    .sourceDebugProfile = options.sourceDebugProfile,
                    .limits = options.limits,
                    .reuseConstantEvaluations =
                        options.reuseConstantEvaluations,
                    .recordsLambdaSchemes =
                        options.inspectSemantics || options.needsRegionFacts(),
                    .nativeBorrowCheck = options.borrowCheck.enforce,
                    .deferConstexprBodies = options.deferConstexprBodies,
                    .cache = options.preambleCache,
                    .deferred = options.deferPreambleBuild}));
        if (options.deferPreambleBuild) {
          // Bounded analysis of this program reports what an adopted
          // preamble would; the caller builds it for later analyses.
          result.deferredPreambleBuild = std::move(build);
          if (options.workMetrics != nullptr)
            ++options.workMetrics->semanticPreambleDeferrals;
        } else {
          preamble = build->run(options.cancellation, options.workMetrics);
          if (build->cancelled()) {
            result.cancelled = true;
            return result;
          }
        }
      }
    }
  }
  bool reportedTypeChecking = false;
  std::unordered_set<const FunctionDecl *> requiredBodies;
  bool testDiscoveryComplete = false;
  std::unique_ptr<SemanticVisitor> semanticOwner;
  HirLoweringResult hir;
  bool includeLibraryBodies = options.lowerLibraryOnlyInstanceBodies;
  const auto recordsApplication = [](const SourceUnit &unit) {
    return unit.recordedBodies ||
           std::ranges::any_of(unit.packageEntries, [](const auto &entry) {
             return entry->application;
           });
  };
  const auto &units = result.sourceGraph.sourceUnits();
  result.preferredPackageSources =
      options.preferPackageSources && !observer && result.sourceValid &&
      result.syntaxValid && result.diagnostics.empty() &&
      !result.hadSuppressedDiagnostics && !options.completionOffset &&
      options.stopAfter == FrontendPhase::Mir &&
      options.rawPointerAudit == RawPointerAuditMode::Off &&
      options.program.kind == ProgramKind::Executable &&
      !options.program.testSuite && options.lowerReachableOnly &&
      options.lowerLibraryReachableOnly && !options.retainApplicationBodies &&
      !options.lowerEntryUnitOnly && includeLibraryBodies &&
      options.trustedBodies == TrustedBodyAnalysis::Reachable &&
      std::ranges::none_of(units, recordsApplication) &&
      std::ranges::any_of(units, [&](const SourceUnit &unit) {
        return !unit.compiledScalarInterface &&
               result.sources.find(unit.path.string()) &&
               std::ranges::any_of(unit.packageEntries, [](const auto &entry) {
                 return !entry->storage.empty();
               });
      });
  TrustedBodyAnalysis trustedBodies = result.preferredPackageSources
                                          ? TrustedBodyAnalysis::Complete
                                          : options.trustedBodies;
  bool bindPackages = !result.preferredPackageSources;
  std::unordered_set<const FunctionDecl *> packageSources;
  const char *trace = std::getenv("GTI_TRACE_PACKAGE_SOURCE_RETRY");
  const bool tracePackageRetry = trace && std::string_view(trace) == "1";
  const auto useCompletePackageSources = [&] {
    result.retriedPackageSources =
        std::ranges::none_of(units, recordsApplication);
    bindPackages = false;
    packageSources.clear();
    if (tracePackageRetry)
      std::fprintf(stderr, "gti package source retry: complete\n");
  };
  const auto confirmFailedSelectedPackages = [&] {
    if (!bindPackages || packageSources.empty() ||
        (options.cancellation &&
         options.cancellation->load(std::memory_order_relaxed)))
      return false;
    useCompletePackageSources();
    trustedBodies = TrustedBodyAnalysis::Complete;
    return true;
  };
  const auto applyAuditPolicy = [&] {
    if (!options.reportLibraryAuditFindings)
      dropTrustedAuditFindings(result.diagnostics, result.sourceGraph);
    if (promoteRawAuditDiagnostics(result.diagnostics, options.rawPointerAudit))
      result.semanticValid = false;
  };
  for (std::size_t attempt = 0;; ++attempt) {
    // Dropping package binding also drops the roots for edited functions.
    // A partial graph could then skip uncalled bodies in diagnostic MIR.
    // Decline this replacement so the driver retries the original inputs.
    if (!bindPackages && std::ranges::any_of(units, recordsApplication)) {
      result.diagnosticDemandProofMissing = true;
      result.mirValid = false;
      return result;
    }
    if (prediction)
      prediction->verified = false;
    result.diagnostics.resize(preSemanticDiagnostics);
    CompileLimits semanticLimits = options.limits;
    if (semanticLimits.errorLimit != 0)
      semanticLimits.errorLimit -= errorDiagnosticCount(result.diagnostics);
    semanticOwner = std::make_unique<SemanticVisitor>(
        options.target, &result.sourceGraph, options.toolingOccurrences,
        options.workMetrics, &result.sources, options.rawPointerAudit,
        requireDefinitions, trustedBodies, options.sourceDebugProfile,
        semanticLimits);
    SemanticVisitor &semantic = *semanticOwner;
    std::optional<ApplicationBodyRequest> application;
    if (options.cache && options.reuseApplicationBodies && result.sourceValid &&
        result.syntaxValid && !options.completionOffset &&
        options.rawPointerAudit == RawPointerAuditMode::Off &&
        options.sourceDebugProfile == SourceDebugProfile::None &&
        frontendCacheContext.size() <= 65536) {
      application.emplace(
          *options.cache,
          frontendCacheContext +
              (options.toolingOccurrences ? "\neditor" : "\nbuild") +
              (requireDefinitions ? "\ndefinitions" : "\nsignatures"));
      // Only a complete, closed prefix fixes every input to an imported
      // procedural definition. A shorter fallback or a fresh check has no
      // such proof. The caller's active scopes are checked on every hit.
      if (reuseImports && preamble && options.reuseConstantEvaluations &&
          semanticPreambleDeclarationCount(*preamble) == preambleDeclarations &&
          !options.program.testSuite && result.diagnostics.empty() &&
          !options.bodyStore &&
          !(options.mirVerificationCache &&
            options.mirVerificationCache->stagedDependencies))
        application->prepareMacros(result.sourceGraph,
                                   semanticPreambleIdentity(*preamble));
      semantic.setApplicationBodies(&*application);
    }
    semantic.requireFunctionBodies(requiredBodies);
    semantic.setEnumSwitchCaseSuggestions(options.suggestEnumSwitchCases);
    semantic.setCancellation(options.cancellation);
    semantic.setMemberCompletionQuery(options.memberCompletionQuery &&
                                      options.completionOffset.has_value());
    semantic.setConstantEvaluationReuse(options.reuseConstantEvaluations);
    semantic.setProjectedStoreRecording(options.recordProjectedStores);
    semantic.setLambdaSchemeRecording(options.inspectSemantics ||
                                      options.needsRegionFacts());
    semantic.setProceduralVerificationCache(options.mirVerificationCache,
                                            options.mirLoweringJobs);
    semantic.setConstantInstanceRecording(options.needsRegionFacts());
    semantic.setNativeBorrowCheck(options.borrowCheck.enforce);
    semantic.setMacroUnitObserver(options.onMacroUnit);
    semantic.setConstexprBodyDeferral(options.deferConstexprBodies);
    semantic.setDeclarationsOnly(options.declarationsOnly);
    if (preamble != nullptr) {
      semantic.adoptPreamble(preamble,
                             semanticPreambleDeclarationCount(*preamble));
      if (options.workMetrics != nullptr)
        ++options.workMetrics->semanticPreambleAdoptions;
    }
    if (result.sourceValid && options.instanceCache != nullptr &&
        trustedBodies == TrustedBodyAnalysis::Reachable)
      semantic.useInstanceAnalysisCache(
          options.instanceCache,
          frontendCacheContext +
              (preamble == nullptr
                   ? std::string{}
                   : "\npreamble:" +
                         std::to_string(semanticPreambleIdentity(*preamble))),
          false, options.reuseInstancesWithinAnalysis);
    else if (result.sourceValid && options.reuseInstancesWithinAnalysis &&
             options.instanceCache == nullptr &&
             trustedBodies == TrustedBodyAnalysis::Reachable)
      // Its entries live only as long as this analysis, so nothing bounds
      // them below the analysis itself.
      semantic.useInstanceAnalysisCache(
          std::make_shared<InstanceAnalysisCache>(InstanceAnalysisCacheLimits{
              .maximumEntries = std::numeric_limits<std::size_t>::max(),
              .maximumEstimatedBytes = std::numeric_limits<std::size_t>::max(),
              .maximumGenerations = 1}),
          frontendCacheContext, true);
    if (options.workMetrics != nullptr && attempt == 0) {
      for (const SourceUnitId unitId : result.sourceGraph.compilationOrder()) {
        if (const SourceUnit *unit = result.sourceGraph.findUnit(unitId)) {
          options.workMetrics->semanticallyAnalyzedUnits.push_back(
              unit->path.string());
        }
      }
    }
    const auto semanticStart = std::chrono::steady_clock::now();
    {
      const PhaseTimeScope timeScope("gti-semantics");
      const ProgressScope progress(options.progress, ProgressPhase::Checking);
      if (observer && attempt == 0 && result.sourceValid &&
          result.syntaxValid) {
        result.semanticValid = semantic.check(
            result.program,
            [&](std::span<const Diagnostic> diagnostics) {
              observer(DiagnosticStage::Declaration, result, semantic.model(),
                       diagnostics);
            },
            [&] {
              if (hasErrorDiagnostics(semantic.errors()))
                observer(DiagnosticStage::Declaration, result, semantic.model(),
                         semantic.errors());
              else {
                observer(DiagnosticStage::Registered, result, semantic.model(),
                         {});
                if (const auto &candidate = result.editedLookup) {
                  const auto &token = candidate->token;
                  const auto lookup = semantic.diagnoseRegisteredLookup(
                      result.program, result.sources, token,
                      candidate->function, options.cancellation,
                      options.editedRange && options.editedRange->requiredLocal
                          ? &*options.editedRange->requiredLocal
                          : nullptr);
                  if (lookup && (lookup->empty() ? candidate->recheck
                                                 : candidate->uniqueSpelling))
                    observer(DiagnosticStage::Lookup, result, semantic.model(),
                             *lookup);
                }
              }
            });
      } else {
        result.semanticValid = semantic.check(result.program);
      }
      if (semantic.cancelled()) {
        // A superseded editor snapshot: no later phase runs and no instance
        // analysis is published.
        result.cancelled = true;
        return result;
      }
      if (result.semanticValid) {
        result.semanticValid =
            semantic.applyProgramRequest(result.program, options.program);
      }
    }
    if (options.workMetrics != nullptr) {
      options.workMetrics->semanticMicroseconds += static_cast<std::size_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - semanticStart)
              .count());
    }
    // Whether the request is repeated with bodies that it lacked. Each repeat
    // has to require a new one, so there are at most as many as bodies.
    const auto repeatWith =
        [&](const std::vector<const FunctionDecl *> &missing) {
          if (!result.sourceValid || options.completionOffset ||
              trustedBodies != TrustedBodyAnalysis::Reachable)
            return false;
          const std::size_t previousCount = requiredBodies.size();
          requiredBodies.insert(missing.begin(), missing.end());
          if (requiredBodies.size() == previousCount)
            return false;
          if (options.workMetrics != nullptr)
            ++options.workMetrics->semanticDemandRounds;
          if (attempt >= 2) {
            trustedBodies = TrustedBodyAnalysis::Complete;
            countWork(WorkKind::InstanceDemandFallbacks);
            if (options.workMetrics != nullptr)
              ++options.workMetrics->semanticDemandFallbacks;
          }
          return true;
        };
    // The lifetime check refuses a constant whose code is missing. That is no
    // verdict yet, so it is not reported before the repeat. Without a new body
    // the refusal stands.
    if (repeatWith(semantic.bodiesMissingInConstants()))
      continue;
    if (prediction && !result.semanticValid) {
      if (confirmFailedSelectedPackages())
        continue;
      return result;
    }
    if (result.sourceValid && result.semanticValid &&
        options.program.testSuite && (!testDiscoveryComplete || prediction) &&
        !options.completionOffset) {
      testDiscoveryComplete = true;
      SourceUnit *entry =
          result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
      result.testCases.clear();
      TestCaseFunctions caseFunctions;
      for (const FunctionInfo *function : semantic.model().testFunctions()) {
        const SourceUnit *unit =
            result.sourceGraph.findUnit(function->sourceUnit);
        if (entry != nullptr && unit != nullptr &&
            isSuiteUnit(result.sourceGraph, *entry, *unit)) {
          const std::string name =
              function->declaration->generatedTestCaseName().empty()
                  ? function->qualifiedName
                  : function->declaration->generatedTestCaseName();
          if (!caseFunctions.emplace(name, function->qualifiedName).second) {
            result.diagnostics.push_back(
                makeDiagnostic(DiagnosticId::InvalidFunctionContract,
                               function->declaration->name(),
                               {"Duplicate test identity '" + name + "'."}));
            result.semanticValid = false;
          }
          result.testCases.push_back(name);
        }
      }
      std::sort(result.testCases.begin(), result.testCases.end());
      if (prediction) {
        if (!entry || !result.semanticValid ||
            caseFunctions != prediction->cases ||
            !semantic.model().executableEntryDiagnostic(
                entry->id, entry->path.string(), true) ||
            semantic.model().executableEntryDiagnostic(entry->id,
                                                       entry->path.string())) {
          if (confirmFailedSelectedPackages())
            continue;
          return result;
        }
        prediction->verified = true;
      } else if (result.semanticValid && !result.testCases.empty() &&
                 entry != nullptr) {
        if (!semantic.model().executableEntryDiagnostic(entry->id,
                                                        entry->path.string())) {
          result.diagnostics.push_back(makeDiagnostic(
              DiagnosticId::InvalidFunctionContract,
              SourceSpan{entry->path.string(), 0, 0, 1},
              {"An annotated test suite supplies its own entry point; remove "
               "the suite's main or use a separate legacy test target."}));
          result.semanticValid = false;
        } else if (options.synthesizeTestEntry) {
          if (appendTestDispatcher(result, *entry, caseFunctions))
            continue;
          result.semanticValid = false;
        }
      }
    }
    append(result.diagnostics, notOverlooked(semantic.errors(), 0, options));
    if (options.overlook && result.sourceValid && result.syntaxValid &&
        !hasErrorDiagnostics(result.diagnostics))
      result.semanticValid = true;
    if (applyErrorLimit(result.diagnostics, options.limits.errorLimit)) {
      if (confirmFailedSelectedPackages())
        continue;
      result.stoppedAtPrimaryCheck = attempt == 0 && !options.completionOffset;
      return result;
    }
    std::size_t semanticDiagnosticCount = semantic.errors().size();
    // Complete the requested inference phases before applying CI policy, so
    // Strict and Warn discover the same concrete bodies and audit findings.
    const bool discoveredTestEntry = options.program.testSuite &&
                                     !options.synthesizeTestEntry &&
                                     !result.testCases.empty();
    if (options.requireEntryPoint && !discoveredTestEntry &&
        result.sourceValid && result.syntaxValid && result.semanticValid &&
        !options.completionOffset) {
      const SourceUnit *entry =
          result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
      if (auto diagnostic = semantic.model().executableEntryDiagnostic(
              result.sourceGraph.entryUnit(),
              entry == nullptr ? entryPath.string() : entry->path.string())) {
        if (options.program.testSuite && result.testCases.empty()) {
          diagnostic->message = "Test target requires an annotated test "
                                "function or a global main definition.";
          diagnostic->hints.emplace_back(
              "Define [[test]] void name() {} for an automatically reported, "
              "isolated test suite.");
        }
        result.diagnostics.push_back(std::move(*diagnostic));
        result.semanticValid = false;
      }
    }
    // Request-level net (#398): a compile-time path that needed a deferred
    // body where it could not be completed leaves a need behind. Whatever
    // the request's validity, it is repeated with those bodies required,
    // under the same bounded rounds as late demand, so a missed demand site
    // costs time rather than correctness. The corpus asserts it never fires.
    if (repeatWith(semantic.unmetBodyDemands()))
      continue;
    if (!result.semanticValid && confirmFailedSelectedPackages())
      continue;
    if (observer && !reportedTypeChecking && result.sourceValid &&
        result.syntaxValid && !options.completionOffset) {
      observer(DiagnosticStage::TypeChecking, result, semantic.model(),
               result.diagnostics);
      reportedTypeChecking = true;
    }
    if (!result.sourceValid || !result.semanticValid ||
        options.completionOffset ||
        options.stopAfter == FrontendPhase::Semantics) {
      result.stoppedAtPrimaryCheck = attempt == 0 && !options.completionOffset;
      semantic.setApplicationBodies(nullptr);
      if (options.inspectSemantics && result.sourceValid &&
          result.semanticValid)
        options.inspectSemantics(semantic, result);
      result.semantics = semantic.takeModel();
      applyAuditPolicy();
      if (options.retainBodyQueryContext && result.stoppedAtPrimaryCheck &&
          result.sourceValid && result.syntaxValid && !result.semanticValid &&
          !result.hadSuppressedDiagnostics && !result.diagnostics.empty() &&
          result.diagnostics.size() <= 2) {
        // One existing error and, at most, one more in the edited function.
        const auto *entry =
            result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
        if (entry &&
            std::ranges::all_of(result.diagnostics, [&](const auto &d) {
              return d.phase == DiagnosticPhase::Semantics &&
                     d.severity == DiagnosticSeverity::Error &&
                     d.primary.source == entry->path.string() &&
                     editedFunction(result.program.declarations(),
                                    d.primary.source, d.primary.start,
                                    d.primary.end);
            })) {
          semantic.detachBodyQueryContext();
          result.bodyQueryContext = std::move(semanticOwner);
        }
      }
      return result;
    }

    bool retryingPackageSources = !packageSources.empty();
    bool restartWithSelectedBodies = false;
    const auto resetLowering = [&] {
      result.inspectionGap.clear();
      result.leftToBuild = 0;
      result.qualifiedRegions.reset();
      result.regionObservation.reset();
      result.nativeRegionProof_.reset();
      result.semanticValid = true;
      result.mirBorrowRejected = false;
      result.hirValid = result.failureMetadataValid = result.mirValid = false;
      result.mir = {};
      result.failureMetadata = {};
      result.hir = {};
      hir = {};
    };
    for (;;) {
      std::optional<LoweringReuse> lowerings;
      if (options.mirVerificationCache && result.syntaxValid &&
          options.sourceDebugProfile == SourceDebugProfile::None &&
          options.rawPointerAudit == RawPointerAuditMode::Off &&
          options.stopAfter == FrontendPhase::Mir &&
          frontendCacheContext.size() <= 65536)
        lowerings.emplace(*options.mirVerificationCache, frontendCacheContext,
                          options.workMetrics);
      auto *reuse = lowerings ? &*lowerings : nullptr;
      hir = lowerHir(result, semantic, includeLibraryBodies, bindPackages,
                     packageSources, reuse);
      if (retryingPackageSources && options.cancellation &&
          options.cancellation->load(std::memory_order_relaxed)) {
        resetLowering();
        result.cancelled = true;
        semantic.setApplicationBodies(nullptr);
        return result;
      }
      // Late demand may report diagnostics in the bodies it analysed.
      const auto &semanticErrors = semantic.errors();
      for (Diagnostic &found : notOverlooked(
               std::vector<Diagnostic>(
                   semanticErrors.begin(),
                   semanticErrors.begin() +
                       static_cast<std::ptrdiff_t>(
                           hir.ownDiagnostics.value_or(semanticErrors.size()))),
               semanticDiagnosticCount, options))
        result.diagnostics.push_back(std::move(found));
      semanticDiagnosticCount = semanticErrors.size();
      // As above, for a constant that only the lowering asks for.
      if (trustedBodies == TrustedBodyAnalysis::Reachable) {
        std::vector<const FunctionDecl *> missing =
            semantic.bodiesMissingInConstants();
        std::erase_if(missing, [&](const FunctionDecl *body) {
          return requiredBodies.contains(body);
        });
        if (!missing.empty()) {
          hir.requiredSemanticBodies.insert(hir.requiredSemanticBodies.end(),
                                            missing.begin(), missing.end());
          break;
        }
      }
      if (errorLimitReached(hir.diagnostics, options.limits.errorLimit) ||
          errorLimitReached(result.diagnostics, options.limits.errorLimit)) {
        if (retryingPackageSources)
          break;
        append(result.diagnostics, hir.diagnostics);
        applyErrorLimit(result.diagnostics, options.limits.errorLimit);
        result.semanticValid = false;
        return result;
      }
      if (semantic.lateDemandFailed()) {
        for (const FunctionDecl *body : semantic.lateDemandedBodies())
          hir.requiredSemanticBodies.push_back(body);
      }
      // The net again: concrete discovery can leave a need that late demand
      // could not meet.
      if (trustedBodies == TrustedBodyAnalysis::Reachable)
        for (const FunctionDecl *body : semantic.unmetBodyDemands())
          hir.requiredSemanticBodies.push_back(body);

      if (retryingPackageSources &&
          (semantic.lateDemandFailed() || hir.omittedInstanceBodies != 0 ||
           !hir.valid() || !hir.diagnostics.empty() ||
           !result.diagnostics.empty()))
        break;
      if (!hir.requiredSemanticBodies.empty() &&
          trustedBodies != TrustedBodyAnalysis::Complete)
        break;
      if (hir.requiredSemanticBodies.empty() && !retryingPackageSources)
        semantic.publishInstanceAnalyses();

      const bool canConfirm = options.confirmSignatureOnlyMir &&
                              !includeLibraryBodies &&
                              hir.omittedInstanceBodies != 0;
      // Proving a forbidden parameter store absent needs the retaining
      // effects of callees. A signature-only helper can hide a write even
      // when the partial program has no diagnostics to trigger a retry.
      if (!includeLibraryBodies && hir.omittedInstanceBodies != 0 &&
          std::ranges::any_of(
              hir.program.functionInstances(), [](const auto &fn) {
                return std::ranges::any_of(
                    fn.declaredStores,
                    [](const auto &store) { return !store.permitted; });
              })) {
        includeLibraryBodies = true;
        result.confirmedWithLibraryBodies = true;
        hir = {};
        continue;
      }
      // A speculative MIR diagnostic belongs only to this lowering. Keep
      // diagnostics from the primary semantic check, including late demands.
      std::vector<Diagnostic> primaryDiagnostics;
      if (canConfirm)
        primaryDiagnostics = result.diagnostics;
      const bool cleanSemantics = result.diagnostics.empty();
      std::unordered_set<const FunctionDecl *> candidates;
      verifyLowering(entryPath, result, hir, semantic, reuse, candidates);
      // What only the imported files' bodies reported is not of this lowering.
      semanticDiagnosticCount = semantic.errors().size();
      if (!hir.requiredSemanticBodies.empty() && !wasCancelled(options) &&
          trustedBodies != TrustedBodyAnalysis::Complete)
        break;
      applyAuditPolicy();
      if (canConfirm &&
          result.needsLibraryBodyConfirmation(hir.omittedInstanceBodies) &&
          !(options.cancellation &&
            options.cancellation->load(std::memory_order_relaxed))) {
        result.confirmedWithLibraryBodies = true;
        includeLibraryBodies = true;
        result.diagnostics = std::move(primaryDiagnostics);
        resetLowering();
        continue;
      }
      const bool cancelled =
          result.cancelled ||
          (options.cancellation &&
           options.cancellation->load(std::memory_order_relaxed));
      if (cancelled) {
        result.cancelled = true;
        result.nativeRegionProof_.reset();
        result.regionObservation.reset();
        if (retryingPackageSources)
          resetLowering();
      }
      if (retryingPackageSources && !cancelled) {
        if (!result.canGenerateCode() || !result.diagnostics.empty() ||
            result.hadSuppressedDiagnostics)
          break;
        semantic.publishInstanceAnalyses();
      }
      // A package's function says which storage it accesses, but not which
      // part of it. If that rejects the program, judge it by the sources.
      if (!cancelled && result.mirBorrowRejected && bindPackages &&
          std::ranges::any_of(result.hir.packageEntries(), [](const auto &row) {
            return !row.second.record->application &&
                   !row.second.storage.empty();
          })) {
        // Partial application records can omit bodies and assume previous
        // call targets. Demand selected definitions in a fresh semantic
        // analysis for these builds, never in their partial environment.
        const bool reachable = trustedBodies == TrustedBodyAnalysis::Reachable;
        const bool reuseSemantics =
            reachable && includeLibraryBodies &&
            hir.omittedInstanceBodies == 0 && cleanSemantics &&
            !result.hadSuppressedDiagnostics &&
            options.rawPointerAudit == RawPointerAuditMode::Off &&
            std::ranges::none_of(units, recordsApplication);
        if (reachable && !candidates.empty()) {
          packageSources = std::move(candidates);
          if (tracePackageRetry)
            std::fprintf(stderr,
                         "gti package source retry: selective bodies=%zu\n",
                         packageSources.size());
          if (!reuseSemantics) {
            requiredBodies.insert(packageSources.begin(), packageSources.end());
            restartWithSelectedBodies = true;
            break;
          }
        } else {
          useCompletePackageSources();
          if (!reuseSemantics)
            break;
        }
        result.diagnostics.clear();
        resetLowering();
        retryingPackageSources = true;
        continue;
      }
      if (application && result.canGenerateCode() &&
          result.diagnostics.empty() && !result.hadSuppressedDiagnostics &&
          !result.cancelled &&
          !(options.cancellation &&
            options.cancellation->load(std::memory_order_relaxed)))
        application->publish();
      semantic.setApplicationBodies(nullptr);
      if (options.inspectSemantics && result.sourceValid &&
          result.semanticValid)
        options.inspectSemantics(semantic, result);
      result.semantics = semantic.takeModel();
      if (reuse && result.canGenerateCode() && !result.cancelled &&
          !result.hadSuppressedDiagnostics && result.diagnostics.empty() &&
          !(options.cancellation &&
            options.cancellation->load(std::memory_order_relaxed)))
        reuse->publish(result.hir, result.mir);
      if (options.retainBodyQueryContext) {
        semantic.detachBodyQueryContext();
        result.bodyQueryContext = std::move(semanticOwner);
      } else {
        BackgroundRelease::release(
            std::shared_ptr<SemanticVisitor>(std::move(semanticOwner)));
      }
      return result;
    }
    if (restartWithSelectedBodies) {
      resetLowering();
      continue;
    }
    // A failed selective retry, including late demand and diagnostic limits,
    // requires fresh complete source verification before reporting a failure.
    if (!packageSources.empty())
      useCompletePackageSources();
    // Re-enter the existing bounded demand loop if lowering discovered a
    // primary body it could not check with this semantic environment.
    const std::size_t previousCount = requiredBodies.size();
    requiredBodies.insert(hir.requiredSemanticBodies.begin(),
                          hir.requiredSemanticBodies.end());
    if (options.workMetrics != nullptr)
      ++options.workMetrics->semanticDemandRounds;
    if (!bindPackages || attempt >= 2 ||
        previousCount == requiredBodies.size()) {
      trustedBodies = TrustedBodyAnalysis::Complete;
      countWork(WorkKind::InstanceDemandFallbacks);
      if (options.workMetrics != nullptr)
        ++options.workMetrics->semanticDemandFallbacks;
    }
    // Destroy partial instance models before replacing their base snapshot.
    resetLowering();
  }
}

HirLoweringResult Frontend::lowerHir(
    const FrontendResult &result, SemanticVisitor &semantic,
    bool includeLibraryBodies, bool bindPackages,
    const std::unordered_set<const FunctionDecl *> &packageSources,
    LoweringReuse *reuse, bool importedBodies) const {
  if (options.workMetrics != nullptr)
    ++(importedBodies ? options.workMetrics->importedBodyPasses
                      : options.workMetrics->hirPasses);
  // With the imported files' bodies, this lowers what a build does.
  const bool entryOnly = options.lowerEntryUnitOnly && !importedBodies;
  const bool reachableOnly = options.lowerReachableOnly || importedBodies;
  const auto hirStart = std::chrono::steady_clock::now();
  const std::size_t lateDemandStart =
      options.workMetrics == nullptr
          ? 0
          : options.workMetrics->semanticLateDemandMicroseconds;
  std::optional<std::size_t> ownDiagnostics;
  std::optional<std::chrono::steady_clock::time_point> hirEnd;
  std::optional<FrontendWorkMetrics> ownWork;
  auto hir = [&] {
    const PhaseTimeScope timeScope("gti-hir-lowering");
    const ProgressScope progress(options.progress, ProgressPhase::HirLowering);
    HirLoweringScope scope{
        .errorLimit = options.limits.errorLimit == 0
                          ? 0
                          : options.limits.errorLimit -
                                errorDiagnosticCount(result.diagnostics),
        .reachablePrefix = reachableOnly,
        .expressionCache =
            importedBodies ? nullptr : options.hirExpressions.get(),
        .reuse = reuse};
    if (reachableOnly && !entryOnly) {
      std::vector<std::pair<std::size_t, std::size_t>> complete;
      for (const SourceUnit &unit : result.sourceGraph.sourceUnits()) {
        if (!unit.recordedBodies &&
            (unit.entry || (!result.sourceGraph.isCompilerTrusted(unit.id) &&
                            !unit.verifiedPackageBodies)) &&
            unit.declarationCount != 0) {
          complete.emplace_back(unit.declarationStart, unit.declarationCount);
        }
      }
      // Every application body must reach the MIR borrow checker. When
      // library declarations are lowered completely too, the application
      // units are lowered first so the check need not see the rest.
      if (options.lowerLibraryReachableOnly || importedBodies)
        scope.completeDeclarations = std::move(complete);
      else
        scope.borrowCheckedDeclarations = std::move(complete);
    }
    if (entryOnly) {
      if (const SourceUnit *entry =
              result.sourceGraph.findUnit(result.sourceGraph.entryUnit())) {
        scope.entryDeclarations = {entry->declarationStart,
                                   entry->declarationCount};
      }
    }
    for (const SourceUnit &unit : result.sourceGraph.sourceUnits())
      if (result.sourceGraph.isCompilerTrusted(unit.id))
        scope.trustedSources.push_back(unit.path.string());
    // MIR lowers an omitted instance as a signature-only declaration, so
    // omission applies to analysis through HIR and through MIR alike; see
    // FrontendOptions::lowerLibraryOnlyInstanceBodies.
    if (!includeLibraryBodies) {
      scope.omitLibraryOnlyBodies = true;
      for (const SourceUnit &unit : result.sourceGraph.sourceUnits())
        if (result.sourceGraph.isCompilerTrusted(unit.id))
          scope.trustedUnits.push_back(unit.id);
    }
    if (options.lowerReachableOnly && includeLibraryBodies &&
        !options.lowerEntryUnitOnly && bindPackages &&
        !(options.borrowCheck.require ||
          (options.inspectMir && options.inspectionOnly)))
      scope.packageGraph = &result.sourceGraph;
    scope.packageSources = &packageSources;
    scope.packageConstructors = options.retainApplicationBodies;
    // The RFC 0021 check judges what nothing calls (gti#1187) and what only
    // constants run.
    scope.inspectsApart = options.needsRegionFacts();
    scope.beforeInspected = [&] {
      ownDiagnostics = semantic.errors().size();
      hirEnd = std::chrono::steady_clock::now();
      if (options.workMetrics)
        ownWork = *options.workMetrics;
    };
    scope.overlook = options.overlook;
    scope.recordWrittenUses = options.recordWrittenUses;
    scope.recordDemands =
        options.recordWrittenUses ||
        std::ranges::any_of(result.sourceGraph.sourceUnits(),
                            [](const SourceUnit &unit) {
                              return std::ranges::any_of(
                                  unit.packageEntries, [](const auto &entry) {
                                    return entry && entry->application;
                                  });
                            });
    // Tests lower the limit to reach it with a small program.
    if (const char *limit = std::getenv("GTI_DEMAND_ROW_LIMIT")) {
      const std::string_view text(limit);
      std::size_t value = 0;
      const auto parsed =
          std::from_chars(text.data(), text.data() + text.size(), value);
      if (parsed.ec == std::errc() && parsed.ptr == text.data() + text.size())
        scope.demandRowLimit = value;
    }
    scope.executableRootsOnly =
        options.lowerExecutableRootsOnly || importedBodies;
    return HirLowerer(options.target, scope)
        .lower(result.program, semantic.model(), semantic);
  }();
  // No question of the language was answered with these, whoever asked.
  for (Diagnostic &refusal : semantic.constantRefusals(hir.diagnostics))
    hir.diagnostics.push_back(std::move(refusal));
  if (ownWork)
    *options.workMetrics = std::move(*ownWork);
  if ((hir.ownDiagnostics = ownDiagnostics)) {
    const auto &reported = semantic.errors();
    const auto error = std::find_if(
        reported.begin() + static_cast<std::ptrdiff_t>(*ownDiagnostics),
        reported.end(), [](const auto &found) {
          return found.severity == DiagnosticSeverity::Error;
        });
    if (error != reported.end()) {
      hir.inspected.reset();
      hir.inspectionGap = error->message;
    }
  }
  // An edited application omits the bodies of its previous build. Code among
  // them may create implementations of a dynamic view that this program has
  // no instance of; analysis assumes each with its recorded borrow fact.
  const CheckedPackageEntries *previous = nullptr;
  for (const SourceUnit &unit : result.sourceGraph.sourceUnits())
    for (const auto &entries : unit.packageEntries)
      if (entries && entries->application &&
          (!entries->implementations.empty() ||
           !entries->diagnosticImplementations.empty() ||
           entries->applicationDemands || !entries->pointerFunctions.empty() ||
           !entries->addressTakenLambdas.empty()))
        previous = entries.get();
  // So may an indirect call reach each function whose address it takes.
  if (previous != nullptr && (!previous->pointerFunctions.empty() ||
                              !previous->addressTakenLambdas.empty())) {
    const auto ids =
        persistentInstanceIdentities(semantic.model(), hir.program);
    const auto &names = ids.functions;
    HirProgram::AssumedPointerTargets assumed;
    std::set<std::string> found;
    for (std::size_t index = 0; index < names.size(); ++index)
      if (previous->pointerFunctions.contains(names[index]) &&
          found.insert(names[index]).second)
        assumed.functions.insert(index + 1);
    assumed.incomplete = found.size() != previous->pointerFunctions.size();
    assumed.recorded = previous->pointerFunctions;
    assumed.pointerLambdasStorageFree = previous->pointerLambdasStorageFree &&
                                        !previous->addressTakenLambdas.empty();
    found.clear();
    for (std::size_t index = 0; index < ids.lambdas.size(); ++index) {
      const auto &name = ids.lambdas[index];
      if (previous->addressTakenLambdas.contains(name)) {
        if (!found.insert(name).second) {
          assumed.missingLambda = true;
          assumed.pointerLambdasStorageFree = false;
        }
        assumed.lambdas.insert(index + 1);
      }
    }
    assumed.missingLambda |=
        found.size() != previous->addressTakenLambdas.size();
    const auto projectAssumed = [&](const HirProgram &scope) {
      auto prefix = assumed;
      prefix.incomplete |= std::erase_if(prefix.functions, [&](const auto id) {
                             return id > scope.functionInstances().size();
                           }) != 0;
      prefix.missingLambda |= std::erase_if(prefix.lambdas, [&](const auto id) {
                                return id > scope.lambdaInstances().size();
                              }) != 0;
      return prefix;
    };
    if (hir.borrowChecked)
      hir.borrowChecked->setAssumedPointerTargets(
          projectAssumed(*hir.borrowChecked));
    if (hir.reachable)
      hir.reachable->setAssumedPointerTargets(projectAssumed(*hir.reachable));
    hir.program.setAssumedPointerTargets(std::move(assumed));
  }
  if (previous != nullptr && !previous->implementations.empty()) {
    const auto shapes = applicationClassShapes(semantic.model(), hir.program);
    const auto hiddenFor = [&](std::size_t count) {
      // A concrete implementation created only by the diagnostic suffix is
      // still hidden from this prefix, even though the full HIR can name it.
      const std::set<std::string> present(shapes.begin(),
                                          shapes.begin() + count);
      HirProgram::HiddenImplementations hidden;
      for (std::size_t index = 0; index < count; ++index) {
        const auto recorded = previous->implementations.find(shapes[index]);
        if (shapes[index].empty() ||
            recorded == previous->implementations.end())
          continue;
        for (const auto &[shape, borrowFree] : recorded->second)
          if (!present.contains(shape))
            hidden[index + 1].emplace(shape, borrowFree);
      }
      return hidden;
    };
    if (hir.borrowChecked)
      hir.borrowChecked->setHiddenImplementations(
          hiddenFor(hir.borrowChecked->classInstances().size()));
    if (hir.reachable)
      hir.reachable->setHiddenImplementations(
          hiddenFor(hir.reachable->classInstances().size()));
    hir.program.setHiddenImplementations(hiddenFor(shapes.size()));
  }
  if (options.workMetrics != nullptr) {
    // Late demand runs inside HIR discovery but is semantic work.
    const std::size_t lateDemand =
        options.workMetrics->semanticLateDemandMicroseconds - lateDemandStart;
    const auto elapsed = static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            hirEnd.value_or(std::chrono::steady_clock::now()) - hirStart)
            .count());
    options.workMetrics->semanticMicroseconds += lateDemand;
    options.workMetrics->hirMicroseconds +=
        elapsed > lateDemand ? elapsed - lateDemand : 0;
    options.workMetrics->hirFunctionInstances =
        hir.program.functionInstances().size();
    options.workMetrics->hirOmittedInstanceBodies = hir.omittedInstanceBodies;
  }
  return hir;
}

struct Frontend::WholeJudgment {
  RegionCheckReport report;
  std::vector<Diagnostic> errors;
  std::string mir;
};

std::optional<Frontend::WholeJudgment>
Frontend::judgeWithImports(const std::filesystem::path &entryPath,
                           const FrontendResult &result,
                           SemanticVisitor &semantics,
                           std::vector<const FunctionDecl *> &missing) const {
  // Code that is not here cannot be judged.
  for (const SourceUnit &unit : result.sourceGraph.sourceUnits())
    if (unit.recordedBodies || unit.compiledScalarInterface ||
        unit.verifiedPackageBodies)
      return std::nullopt;
  if (wasCancelled(options))
    return std::nullopt;
  const PhaseTimeScope timeScope("region-check-imported-bodies");
  const UncountedWork uncounted;
  const std::size_t before = semantics.errors().size();
  HirLoweringResult hir =
      lowerHir(result, semantics, true, false, {}, nullptr, true);
  if (wasCancelled(options))
    return std::nullopt;
  missing = std::move(hir.requiredSemanticBodies);
  const auto need = [&](const std::vector<const FunctionDecl *> &bodies) {
    missing.insert(missing.end(), bodies.begin(), bodies.end());
  };
  if (options.trustedBodies == TrustedBodyAnalysis::Reachable) {
    need(semantics.bodiesMissingInConstants());
    need(semantics.unmetBodyDemands());
  }
  if (semantics.lateDemandFailed())
    need(semantics.lateDemandedBodies());
  const auto &reported = semantics.errors();
  if (!missing.empty() || !hir.valid() || !hir.inspectionGap.empty() ||
      hir.omittedInstanceBodies != 0 || hasErrorDiagnostics(hir.diagnostics) ||
      std::any_of(reported.begin() + static_cast<std::ptrdiff_t>(before),
                  reported.end(), [](const auto &found) {
                    return found.severity == DiagnosticSeverity::Error;
                  }))
    return std::nullopt;
  const HirProgram &program = hir.inspected ? *hir.inspected : hir.program;
  const FailureMetadataBuildResult metadata = FailureMetadataBuilder().build(
      result.sourceGraph, result.sources, program, entryPath);
  if (!metadata.valid())
    return std::nullopt;
  const ProgressScope progress(options.progress, ProgressPhase::MirLowering);
  const mir_detail::NativeBorrowVerification native;
  MirLowerer lowerer;
  lowerer.nativeVerification = options.borrowCheck.enforce ? &native : nullptr;
  lowerer.functionJobs = options.mirLoweringJobs;
  lowerer.recordScopeEnds = true;
  const MirLoweringResult made =
      lowerer.lowerForDiagnostics(program, metadata.metadata);
  if (!made.valid() || !made.errors.empty() || !made.diagnostics.empty() ||
      wasCancelled(options))
    return std::nullopt;
  const bool digests =
      options.regionObservation.enabled && options.regionObservation.digests;
  WholeJudgment whole;
  whole.report = checkRegions(program, made.program, semantics, digests);
  if (wasCancelled(options))
    return std::nullopt;
  settleRegionBodies(program, made.program, semantics, whole.report, digests);
  whole.errors = regionCheckDiagnostics(
      whole.report, program, made.program, result.sources, entryPath.string(),
      options.borrowCheck.proofHints, mayLackDefinitions(options),
      &result.sourceGraph);
  if (options.regionObservation.enabled && options.regionObservation.retainMir)
    whole.mir = MirPrinter().print(made.program);
  return whole;
}

void Frontend::verifyLowering(
    const std::filesystem::path &entryPath, FrontendResult &result,
    HirLoweringResult &hir, SemanticVisitor &semantics, LoweringReuse *reuse,
    std::unordered_set<const FunctionDecl *> &retrySources) const {
  const SemanticModel &model = semantics.model();
  result.hirValid = hir.valid();
  if (const char *trace = std::getenv("GTI_TRACE_HIR_DEMANDS");
      trace && std::string_view(trace) == "1") {
    if (hir.demands)
      std::fprintf(stderr,
                   "gti hir demands: roots=%zu edges=%zu "
                   "unresolved=%zu closed=%d complete=%d\n",
                   hir.demands->roots.size(), hir.demands->edges.size(),
                   hir.demands->unresolvedOwners.size(), hir.demands->closed,
                   hir.demands->complete);
    else
      std::fprintf(stderr, "gti hir demands: unavailable%s\n",
                   hir.demandsTooLarge ? " (too large)" : "");
  }
  result.applicationDemands.reset();
  result.applicationDemandsTooLarge = hir.demandsTooLarge;
  result.diagnosticInventory.reset();
  result.reusedDiagnosticInventory = false;
  result.diagnosticDemandProofMissing = false;
  if (result.hirValid && hir.demands && hir.demands->closed)
    result.applicationDemands =
        applicationDemandGraph(model, hir.program, *hir.demands);
  // The edited HIR omits application bodies that were checked in the
  // producer. Its new body demands must match that producer before the old
  // diagnostic-only dynamic implementations may be assumed by MIR's borrow
  // check. A failed or ambiguous proof leaves the ordinary full retry intact.
  const CheckedPackageEntries *previous = nullptr;
  bool ambiguousApplication = false;
  for (const SourceUnit &unit : result.sourceGraph.sourceUnits())
    for (const auto &entry : unit.packageEntries)
      if (entry && entry->application) {
        if (previous && previous != entry.get())
          ambiguousApplication = true;
        previous = entry.get();
      }
  // An unavailable producer inventory is not a checked empty inventory.
  // When the diagnostic and executable implementation maps agree, the
  // existing executable inventory proof already covers every dynamic target.
  // Otherwise omitted diagnostic targets require a proved closure; an absent
  // graph or incomplete current prefix forces a full retry.
  const bool needsDiagnosticProof =
      previous && !options.retainApplicationBodies &&
      (!previous->diagnosticInventoryKnown ||
       (previous->diagnosticSuffixPresent &&
        previous->diagnosticImplementations != previous->implementations));
  const bool matchedDiagnosticProof =
      needsDiagnosticProof && previous->applicationRootsStable &&
      result.hirValid && !ambiguousApplication &&
      previous->applicationDemands && result.applicationDemands &&
      applicationDemandClosureMatches(*previous->applicationDemands,
                                      *result.applicationDemands,
                                      previous->edited);
  result.diagnosticDemandProofMissing =
      needsDiagnosticProof && !matchedDiagnosticProof;
  if (const char *trace = std::getenv("GTI_TRACE_HIR_DEMANDS");
      trace && std::string_view(trace) == "1" && previous)
    std::fprintf(
        stderr,
        "gti diagnostic demand proof: old=%d observed=%d "
        "diagnostic=%zu known=%d suffix=%d edited=%zu prefix=%d matched=%d\n",
        previous->applicationDemands != nullptr,
        result.applicationDemands.has_value(),
        previous->diagnosticImplementations.size(),
        previous->diagnosticInventoryKnown, previous->diagnosticSuffixPresent,
        previous->edited.size(), hir.reachable.has_value(),
        matchedDiagnosticProof);
  // Without a diagnostic suffix, one program serves the diagnostic and the
  // executable check. Keep the executable assumptions for the latter.
  std::optional<HirProgram::HiddenImplementations> executableHidden;
  if (matchedDiagnosticProof) {
    if (!hir.reachable)
      executableHidden = hir.program.hiddenImplementations();
    const auto shapes = applicationClassShapes(model, hir.program);
    const auto assumeDiagnostic = [&](HirProgram &checked) {
      const std::size_t count = checked.classInstances().size();
      const std::set<std::string> present(shapes.begin(),
                                          shapes.begin() + count);
      auto hidden = checked.hiddenImplementations();
      for (std::size_t index = 0; index < count; ++index) {
        const auto recorded =
            previous->diagnosticImplementations.find(shapes[index]);
        if (shapes[index].empty() ||
            recorded == previous->diagnosticImplementations.end())
          continue;
        for (const auto &[shape, borrowFree] : recorded->second) {
          if (present.contains(shape))
            continue;
          const auto [found, inserted] =
              hidden[index + 1].emplace(shape, borrowFree);
          if (!inserted)
            found->second = found->second && borrowFree;
        }
      }
      checked.setHiddenImplementations(std::move(hidden));
    };
    if (hir.borrowChecked)
      assumeDiagnostic(*hir.borrowChecked);
    assumeDiagnostic(hir.program);
    result.reusedDiagnosticInventory = true;
  }
  result.hir = std::move(hir.program);
  append(result.diagnostics, notOverlooked(hir.diagnostics, 0, options));
  if (applyErrorLimit(result.diagnostics, options.limits.errorLimit)) {
    result.semanticValid = false;
    return;
  }
  // Concrete instance discovery can demand semantic analysis while lowering
  // HIR. Its source errors are still semantic failures, not valid semantics
  // followed by an unexplained HIR failure.
  result.semanticValid =
      result.semanticValid &&
      std::none_of(result.diagnostics.begin(), result.diagnostics.end(),
                   [](const Diagnostic &diagnostic) {
                     return diagnostic.phase == DiagnosticPhase::Semantics &&
                            diagnostic.severity == DiagnosticSeverity::Error;
                   });
  if (!result.hirValid && !hasErrorDiagnostics(result.diagnostics)) {
    const SourceUnit *entry =
        result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
    std::string message =
        "Internal compiler error: failed to construct valid HIR.";
    const auto verification = verifyHirProgramPlans(model, result.hir);
    constexpr std::size_t maximumReportedDetails = 5;
    for (std::size_t index = 0;
         index < verification.errors.size() && index < maximumReportedDetails;
         ++index) {
      message += " " + verification.errors[index] + ".";
    }
    result.diagnostics.push_back(makeDiagnostic(
        "GTI-B0001", DiagnosticPhase::Backend,
        SourceSpan{entry == nullptr ? entryPath.string() : entry->path.string(),
                   0, 0, 1},
        std::move(message)));
  }
  // A program the parser recovered (analyzeRecoveredProgram) stops here.
  // Semantics stays quiet about recovered nodes to avoid cascades, so their
  // bodies can be incomplete; MIR checks only programs that parsed, and the
  // parse error is the program's diagnostic.
  if (!result.syntaxValid || !result.semanticValid || !result.hirValid ||
      options.stopAfter == FrontendPhase::Hir) {
    return;
  }
  // A superseded editor snapshot stops before MIR instead of lowering bodies
  // whose diagnostics would be discarded. HIR's completed instance analyses
  // were published above and remain valid for later snapshots.
  if (options.cancellation != nullptr &&
      options.cancellation->load(std::memory_order_relaxed)) {
    result.cancelled = true;
    return;
  }
  // Executable lowering needs only what the program roots reach. Lowering the
  // complete program above has already reported every diagnostic.
  // Every application body is borrow-checked, reachable or not: MIR checks
  // the complete HIR before code generation narrows it to what roots reach.
  // MIR is also the authority for the raw-pointer audit's live-borrow finding
  // and for cross-function persistent-storage borrows (GTI-S2045); both are
  // reported from the program that covers every application body.
  const bool rawAudit = options.rawPointerAudit != RawPointerAuditMode::Off;
  bool rawAudited = false;
  // A persistent-storage rejection fails MIR verification. It is the
  // program's borrow error, anchored at the rejected invocation, not an ICE.
  const mir_detail::NativeBorrowVerification nativeContext;
  const auto *native = options.borrowCheck.enforce ? &nativeContext : nullptr;
  const auto persistentStorageRejection = [&](MirBorrowCheck &check,
                                              const MirProgram &program,
                                              const HirProgram &source) {
    if (!check.diagnostics.empty())
      return;
    // A still-owned task is the program's error, anchored at the task.
    if (auto tasks =
            mirTaskConsumptionDiagnostics(program, source, entryPath.string());
        !tasks.empty()) {
      check.internal = false;
      check.diagnostics = std::move(tasks);
      return;
    }
    std::vector<MirBodyAddress> candidates;
    auto storage = mirPersistentStorageDiagnostics(
        program, source, entryPath.string(), candidates, native);
    if (storage.empty())
      return;
    check.internal = false;
    check.diagnostics = std::move(storage);
    // Map transient MIR identities while this exact diagnostic or executable
    // HIR still exists. Retain only body-bearing declarations of this program.
    for (const auto address : candidates) {
      const auto *instance = source.findFunctionInstance(address.owner);
      const auto entry = source.packageEntries().find(address.owner);
      const auto *unit = instance
                             ? result.sourceGraph.findUnit(instance->sourceUnit)
                             : nullptr;
      if (address.kind != MirBodyKind::Function || !instance ||
          instance->linkage != LanguageLinkage::Gti || !instance->source ||
          !instance->source->body() || instance->source->name().generated ||
          !unit || unit->compiledScalarInterface ||
          result.sourceGraph.isCompilerTrusted(unit->id) ||
          instance->source->name().source.text() != unit->path.native() ||
          entry == source.packageEntries().end() || !entry->second.record ||
          entry->second.record->application ||
          entry->second.record->toolchain) {
        retrySources.clear();
        return;
      }
      retrySources.insert(instance->source);
    }
  };
  // A value that a class author keeps from being held across an `await`
  // (GTI-S2141) is judged on the same program, once its MIR is valid.
  bool awaitsAudited = false;
  const auto rejectedAwaitHolds = [&](const MirProgram &program,
                                      const HirProgram &source) {
    awaitsAudited = true;
    auto holds =
        mirAwaitHoldDiagnostics(program, source, model, entryPath.string());
    if (holds.empty())
      return false;
    append(result.diagnostics, holds);
    result.semanticValid = false;
    result.mirBorrowRejected = true;
    result.mirValid = false;
    return true;
  };
  mir_detail::VerificationSession verification(
      options.mirVerificationCache.get(), options.workMetrics);
  // The capability never leaves this exact lowering transaction. Observers
  // can mutate the semantic provider, so their analysis never gets a proof and
  // nothing can be built from it. A caller that wants both is refused here.
  if (options.borrowCheck.enforce && !options.inspectionOnly &&
      (options.inspectMir || options.inspectSemantics)) {
    result.diagnostics.push_back(makeDiagnostic(
        DiagnosticId::RegionProofIncomplete,
        SourceSpan{entryPath.string(), 0, 0, 1},
        {"native admission with a mutable inspection callback"}));
    result.mirValid = false;
    return;
  }
  // Some rules for MIR rely on a program without borrow errors. The region
  // check gets no MIR that breaks one, but the checker before it can still say
  // what is wrong with the program. A loan record that contradicts its body is
  // the compiler's own mistake, and an older rule must not blame the program.
  const auto explainInvalid = [&](MirBorrowCheck &check,
                                  const MirProgram &refused,
                                  const HirProgram &source,
                                  const FailureMetadata &metadata) {
    if (!native || !check.diagnostics.empty())
      return;
    for (const auto address : enumerateMirBodyAddresses(refused))
      if (const auto *body = lang::findMirBody(refused, address);
          body &&
          !mir_detail::verifyMirLoanRecords(refused, *body, address.owner)
               .valid())
        return;
    MirLowerer earlier;
    earlier.functionJobs = options.mirLoweringJobs;
    const MirLoweringResult made =
        earlier.lowerForDiagnostics(source, metadata);
    if (!made.valid())
      check =
          mirBorrowDiagnostics(made, made.program, source, result.sourceGraph);
  };
  MirLowerer lowerer(verification.enabled() ? &verification : nullptr);
  lowerer.nativeVerification = native;
  verification.lowerings = reuse;
  verification.bodyJobs = options.mirLoweringJobs;
  verification.producesPackage = options.retainApplicationBodies;
  lowerer.functionJobs = options.mirLoweringJobs;
  lowerer.recordScopeEnds = options.needsRegionFacts();
  if (options.workMetrics)
    lowerer.peakFunctionWorkers = &options.workMetrics->mirLoweringWorkers;
  std::optional<MirProgram> checkedApplication;
  // The executable is a prefix of the diagnostic program. Even a function
  // never executed can form a pointer the complete borrow check considers.
  // Keep the target IDs only across this trim (which preserves instance IDs).
  using PointerSet = std::set<std::pair<MirBodyKind, std::size_t>>;
  const auto pointers = [](const MirProgram &program) {
    PointerSet formed;
    for (const auto address : enumerateMirBodyAddresses(program)) {
      const auto *body = lang::findMirBody(program, address);
      if (!body)
        continue;
      for (const auto &block : body->blocks)
        for (const auto &inst : block.instructions) {
          if (inst.tombstone)
            continue;
          if (inst.functionPointerFunctionTarget)
            formed.emplace(MirBodyKind::Function,
                           *inst.functionPointerFunctionTarget);
          if (inst.functionPointerLambdaTarget)
            formed.emplace(MirBodyKind::Lambda,
                           *inst.functionPointerLambdaTarget);
        }
    }
    return formed;
  };
  const auto hasPointerLambda = [](const PointerSet &targets) {
    return std::ranges::any_of(targets, [](const auto &target) {
      return target.first == MirBodyKind::Lambda;
    });
  };
  const bool partialApplication = std::ranges::any_of(
      result.sourceGraph.sourceUnits(), [](const auto &unit) {
        return std::ranges::any_of(unit.packageEntries,
                                   [](const auto &entries) {
                                     return entries && entries->application;
                                   });
      });
  const bool capturePointers = options.recordWrittenUses || partialApplication;
  const bool checksDiagnosticPrefix =
      hir.reachable && !options.retainApplicationBodies;
  result.hadSeparateDiagnosticHir = checksDiagnosticPrefix;
  PointerSet diagnosticPointers;
  result.omittedPointerFormations = false;
  result.diagnosticPointers.reset();
  // There can be three views of a lowering. Judge the widest one exactly
  // once, before trimming the executable prefix. Retain just its diagnostics
  // until structural validation, the existing borrow checks and await checks
  // have succeeded. A retry gets a new judgment.
  result.regionObservation.reset();
  std::optional<std::vector<Diagnostic>> regionErrors;
  std::unique_ptr<const NativeConstantCoverage> constantCoverage;
  std::shared_ptr<const RegionCheckReport> qualifiedRegions;
  bool inspected = false;
  const auto inspect = [&](const HirProgram &source,
                           const MirLoweringResult &lowered) {
    if (inspected || !options.needsRegionFacts())
      return;
    inspected = true;
    if (options.borrowCheck.require && lowered.valid() &&
        lowered.errors.empty() && lowered.diagnostics.empty() &&
        result.inspectionGap.empty()) {
      const PhaseTimeScope timeScope("region-check");
      const bool digests = options.regionObservation.enabled &&
                           options.regionObservation.digests;
      const bool part = leavesOutBodies(options, result.sourceGraph);
      auto report =
          checkRegions(source, lowered.program, semantics, digests,
                       part ? RegionProgram::Part : judgedProgram(options));
      settleRegionBodies(source, lowered.program, semantics, report, digests);
      regionErrors = regionCheckDiagnostics(
          report, source, lowered.program, result.sources, entryPath.string(),
          options.borrowCheck.proofHints, mayLackDefinitions(options),
          &result.sourceGraph);
      std::string wholeMir;
      if (report.openQuestions != 0) {
        result.leftToBuild = report.openQuestions;
        // Without `main` the importing program decides, which is not here.
        if (lowered.program.hostedStartupPlan())
          if (auto whole = judgeWithImports(entryPath, result, semantics,
                                            hir.requiredSemanticBodies)) {
            result.leftToBuild = whole->report.openQuestions;
            report = std::move(whole->report);
            regionErrors = std::move(whole->errors);
            wholeMir = std::move(whole->mir);
          }
      }
      if (regionErrors->empty() && options.retainNativeProof &&
          !options.inspectMir && !options.inspectSemantics) {
        // This widest graph was structurally checked by the same lowerer and
        // freshly judged above. Preserve only exact represented instances;
        // a constant discovered later must still receive its own judgment.
        if (const auto *constants = semantics.constantInstances()) {
          auto proven = constants->all();
          const auto missing = constants->missingFrom(source);
          std::erase_if(proven, [&](const auto &one) {
            return std::ranges::any_of(missing, [&](const auto &absent) {
              return absent.sameBody(one);
            });
          });
          constantCoverage.reset(
              new NativeConstantCoverage(semantics, std::move(proven)));
        }
      }
      if (options.regionObservation.enabled ||
          (options.retainApplicationBodies && regionErrors->empty())) {
        auto owned =
            std::make_shared<const RegionCheckReport>(std::move(report));
        if (options.regionObservation.enabled)
          result.regionObservation =
              std::make_shared<const RegionCheckObservation>(
                  RegionCheckObservation{
                      owned,
                      !options.regionObservation.retainMir ? std::string()
                      : wholeMir.empty() ? MirPrinter().print(lowered.program)
                                         : std::move(wholeMir)});
        if (options.retainApplicationBodies && regionErrors->empty())
          qualifiedRegions = std::move(owned);
      }
    }
    if (options.inspectMir)
      options.inspectMir(semantics, source, lowered.program);
  };
  result.inspectionGap = std::move(hir.inspectionGap);
  if (options.needsRegionFacts() && hir.inspected) {
    const PhaseTimeScope timeScope("region-check-extra-mir");
    const UncountedWork uncounted;
    // Apart from the lowerer of the build, whose proofs and caches must not
    // know these bodies.
    FailureMetadataBuildResult metadata = FailureMetadataBuilder().build(
        result.sourceGraph, result.sources, *hir.inspected, entryPath);
    MirLowerer apart;
    apart.nativeVerification = native;
    apart.functionJobs = options.mirLoweringJobs;
    apart.recordScopeEnds = true;
    if (metadata.valid()) {
      // As for the MIR below, the check also judges what another check refuses.
      const MirLoweringResult made =
          apart.lowerForDiagnostics(*hir.inspected, metadata.metadata);
      inspect(*hir.inspected, made);
    } else {
      result.inspectionGap = "their failure metadata is not valid";
    }
    hir.inspected.reset();
  }
  if (checksDiagnosticPrefix) {
    const PhaseTimeScope applicationMirTimeScope(
        "gti-mir-application-diagnostics");
    // borrowChecked can omit additional declarations even when the
    // inspection did not need to instantiate any extra bodies.
    const HirProgram &checked =
        !options.borrowCheck.require &&
                !(options.inspectMir && options.inspectionOnly) &&
                hir.borrowChecked
            ? *hir.borrowChecked
            : result.hir;
    FailureMetadataBuildResult completeMetadata =
        FailureMetadataBuilder().build(result.sourceGraph, result.sources,
                                       checked, entryPath);
    result.omittedPointerFormations = true;
    if (completeMetadata.valid()) {
      verification.prepareFunctionIdentities(checked, result.sourceGraph, model,
                                             completeMetadata.metadata);
      MirLoweringResult complete =
          lowerer.lowerForDiagnostics(checked, completeMetadata.metadata);
      inspect(checked, complete);
      if (rawAudit) {
        for (Diagnostic &diagnostic : mirRawAuditDiagnostics(
                 complete.program, checked, entryPath.string()))
          result.diagnostics.push_back(std::move(diagnostic));
        rawAudited = true;
      }
      if (!complete.valid()) {
        MirBorrowCheck check = mirBorrowDiagnostics(
            complete, complete.program, checked, result.sourceGraph);
        persistentStorageRejection(check, complete.program, checked);
        explainInvalid(check, complete.program, checked,
                       completeMetadata.metadata);
        const bool borrowRejection = !check.diagnostics.empty();
        // A body only this check lowers must not hide an internal failure.
        if (check.internal && check.diagnostics.empty())
          check.diagnostics.push_back(makeDiagnostic(
              "GTI-B0001", DiagnosticPhase::Backend,
              complete.errors.empty() || !complete.errors.front().source
                  ? SourceSpan{entryPath.string(), 0, 0, 1}
                  : *complete.errors.front().source,
              "Internal compiler error: failed to construct valid MIR for "
              "borrow checking. " +
                  (complete.errors.empty() ? std::string()
                                           : complete.errors.front().message) +
                  "."));
        if (!check.diagnostics.empty()) {
          if (borrowRejection) {
            result.semanticValid = false;
            result.mirBorrowRejected = true;
          }
          for (Diagnostic &diagnostic : check.diagnostics)
            result.diagnostics.push_back(std::move(diagnostic));
          // A borrow rejection is a semantic error of the program, as it is
          // when semantics checks body-local borrows.
          if (!check.internal)
            result.semanticValid = false;
          result.mirValid = false;
          return;
        }
      } else {
        if (rejectedAwaitHolds(complete.program, checked))
          return;
        if (options.recordWrittenUses || result.reusedDiagnosticInventory) {
          const auto ids = persistentInstanceIdentities(model, checked);
          result.diagnosticInventory = applicationInventory(
              model, result.sourceGraph, checked, complete.program, ids,
              result.reusedDiagnosticInventory
                  ? InventoryProof::MatchedDemandClosure
                  : InventoryProof::Unverified);
        }
        if (capturePointers) {
          diagnosticPointers = pointers(complete.program);
          if (partialApplication || hasPointerLambda(diagnosticPointers))
            result.diagnosticPointers = captureDiagnosticPointers(
                result.sourceGraph, model, checked, complete.program,
                !partialApplication &&
                    complete.program.assumedPointerTargets().empty());
        }
        checkedApplication.emplace(std::move(complete.program));
      }
    } else if (options.needsRegionFacts() && result.inspectionGap.empty()) {
      // A successful lowering of the executable prefix cannot supply the
      // missing judgment for this diagnostic program.
      result.inspectionGap =
          "the diagnostic program has invalid failure metadata";
    }
  }
  if (hir.reachable && !options.retainApplicationBodies) {
    result.hir = std::move(*hir.reachable);
  }

  const MirStageTimer mirStageTimer(options.workMetrics);
  FailureMetadataBuildResult failureMetadata = [&] {
    const PhaseTimeScope timeScope("gti-failure-metadata");
    return FailureMetadataBuilder().build(result.sourceGraph, result.sources,
                                          result.hir, entryPath);
  }();
  result.failureMetadataValid = failureMetadata.valid();
  result.failureMetadata = std::move(failureMetadata.metadata);
  if (!result.failureMetadataValid) {
    const SourceUnit *entry =
        result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
    std::string message =
        "Internal compiler error: failed to construct failure metadata.";
    if (!failureMetadata.errors.empty()) {
      message += " " + failureMetadata.errors.front() + ".";
    }
    result.diagnostics.push_back(makeDiagnostic(
        "GTI-B0002", DiagnosticPhase::Backend,
        SourceSpan{entry == nullptr ? entryPath.string() : entry->path.string(),
                   0, 0, 1},
        std::move(message)));
    return;
  }

  const PhaseTimeScope mirTimeScope("gti-mir-lowering");
  ProgressScope mirProgress(options.progress, ProgressPhase::MirLowering);
  MirLoweringResult mir = [&]() -> MirLoweringResult {
    if (checkedApplication) {
      auto prefix = lowerer.takeReachablePrefix(
          std::move(*checkedApplication), result.hir, result.failureMetadata);
      checkedApplication.reset();
      if (prefix) {
        result.omittedPointerFormations =
            !diagnosticPointers.empty() &&
            !std::ranges::includes(pointers(*prefix), diagnosticPointers);
        if (options.workMetrics)
          ++options.workMetrics->mirReachablePrefixReuses;
        return {.program = std::move(*prefix)};
      }
      if (options.workMetrics)
        ++options.workMetrics->mirReachablePrefixFallbacks;
    }
    verification.prepareFunctionIdentities(result.hir, result.sourceGraph,
                                           model, result.failureMetadata);
    return lowerer.lower(result.hir, result.failureMetadata);
  }();
  mirProgress.finish();
  inspect(result.hir, mir);
  if (rawAudit && !rawAudited)
    for (Diagnostic &diagnostic :
         mirRawAuditDiagnostics(mir.program, result.hir, entryPath.string()))
      result.diagnostics.push_back(std::move(diagnostic));
  result.mirValid = mir.valid();
  result.mir = std::move(mir.program);
  if (!mir.diagnostics.empty()) {
    // A borrow-checker rejection explains why the program was refused; any
    // construction failure it caused is a consequence, not an ICE.
    for (Diagnostic &diagnostic : mir.diagnostics)
      result.diagnostics.push_back(std::move(diagnostic));
    result.mirValid = false;
    return;
  }
  if (!result.mirValid) {
    // MIR is the single authority for body-local borrow validity: its borrow
    // rejections are the program's diagnostics, not internal errors.
    MirBorrowCheck check =
        mirBorrowDiagnostics(mir, result.mir, result.hir, result.sourceGraph);
    persistentStorageRejection(check, result.mir, result.hir);
    explainInvalid(check, result.mir, result.hir, result.failureMetadata);
    // Another body's failure can follow from the one rejected here.
    if (!check.diagnostics.empty()) {
      result.semanticValid = false;
      result.mirBorrowRejected = true;
      for (Diagnostic &diagnostic : check.diagnostics)
        result.diagnostics.push_back(std::move(diagnostic));
      result.semanticValid = false;
      return;
    }
    const SourceUnit *entry =
        result.sourceGraph.findUnit(result.sourceGraph.entryUnit());
    const MirVerificationResult verification = verifyMirProgram(result.mir);
    std::string message =
        "Internal compiler error: failed to construct valid MIR.";
    // One internal failure often reports several verifier errors, and the
    // first is not always the owning cause. Report every distinct error so an
    // internal failure names its real origin instead of a later symptom.
    constexpr std::size_t maximumReportedDetails = 5;
    std::vector<std::string> details;
    SourceSpan primary{
        entry == nullptr ? entryPath.string() : entry->path.string(), 0, 0, 1};
    std::vector<RelatedDiagnostic> related;
    for (const MirLoweringError &error : mir.errors) {
      std::string detail = error.message + " (body kind " +
                           std::to_string(static_cast<int>(error.body.kind)) +
                           ", owner " + std::to_string(error.body.owner) +
                           ", block " + std::to_string(error.block) +
                           ", instruction " +
                           std::to_string(error.instruction) + ")";
      if (std::find(details.begin(), details.end(), detail) != details.end())
        continue;
      if (error.source) {
        if (details.empty())
          primary = *error.source;
        else if (*error.source != primary)
          related.push_back({*error.source, error.message});
      }
      details.push_back(std::move(detail));
      if (details.size() == maximumReportedDetails)
        break;
    }
    // Construction may stop before hosted-startup lowering. Its absence is
    // then a consequence, not the body-local rejection that caused the stop.
    for (const MirVerificationError &error : verification.errors) {
      if (!mir.errors.empty())
        break;
      if (error.message == "MIR program is marked invalid") {
        continue;
      }
      std::string detail = error.message + " (body owner " +
                           std::to_string(error.owner) + ", block " +
                           std::to_string(error.block) + ", instruction " +
                           std::to_string(error.instruction) + ")";
      if (std::find(details.begin(), details.end(), detail) != details.end()) {
        continue;
      }
      details.push_back(std::move(detail));
      if (details.size() == maximumReportedDetails) {
        break;
      }
    }
    for (const std::string &detail : details) {
      message += " " + detail + ".";
    }
    auto diagnostic = makeDiagnostic("GTI-B0001", DiagnosticPhase::Backend,
                                     std::move(primary), std::move(message));
    diagnostic.related = std::move(related);
    result.diagnostics.push_back(std::move(diagnostic));
    return;
  }
  if (!awaitsAudited && rejectedAwaitHolds(result.mir, result.hir))
    return;
  if (options.borrowCheck.require &&
      (!result.inspectionGap.empty() || !regionErrors ||
       !regionErrors->empty())) {
    if (regionErrors && !regionErrors->empty())
      append(result.diagnostics, *regionErrors);
    if (!regionErrors || !result.inspectionGap.empty())
      result.diagnostics.push_back(makeDiagnostic(
          DiagnosticId::RegionProofIncomplete,
          SourceSpan{entryPath.string(), 0, 0, 1}, {"the complete program"}));
    result.semanticValid = false;
    result.mirBorrowRejected = true;
    result.mirValid = false;
    return;
  }
  result.qualifiedRegions = std::move(qualifiedRegions);
  if (capturePointers && !checksDiagnosticPrefix &&
      (partialApplication || hasPointerLambda(pointers(result.mir))))
    result.diagnosticPointers = captureDiagnosticPointers(
        result.sourceGraph, model, result.hir, result.mir,
        !partialApplication && result.mir.assumedPointerTargets().empty());
  if (executableHidden) {
    // MIR checked every borrow under the diagnostic implementations. The
    // inventory that proves them comes from that same program, as it does
    // when a suffix is checked separately. What the driver then compares with
    // the executable record must assume only executable implementations.
    result.diagnosticInventory =
        applicationInventory(model, result.sourceGraph, result.hir, result.mir,
                             persistentInstanceIdentities(model, result.hir),
                             InventoryProof::MatchedDemandClosure);
    result.mir.setHiddenImplementations(*executableHidden);
    result.hir.setHiddenImplementations(*std::move(executableHidden));
  }
  retainNativeRegionProof(entryPath, result, semantics, native,
                          constantCoverage.get());
}

void Frontend::retainNativeRegionProof(
    const std::filesystem::path &entryPath, FrontendResult &result,
    SemanticVisitor &semantic,
    const mir_detail::NativeBorrowVerification *native,
    const NativeConstantCoverage *constantCoverage) const {
  result.nativeRegionProof_.reset();
  // An earlier accepted observation cannot certify a failed final pass.
  auto observation = std::exchange(result.regionObservation, {});
  const bool part = leavesOutBodies(options, result.sourceGraph);
  // Observers can access the live provider, so this transaction cannot
  // establish unchanged pairing when either callback is configured. Keep
  // their diagnostic behavior, but do not issue execution authority.
  if (!options.borrowCheck.require || !options.retainNativeProof ||
      options.inspectMir || options.inspectSemantics ||
      !(result.sourceValid && result.syntaxValid && result.semanticValid &&
        result.hirValid && result.failureMetadataValid && result.mirValid) ||
      result.cancelled || result.hadSuppressedDiagnostics ||
      !result.inspectionGap.empty() ||
      // Without `main`, a program that is not here decides what is built.
      (part && !result.mir.hostedStartupPlan()) ||
      hasErrorDiagnostics(result.diagnostics) ||
      (options.cancellation &&
       options.cancellation->load(std::memory_order_relaxed)))
    return;

  // This is the final pair, after executable trimming and hidden-target
  // replacement. An earlier diagnostic graph's report cannot certify it.
  const PhaseTimeScope timeScope("region-check-final-proof");
  const auto structural = native
                              ? mir_detail::verifyMirProgramWithVerifiedBodies(
                                    result.mir, nullptr, nullptr, native)
                              : verifyMirProgram(result.mir);
  if (!structural.valid()) {
    result.diagnostics.push_back(makeDiagnostic(
        "GTI-B0001", DiagnosticPhase::Backend,
        SourceSpan{entryPath.string(), 0, 0, 1},
        "Internal compiler error: final native proof input has invalid MIR."));
    result.mirValid = false;
    return;
  }
  auto report = checkRegionsWithConstantCoverage(
      result.hir, result.mir, semantic, constantCoverage,
      part ? RegionProgram::Part : judgedProgram(options));
  // All that `main` reaches is here. But code that is not can still decide
  // what a call through a base or a pointer runs.
  if (report.openQuestions != 0)
    return;
  settleRegionBodies(result.hir, result.mir, semantic, report);
  auto errors = regionCheckDiagnostics(report, result.hir, result.mir,
                                       result.sources, entryPath.string(),
                                       false, false, &result.sourceGraph);
  // Without a definition there is nothing to build, so there is no proof. The
  // editor shows such a program as valid.
  if (!errors.empty() && mayLackDefinitions(options) &&
      regionCheckDiagnostics(report, result.hir, result.mir, result.sources,
                             entryPath.string(), false, true)
          .empty())
    return;
  if (!errors.empty()) {
    append(result.diagnostics, errors);
    result.semanticValid = false;
    result.mirBorrowRejected = true;
    result.mirValid = false;
    return;
  }
  if (options.cancellation &&
      options.cancellation->load(std::memory_order_relaxed))
    return;
  std::vector<std::pair<MirBodyAddress, RegionRelations>> rows;
  rows.reserve(report.bodies.size());
  for (auto &body : report.bodies) {
    if (body.address.kind == MirBodyKind::Function ||
        body.address.kind == MirBodyKind::Constructor ||
        body.address.kind == MirBodyKind::Destructor)
      result.mir.recordRegionRelations(body.address, body.row);
    rows.emplace_back(body.address, std::move(body.row));
  }

  // Freeze by moving the exact checked graph. The compatibility field is a
  // distinct working copy; later optimizer adoption must compare it exactly
  // and share this source, rather than make a third graph.
  MirSource source(std::move(result.mir));
  result.mir = source.program();
  result.nativeRegionProof_ = std::shared_ptr<const NativeRegionProof>(
      new NativeRegionProof(std::move(source), std::move(rows)));
  result.regionObservation = std::move(observation);
}

void Frontend::appendParserDiagnostics(
    std::vector<Diagnostic> &destination,
    const std::vector<ParseDiagnostic> &diagnostics,
    const SourceGraph &sourceGraph, SourceUnitId unit) {
  for (const ParseDiagnostic &source : diagnostics) {
    Diagnostic diagnostic = source;
    for (const SourceDependency &dependency : sourceGraph.dependencyEdges()) {
      if (dependency.target == unit && dependency.directive) {
        diagnostic.related.push_back(
            {*dependency.directive, "Imported from here."});
      }
    }
    destination.push_back(std::move(diagnostic));
  }
}

template <typename DiagnosticType>
void Frontend::append(std::vector<Diagnostic> &destination,
                      const std::vector<DiagnosticType> &source) {
  // A check that runs twice over the same syntax reports once. Any difference,
  // such as another concrete substitution, keeps both reports.
  std::unordered_multimap<std::size_t, std::size_t> byStart;
  for (std::size_t index = 0; index < destination.size(); ++index)
    byStart.emplace(destination[index].primary.start, index);
  for (const DiagnosticType &item : source) {
    Diagnostic diagnostic = item;
    const auto [first, last] = byStart.equal_range(diagnostic.primary.start);
    if (std::any_of(first, last, [&](const auto &entry) {
          return destination[entry.second] == diagnostic;
        }))
      continue;
    byStart.emplace(diagnostic.primary.start, destination.size());
    destination.push_back(std::move(diagnostic));
  }
}

EditorBodyDiagnostics::EditorBodyDiagnostics(
    const std::shared_ptr<FrontendResult> &snapshot)
    : baseline(snapshot), context(std::move(snapshot->bodyQueryContext)) {}

std::shared_ptr<const EditorBodyDiagnostics> EditorBodyDiagnostics::takeFrom(
    const std::shared_ptr<FrontendResult> &snapshot) {
  if (!snapshot)
    return {};
  // A late MIR rejection still has a complete type environment. Only
  // admit it when the rejection is wholly outside the edited source.
  const auto importedRejection = [&] {
    if (!snapshot->mirBorrowRejected || !snapshot->sourceValid ||
        !snapshot->syntaxValid || !snapshot->hirValid ||
        !snapshot->failureMetadataValid || snapshot->hadSuppressedDiagnostics ||
        !hasErrorDiagnostics(snapshot->diagnostics))
      return false;
    const auto &graph = snapshot->sourceGraph;
    const auto *unit = graph.findUnit(graph.entryUnit());
    if (!unit)
      return false;
    const auto path = unit->path.string();
    const auto external = [&](const SourceSpan &span) {
      return !span.source.empty() && span.source != path &&
             snapshot->sources.find(span.source);
    };
    return std::ranges::all_of(snapshot->diagnostics, [&](const auto &d) {
      return d.severity != DiagnosticSeverity::Error ||
             (d.phase == DiagnosticPhase::Semantics && external(d.primary) &&
              std::ranges::all_of(d.related, external,
                                  &RelatedDiagnostic::span) &&
              std::ranges::all_of(d.fixes, external, &FixIt::span));
    });
  };
  if (!snapshot->bodyQueryContext || snapshot->cancelled ||
      ((!snapshot->canGenerateCode() ||
        hasErrorDiagnostics(snapshot->diagnostics)) &&
       !snapshot->stoppedAtPrimaryCheck && !importedRejection())) {
    snapshot->bodyQueryContext.reset();
    return {};
  }
  return std::shared_ptr<const EditorBodyDiagnostics>(
      new EditorBodyDiagnostics(snapshot));
}

namespace {
// Only the edited declaration has current statement locations. Check its
// concrete call closure, then publish solely diagnostics owned by this body.
// The background pass owns callers, program storage and cross-body findings.
std::optional<std::vector<Diagnostic>>
verifyEditedBody(const SemanticModel &model, SemanticInstanceProvider &provider,
                 FunctionId root, const BlockStmt &body,
                 const SourceGraph &graph, const SourceManager &sources,
                 const std::filesystem::path &entry,
                 const std::atomic<bool> *cancel) {
  const auto cancelled = [&] {
    return cancel && cancel->load(std::memory_order_relaxed);
  };
  if (cancelled())
    return std::nullopt;
  auto hir = HirLowerer(model.analysisSeal().target)
                 .lowerEditedFunction(model, provider, root, body);
  if (!hir.valid() || !hir.diagnostics.empty() || cancelled())
    return std::nullopt;
  auto metadata =
      FailureMetadataBuilder().build(graph, sources, hir.program, entry);
  if (!metadata.valid() || cancelled())
    return std::nullopt;
  auto mir = MirLowerer().lowerForDiagnostics(hir.program, metadata.metadata);
  if (!mir.diagnostics.empty() || cancelled())
    return std::nullopt;
  if (mir.valid()) {
    // A value held across an await may relate to other declarations; the
    // background pass reports it.
    if (!mirAwaitHoldDiagnostics(mir.program, hir.program, model,
                                 entry.string())
             .empty())
      return std::nullopt;
    return std::vector<Diagnostic>{};
  }
  if (mir.errors.empty())
    return std::nullopt;
  for (const auto &error : mir.errors) {
    const auto *instance = hir.program.findFunctionInstance(error.body.owner);
    if (error.body.kind != MirBodyKind::Function || !instance ||
        instance->declaration != root)
      return std::nullopt;
  }
  auto checked = mirBorrowDiagnostics(mir, mir.program, hir.program, graph);
  if (checked.internal || checked.diagnostics.empty())
    return std::nullopt;
  const auto &span = *body.extent();
  const auto local = [&](const SourceSpan &site) {
    return site.source == span.source && site.start >= span.start &&
           site.end <= span.end;
  };
  for (const auto &diagnostic : checked.diagnostics) {
    if (!local(diagnostic.primary) || !diagnostic.fixes.empty())
      return std::nullopt;
    for (const auto &related : diagnostic.related)
      if (!local(related.span))
        return std::nullopt;
  }
  return checked.diagnostics;
}
} // namespace

bool EditorBodyDiagnostics::matchesSource(std::string_view source) const {
  const auto *unit =
      baseline->sourceGraph.findUnit(baseline->sourceGraph.entryUnit());
  const auto *text =
      unit ? baseline->sources.find(unit->path.string()) : nullptr;
  return text && *text == source;
}

std::optional<std::vector<Diagnostic>>
EditorBodyDiagnostics::check(const std::string &source,
                             const std::atomic<bool> *cancel,
                             bool *borrowProof) const {
  return checkEdit(source, cancel, std::nullopt, borrowProof);
}

bool EditorBodyDiagnostics::reproducesRecovery(
    const std::string &source, const std::vector<Diagnostic> &observed,
    const std::atomic<bool> *cancel) const {
  if (!std::ranges::any_of(observed, [](const Diagnostic &d) {
        return d.phase == DiagnosticPhase::Parsing;
      }))
    return false;
  const auto replay = checkEdit(source, cancel, observed.size() + 1);
  return replay && *replay == observed;
}

std::optional<std::vector<Diagnostic>> EditorBodyDiagnostics::checkEdit(
    const std::string &source, const std::atomic<bool> *cancel,
    std::optional<std::size_t> recoveryLimit, bool *borrowProof) const {
  if (borrowProof)
    *borrowProof = false;
  const std::lock_guard lock(queryMutex);
  if (cancel && cancel->load(std::memory_order_relaxed))
    return std::nullopt;
  const auto *unit =
      baseline->sourceGraph.findUnit(baseline->sourceGraph.entryUnit());
  if (!unit)
    return std::nullopt;
  const auto path = unit->path.string();
  const auto *original = baseline->sources.find(path);
  if (!original)
    return std::nullopt;
  std::size_t first = 0;
  while (first < source.size() && first < original->size() &&
         source[first] == (*original)[first])
    ++first;
  if (first == source.size() && first == original->size()) {
    if (baseline->stoppedAtPrimaryCheck)
      return baseline->diagnostics;
    return std::vector<Diagnostic>{};
  }
  std::size_t past = original->size(), newPast = source.size();
  while (past > first && newPast > first &&
         (*original)[past - 1] == source[newPast - 1]) {
    --past;
    --newPast;
  }
  const auto *prior =
      editedFunction(baseline->program.declarations(), path, first, past);
  if (!prior || prior->isConstexpr() || prior->isProceduralMacro())
    return std::nullopt;
  const auto &span = *prior->body()->extent();
  if (span.end > original->size())
    return std::nullopt;
  const auto bodyEnd = source.size() - (original->size() - span.end);
  // The loader chose each marked group's input grammar from the import
  // prefix before its brace; semantic analysis checks that choice against
  // the resolved signature. Replay the baseline's choices. A brace before the
  // first changed byte has an identical prefix. A brace in the unchanged
  // suffix is the same brace moved, but the edit may have changed what its
  // name resolves to; a macro error at that call defers to the full
  // analysis. A brace inside the changed text has no recorded choice.
  const auto &sourceGroups = unit->proceduralSourceGroups;
  bool reselected = false;
  std::vector<std::size_t> moved;
  Lexer lexer;
  lexer.setErrorLimit(1);
  lexer.selectProceduralSource(
      [&](const std::vector<Token> &, std::size_t) {
        auto brace = lexer.scanOffset();
        if (brace >= first) {
          if (brace < newPast) {
            reselected = true;
            return false;
          }
          if (brace < bodyEnd)
            moved.push_back(brace);
          brace = brace - newPast + past;
        }
        return std::ranges::binary_search(sourceGroups, brace);
      },
      context->compileLimits(),
      [cancel] { return cancel && cancel->load(std::memory_order_relaxed); });
  const auto scanned = lexer.scan(source, path);
  if (reselected || lexer.hadError() || scanned.empty())
    return std::nullopt;
  std::vector<Diagnostic> recovery;
  auto parse = [&](std::size_t start, std::size_t end,
                   bool recover) -> std::unique_ptr<BlockStmt> {
    std::vector<Token> tokens;
    for (const auto &token : scanned) {
      if (token.position < start || token.position >= end)
        continue;
      if (isDirectiveToken(token.kind) || token.kind == TokenKind::HASH_MACRO ||
          token.kind == TokenKind::EMBED_BYTES)
        return nullptr;
      tokens.push_back(token);
    }
    tokens.push_back(scanned.back());
    Parser parser(std::move(tokens), source);
    parser.setErrorLimit(recover ? recoveryLimit.value_or(1) : 1);
    auto body = parser.parseFunctionBody();
    if (!body || (parser.hadError() && !recover) ||
        !parser.lifetimeNames().empty() || body->extent()->start != start ||
        body->extent()->end != end)
      return nullptr;
    if (parser.hadError())
      recovery = parser.errors();
    return body;
  };
  auto changed = parse(span.start, bodyEnd, recoveryLimit.has_value());
  if (!changed)
    return std::nullopt;

  auto sources = baseline->sources;
  sources.set(path, source);
  EditedFunctionBody input{baseline->program,
                           baseline->semantics,
                           baseline->sourceGraph,
                           sources,
                           *prior,
                           *changed,
                           {}};
  const auto *function = baseline->semantics.findFunction(*prior);
  const bool viewResult =
      function && function->returnType.kind == SemanticType::StringView;
  if ((borrowProof || viewResult) && baseline->mirValid && recovery.empty()) {
    input.verify =
        [&](const SemanticModel &model, SemanticInstanceProvider &provider,
            FunctionId root) -> std::optional<std::vector<Diagnostic>> {
      // verifyEditedBody asks the earlier borrow checker. Where RFC 0021's
      // check decides, only the full analysis can answer.
      if (context->nativeBorrowCheck())
        return std::nullopt;
      auto result = verifyEditedBody(model, provider, root, *changed,
                                     input.graph, sources, unit->path, cancel);
      if (borrowProof)
        *borrowProof = result.has_value();
      return result;
    };
  }
  auto answer = context->diagnoseEditedBody(input, cancel);
  if (!answer)
    return std::nullopt;
  if (!moved.empty()) {
    // Invocation diagnostics are reported at the call's closing delimiter.
    std::vector<std::size_t> calls;
    for (const auto brace : moved) {
      const auto at =
          std::ranges::lower_bound(scanned, brace, {}, &Token::position);
      const auto open = static_cast<std::size_t>(at - scanned.begin());
      const auto group = balancedSyntax(scanned, open);
      if (!group.complete)
        return std::nullopt;
      auto close = group.end;
      if (open > 0 && scanned[open - 1].kind == TokenKind::LEFT_PAREN)
        ++close;
      if (close >= scanned.size())
        return std::nullopt;
      calls.push_back(scanned[close].position);
    }
    const auto &code = diagnosticDescriptor(DiagnosticId::MacroExpansion).code;
    if (std::ranges::any_of(*answer, [&](const Diagnostic &d) {
          return d.code == code && d.primary.source == path &&
                 std::ranges::find(calls, d.primary.start) != calls.end();
        }))
      return std::nullopt;
  }
  if (baseline->stoppedAtPrimaryCheck) {
    // A single outstanding body error can coexist with the edit only if
    // the unchanged body independently reproduces it at its current bytes.
    // Never use a partial environment to retract its original rejection.
    const FunctionDecl *other = nullptr;
    Diagnostic expected;
    for (const auto &d : baseline->diagnostics) {
      const auto *owner = editedFunction(input.program.declarations(), path,
                                         d.primary.start, d.primary.end);
      if (!owner)
        return std::nullopt;
      if (owner == prior) {
        // An error in the edited body must have been independently
        // reproducible too. Otherwise a clean partial check can't retire it.
        EditedFunctionBody before{
            input.program, input.model,    input.graph, baseline->sources,
            *prior,        *prior->body(), {}};
        auto replay = context->diagnoseEditedBody(before, cancel);
        if (!replay || replay->size() != 1 || replay->front() != d)
          return std::nullopt;
      } else {
        if (other)
          return std::nullopt;
        other = owner;
        expected = d;
      }
    }
    if (!other || other->isConstexpr() || other->isProceduralMacro() ||
        recoveryLimit)
      return std::nullopt;
    // A candidate between the two functions precedes the rechecked
    // body, yet changed position in this edit. The retained declaration
    // catalog cannot establish its new range. Only the primary moves.
    const auto moved = [&](const SourceSpan &site) {
      return site.source == path && site.end > span.start;
    };
    if (std::ranges::any_of(expected.related, moved,
                            &RelatedDiagnostic::span) ||
        std::ranges::any_of(expected.fixes, moved, &FixIt::span))
      return std::nullopt;
    const auto &old = *other->body()->extent();
    if (old.end > original->size() ||
        (old.start < span.end && span.start < old.end))
      return std::nullopt;
    const bool follows = old.start >= span.end;
    const auto position = [&](std::size_t offset) {
      return follows ? source.size() - (original->size() - offset) : offset;
    };
    auto otherBody = parse(position(old.start), position(old.end), false);
    if (!otherBody)
      return std::nullopt;
    expected.primary.start = position(expected.primary.start);
    expected.primary.end = position(expected.primary.end);
    expected.primary.line =
        static_cast<int>(sources.locate(expected.primary).line);
    EditedFunctionBody existing{
        input.program, input.model, input.graph, sources,
        *other,        *otherBody,  {}};
    auto checked = context->diagnoseEditedBody(existing, cancel);
    if (!checked || checked->size() != 1 || checked->front() != expected)
      return std::nullopt;
    answer->insert(follows ? answer->end() : answer->begin(),
                   std::move(checked->front()));
  }
  answer->insert(answer->begin(), recovery.begin(), recovery.end());
  return answer;
}

} // namespace lang
