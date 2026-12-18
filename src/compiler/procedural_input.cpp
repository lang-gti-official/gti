#include "procedural_input.h"
#include "diagnostic_registry.h"
#include "gti/lexer.h"
#include "gti/parser.h"
#include "gti/syntax_capture.h"
#include "using_group.h"
#include <map>
#include <memory>
#include <set>
#include <tuple>

namespace lang {
namespace {
using Names = std::set<std::string>;
std::string parent(std::string scope);
// A namespace can be available only under a configuration guard.
using NamespacePaths = std::map<std::string, bool>;
void addPaths(NamespacePaths &to, const NamespacePaths &from,
              bool unconditional = true) {
  for (const auto &[name, required] : from)
    to[name] |= required && unconditional;
}
bool hasUnconditional(const NamespacePaths &paths) {
  return std::any_of(paths.begin(), paths.end(),
                     [](const auto &path) { return path.second; });
}
struct UsingReceiver {
  std::string spelling;
  NamespacePaths targets;
};
struct UsingPath {
  std::shared_ptr<const UsingReceiver> receiver;
  // A namespace directive has no selected member suffix.
  std::string suffix;
  bool guarded;
};

// Resolve a qualifier's head lexically, then look up each remaining component
// directly in the selected namespaces. Bound the search to declared namespaces.
template <class Direct, class Fallback>
NamespacePaths resolveNamespace(const std::string &path,
                                const std::string &scope, Direct direct,
                                Fallback fallback) {
  auto split = path.find("::");
  const auto head = path.substr(0, split);
  NamespacePaths result;
  for (auto prefix = scope;; prefix = parent(prefix)) {
    addPaths(result, direct(prefix + head));
    if (hasUnconditional(result) || prefix.empty())
      break;
  }
  if (!hasUnconditional(result))
    fallback(head, result);
  while (split != std::string::npos && !result.empty()) {
    const auto begin = split + 2;
    split = path.find("::", begin);
    const auto member = path.substr(begin, split - begin);
    NamespacePaths next;
    for (const auto &[target, required] : result)
      addPaths(next, direct(target + "::" + member), required);
    result = std::move(next);
  }
  return result;
}
enum Mode : unsigned { Tokens = 1, Source = 2, Conflict = 3 };
std::string qualified(const NamePath &path) {
  std::string name;
  for (const auto &token : path.segments) {
    if (!name.empty())
      name += "::";
    name += token.lexeme;
  }
  return name;
}
std::string parent(std::string scope) {
  const auto split = scope.rfind("::", scope.size() - 3);
  return split == std::string::npos ? "" : scope.substr(0, split + 2);
}
struct Binding {
  std::string target;
  std::string scope;
  bool conditional;
  bool exported;
  Token name;
  bool namespaceAlias = false;
};
struct Candidate {
  unsigned mode = 0;
  bool required = false;
  Token declaration;
  void add(const Candidate &other) {
    if (!mode && other.mode)
      declaration = other.declaration;
    mode |= other.mode;
    required |= other.required;
  }
};
struct Surface {
  std::vector<Binding> macros;
  std::vector<Binding> opens;
  NamespacePaths scopeNames;
  NamespacePaths exportedScopes;
  std::unordered_map<std::string, Names> namespaces;
  std::unordered_map<std::string, std::vector<Binding>> aliases;
  std::unordered_map<std::string, unsigned> capabilities;
  std::unordered_map<std::string, Candidate> members;
  std::unordered_map<std::string, Candidate> exports;
};
void collect(const StmtList &items, const std::string &scope, bool guarded,
             bool inherited, bool trusted, Surface &surface) {
  for (const auto &item : items) {
    bool exported = inherited || item->exportKeyword().has_value();
    if (item->exportKeyword()) {
      // Namespace qualifiers for exported members belong to the early surface.
      // SourceGraph's export spans are built later.
      for (auto prefix = scope; !prefix.empty(); prefix = parent(prefix)) {
        auto name = prefix.substr(0, prefix.size() - 2);
        if (surface.scopeNames.contains(name))
          surface.exportedScopes[name] |= !guarded;
      }
    }
    if (auto *condition = stmtAs<ConditionalStmt>(item.get())) {
      for (auto &branch : condition->branches())
        collect(branch.statements, scope, true, exported, trusted, surface);
    } else if (auto *ns = stmtAs<NamespaceDecl>(item.get())) {
      auto name = scope + ns->name().lexeme;
      surface.scopeNames[name] |= !guarded;
      if (exported)
        surface.exportedScopes[name] |= !guarded;
      collect(ns->declarations(), name + "::", guarded, exported, trusted,
              surface);
    } else if (auto *alias = stmtAs<NamespaceAliasDecl>(item.get())) {
      if (exported)
        surface.namespaces[scope + alias->name().lexeme].insert(
            qualified(alias->target()));
      surface.aliases[scope + alias->name().lexeme].push_back(
          {qualified(alias->target()), scope, guarded, exported, alias->name(),
           true});
    } else if (auto *use = stmtAs<UsingDecl>(item.get())) {
      Binding binding{qualified(use->target()), scope, guarded, false,
                      use->keyword()};
      if (use->opensNamespace())
        surface.opens.push_back(std::move(binding));
      else
        surface.aliases[scope + use->target().last().lexeme].push_back(
            std::move(binding));
    } else if (auto *alias = stmtAs<TypeAliasDecl>(item.get())) {
      surface.aliases[scope + alias->name().lexeme].push_back(
          {qualified(alias->target().name), scope, guarded, exported,
           alias->name()});
    } else if (auto *record = stmtAs<ClassDecl>(item.get())) {
      if (trusted && record->compilerTypeBinding() && exported) {
        const auto &binding = record->compilerTypeBinding()->name;
        if (binding == "syntax_source" || binding == "syntax_tokens")
          surface.capabilities[scope + record->name().lexeme] =
              binding == "syntax_source" ? Source : Tokens;
      }
      collect(record->members(), scope + record->name().lexeme + "::", guarded,
              exported, false, surface);
    } else if (auto *decl = stmtAs<FunctionDecl>(item.get());
               decl && decl->isProceduralMacro() && !decl->isStatic() &&
               decl->parameters().size() == 1) {
      surface.macros.push_back({qualified(decl->parameters().front().type.name),
                                scope, guarded, exported, decl->name()});
    }
  }
}
} // namespace

struct ProceduralInputs::Impl {
  const SourceGraph &graph;
  const SourceManager &sources;
  std::vector<Diagnostic> &diagnostics;
  std::unordered_map<SourceUnitId, Surface> units;
  // A split file can be waiting on another member while its own earlier
  // signatures are already available. No partial surface is exported.
  struct Pending {
    std::unordered_set<SourceUnitId> dependencies;
    std::size_t begin;
  };
  std::unordered_map<SourceUnitId, Pending> pending;
  std::unordered_set<SourceUnitId> parsed;
  std::unordered_set<SourceUnitId> inspected;
  void inspect(SourceUnitId id) {
    if (!inspected.insert(id).second)
      return;
    const auto *other = graph.findUnit(id);
    if (other && other->tokens &&
        (other->standardLibraryName == "std/syntax" ||
         std::any_of(other->tokens->begin(), other->tokens->end(),
                     [](const auto &t) {
                       return t.kind == TokenKind::USING ||
                              t.kind == TokenKind::NAMESPACE;
                     })))
      parse(id);
  }
  void parse(SourceUnitId id) {
    if (!parsed.insert(id).second)
      return;
    const auto *unit = graph.findUnit(id);
    if (!unit || !unit->tokens)
      return;
    const auto *text = sources.find(unit->path.string());
    if (!text)
      return;
    Parser parser(*unit->tokens, *text);
    auto program = parser.parse();
    const bool trusted = unit->role == SourceUnitRole::StandardLibrary &&
                         unit->standardLibraryName == "std/syntax";
    collect(program.declarations(), "", false, false, trusted, units[id]);
  }
  std::vector<SourceUnitId> visible(SourceUnitId id, bool exportsOnly) const {
    std::vector<SourceUnitId> ids{id};
    std::unordered_set<SourceUnitId> seen{id};
    if (!exportsOnly)
      if (auto it = pending.find(id); it != pending.end())
        for (auto dep : it->second.dependencies)
          if (seen.insert(dep).second)
            ids.push_back(dep);
    for (std::size_t i = 0; i < ids.size(); ++i)
      for (const auto &edge : graph.dependencyEdges())
        if (edge.source == ids[i] &&
            ((!i && !exportsOnly) ||
             edge.kind == SourceDependencyKind::ExportImport) &&
            seen.insert(edge.target).second)
          ids.push_back(edge.target);
    return ids;
  }
  using NamespaceCache =
      std::map<std::tuple<SourceUnitId, std::string, std::string, std::size_t>,
               NamespacePaths>;
  const NamespacePaths &offeredScopes(SourceUnitId id, const Surface &surface,
                                      bool exportsOnly) const {
    const auto *unit = graph.findUnit(id);
    return exportsOnly && unit && unit->moduleDeclaration
               ? surface.exportedScopes
               : surface.scopeNames;
  }
  NamespacePaths namespaceTargets(SourceUnitId id, const std::string &scope,
                                  const std::string &name, std::size_t offset,
                                  NamespaceCache &cache, unsigned depth = 0) {
    if (depth >= 64)
      return {};
    auto [entry, fresh] =
        cache.try_emplace(std::tuple{id, scope, name, offset});
    if (!fresh)
      return entry->second;
    const auto ids = visible(id, false);
    const auto direct = [&](const std::string &path) {
      NamespacePaths result;
      for (auto unit : ids) {
        inspect(unit);
        const auto &surface = units[unit];
        const bool exportsOnly = unit != id && !graph.sameModule(id, unit);
        const auto &scopes = offeredScopes(unit, surface, exportsOnly);
        if (auto found = scopes.find(path); found != scopes.end())
          result[path] |= found->second;
        if (auto found = surface.aliases.find(path);
            found != surface.aliases.end())
          for (const auto &alias : found->second)
            if (alias.namespaceAlias &&
                (unit != id ? !exportsOnly || alias.exported
                            : alias.name.position < offset))
              addPaths(result,
                       namespaceTargets(unit, alias.scope, alias.target,
                                        alias.name.position, cache, depth + 1),
                       !alias.conditional);
      }
      return result;
    };
    const auto fallback = [&](const std::string &head, NamespacePaths &paths) {
      auto &surface = units[id];
      for (auto prefix = scope;; prefix = parent(prefix)) {
        if (auto selected = surface.aliases.find(prefix + head);
            selected != surface.aliases.end())
          for (const auto &use : selected->second)
            if (use.name.kind == TokenKind::USING && use.name.position < offset)
              addPaths(paths,
                       namespaceTargets(id, prefix, use.target,
                                        use.name.position, cache, depth + 1),
                       !use.conditional);
        for (const auto &use : surface.opens) {
          if (use.scope != prefix || use.name.position >= offset)
            continue;
          for (const auto &[target, required] : namespaceTargets(
                   id, prefix, use.target, use.name.position, cache, depth + 1))
            addPaths(paths, direct(target + "::" + head),
                     required && !use.conditional);
        }
        if (hasUnconditional(paths) || prefix.empty())
          break;
      }
    };
    entry->second = resolveNamespace(name, scope, direct, fallback);
    return entry->second;
  }
  // Follow declaration-owned aliases across actual import/re-export edges.
  // Never infer a compiler capability from a user-written type name.
  unsigned resolve(SourceUnitId id, const std::string &scope,
                   const std::string &name, Names &visiting, std::size_t offset,
                   NamespaceCache &cache, unsigned depth = 0,
                   bool allowOpens = true) {
    const auto key = std::to_string(id) + ":" + scope + " " + name +
                     (allowOpens ? " open" : " direct");
    if (depth >= 64 ||
        !visiting.insert(key + ":" + std::to_string(offset)).second)
      return 0;
    unsigned mode = 0;
    const auto ids = visible(id, false);
    const auto considerAliases = [&](SourceUnitId unit, const std::string &path,
                                     bool fromUsing) {
      bool unconditional = false;
      const auto &aliases = units[unit].aliases;
      for (auto end = path.size(); end != std::string::npos;
           end = end == 0 ? std::string::npos : path.rfind("::", end - 1)) {
        auto found = aliases.find(path.substr(0, end));
        if (found == aliases.end())
          continue;
        for (const auto &alias : found->second) {
          const bool usingAlias = alias.name.kind == TokenKind::USING;
          if (usingAlias != fromUsing || (unit != id && !alias.exported) ||
              (usingAlias && alias.name.position >= offset))
            continue;
          const auto resolved =
              resolve(unit, alias.scope, alias.target + path.substr(end),
                      visiting, alias.name.position, cache, depth + 1,
                      allowOpens || end == path.size());
          mode |= resolved;
          unconditional |= resolved && !alias.conditional;
        }
      }
      return unconditional;
    };
    for (auto prefix = scope;; prefix = parent(prefix)) {
      const auto path = prefix + name;
      bool unconditional = false;
      for (auto unit : ids) {
        inspect(unit);
        auto &surface = units[unit];
        if (auto found = surface.capabilities.find(path);
            found != surface.capabilities.end()) {
          mode |= found->second;
          unconditional = true;
        }
        unconditional |= considerAliases(unit, path, false);
      }
      if (unconditional || mode == Conflict)
        return mode;
      if (prefix.empty())
        break;
    }
    for (auto prefix = scope;; prefix = parent(prefix)) {
      bool unconditional = considerAliases(id, prefix + name, true);
      if (allowOpens) {
        // An opened namespace supplies a direct member of that namespace.
        for (const auto &use : units[id].opens) {
          if (prefix != use.scope || use.name.position >= offset)
            continue;
          for (const auto &[target, required] : namespaceTargets(
                   id, use.scope, use.target, use.name.position, cache)) {
            const auto resolved =
                resolve(id, "", target + "::" + name, visiting,
                        use.name.position, cache, depth + 1, false);
            mode |= resolved;
            unconditional |= resolved && required && !use.conditional;
          }
        }
      }
      if (unconditional || mode == Conflict || prefix.empty())
        break;
    }
    return mode;
  }
};
ProceduralInputs::ProceduralInputs(const SourceGraph &g, const SourceManager &s,
                                   std::vector<Diagnostic> &d)
    : impl(new Impl{g, s, d}) {}
ProceduralInputs::~ProceduralInputs() = default;

void ProceduralInputs::registerUnit(SourceUnitId id) {
  const auto *unit = impl->graph.findUnit(id);
  if (!unit || !unit->tokens)
    return;
  if (impl->pending.erase(id))
    impl->units.erase(id);
  const auto &tokens = *unit->tokens;
  if (std::none_of(tokens.begin(), tokens.end(), [](const auto &t) {
        return t.kind == TokenKind::HASH_MACRO;
      })) {
    for (std::size_t i = 2; i < tokens.size(); ++i)
      if (tokens[i].kind == TokenKind::EQUAL &&
          tokens[i - 2].kind == TokenKind::NAMESPACE) {
        impl->parse(id);
        break;
      }
    return;
  }
  impl->parse(id);
  auto &surface = impl->units[id];
  if (surface.macros.empty())
    return;

  Impl::NamespaceCache namespaceCache;
  for (auto &decl : surface.macros) {
    Names visiting;
    const auto mode = impl->resolve(id, decl.scope, decl.target, visiting,
                                    decl.name.position, namespaceCache);
    if (!mode)
      continue;
    const auto name = decl.scope + decl.name.lexeme;
    const Candidate candidate{mode, !decl.conditional, decl.name};
    auto &aggregate = surface.members[name];
    aggregate.add(candidate);
    if (aggregate.mode == Conflict) {
      auto d = makeDiagnostic(DiagnosticId::MacroExpansion, decl.name,
                              {"Conditional declarations of a procedural macro "
                               "must agree on the input grammar."});
      if (aggregate.declaration.position != decl.name.position)
        d.related.push_back({tokenSpan(aggregate.declaration),
                             "The other input grammar is declared here."});
      impl->diagnostics.push_back(std::move(d));
    }
    if (decl.exported)
      surface.exports[name].add(candidate);
  }
}

struct ProceduralPrefix::Impl {
  ProceduralInputs &owner;
  ProceduralInputs::Impl &index;
  Import load;
  struct Frame {
    std::string scope;
    std::vector<UsingPath> usingNames;
    bool namespaceScope = true;
  };
  std::vector<Frame> stack{Frame{}};
  std::unordered_map<std::string, Names> aliases;
  NamespacePaths scopeNames;
  std::unordered_map<std::string, NamespacePaths> namespaceAliases;
  std::unordered_map<std::string, std::vector<UsingPath>> namespaceUses;
  std::unordered_map<std::string, Candidate> imported;
  std::unordered_set<SourceUnitId> visited;
  SourceUnitId member = 0;
  std::vector<SourceUnitId> peers;
  bool blockedPeer = false;
  std::size_t cursor = 0;
  int conditional = 0, paren = 0, bracket = 0;

  void includeNamespaces(SourceUnitId id, const Surface &surface,
                         bool exported) {
    addPaths(scopeNames, index.offeredScopes(id, surface, exported));
    ProceduralInputs::Impl::NamespaceCache cache;
    for (const auto &[path, bindings] : surface.aliases)
      for (const auto &binding : bindings)
        if (binding.namespaceAlias && (!exported || binding.exported))
          addPaths(namespaceAliases[path],
                   index.namespaceTargets(id, binding.scope, binding.target,
                                          binding.name.position, cache),
                   !binding.conditional);
  }

  void include(SourceUnitId id) {
    if (!id)
      return;
    for (auto dep : index.visible(id, true)) {
      if (!visited.insert(dep).second)
        continue;
      index.inspect(dep);
      const auto it = index.units.find(dep);
      if (it == index.units.end())
        continue;
      includeNamespaces(dep, it->second, true);
      for (const auto &[name, candidate] : it->second.exports)
        imported[name].add(candidate);
      for (const auto &[name, targets] : it->second.namespaces)
        aliases[name].insert(targets.begin(), targets.end());
    }
  }

  template <class Visit> void visitUsingScopes(Visit visit) const {
    for (auto it = stack.rbegin(); it != stack.rend(); ++it)
      if (visit(it->usingNames, it->scope))
        return;
    for (auto prefix = stack.back().scope;; prefix = parent(prefix)) {
      if (auto it = namespaceUses.find(prefix);
          it != namespaceUses.end() && visit(it->second, prefix))
        return;
      if (prefix.empty())
        return;
    }
  }

  NamespacePaths directNamespace(const std::string &path) const {
    NamespacePaths result;
    if (auto found = scopeNames.find(path); found != scopeNames.end())
      result.emplace(path, found->second);
    if (auto found = namespaceAliases.find(path);
        found != namespaceAliases.end())
      addPaths(result, found->second);
    return result;
  }

  NamespacePaths namespaceTargets(const std::string &name,
                                  bool includeUsings = true) const {
    return resolveNamespace(
        name, stack.back().scope,
        [&](const auto &path) { return directNamespace(path); },
        [&](const auto &head, auto &paths) {
          if (!includeUsings)
            return;
          visitUsingScopes([&](const auto &uses, const auto &) {
            for (const auto &use : uses) {
              if (!use.suffix.empty() && use.suffix != "::" + head)
                continue;
              for (const auto &[target, required] : use.receiver->targets)
                addPaths(paths, directNamespace(target + "::" + head),
                         required && !use.guarded);
            }
            return hasUnconditional(paths);
          });
        });
  }

  std::shared_ptr<const UsingReceiver>
  usingReceiver(const std::string &name) const {
    return std::make_shared<UsingReceiver>(
        UsingReceiver{name, namespaceTargets(name)});
  }

  void rememberUsing(std::shared_ptr<const UsingReceiver> receiver,
                     std::string suffix = {}) {
    auto &frame = stack.back();
    auto &uses =
        frame.namespaceScope ? namespaceUses[frame.scope] : frame.usingNames;
    uses.push_back({std::move(receiver), std::move(suffix), conditional != 0});
  }

  // Advance only over the proven prefix. Braces in source text do not enter
  // the token stream. Imports inside expressions never enter the graph.
  void advance(const std::vector<Token> &tokens, std::size_t stop) {
    using enum TokenKind;
    for (; cursor < stop; ++cursor) {
      const auto i = cursor;
      const auto kind = tokens[i].kind;
      if (kind == HASH_IF || kind == HASH_IFDEF || kind == HASH_IFNDEF)
        ++conditional;
      if (kind == HASH_ENDIF && conditional)
        --conditional;
      if (kind == LEFT_PAREN)
        ++paren;
      if (kind == RIGHT_PAREN && paren)
        --paren;
      if (kind == LEFT_BRACKET)
        ++bracket;
      if (kind == RIGHT_BRACKET && bracket)
        --bracket;
      if (kind == LEFT_BRACE)
        stack.push_back({stack.back().scope, {}, false});
      if (kind == RIGHT_BRACE && stack.size() > 1)
        stack.pop_back();
      if (kind == IMPORT && stack.size() == 1 && !paren && !bracket &&
          !conditional) {
        include(load(tokens, i, i && tokens[i - 1].kind == EXPORT));
      }
      if (kind != USING && kind != NAMESPACE)
        continue;
      auto j = i + 1;
      const bool opened =
          kind == USING && j < stop && tokens[j].kind == NAMESPACE;
      if (opened)
        ++j;
      std::size_t pathSegments = 0;
      const auto readPath = [&] {
        std::string text;
        while (j < stop && tokens[j].kind == IDENTIFIER) {
          ++pathSegments;
          if (!text.empty())
            text += "::";
          text += tokens[j++].lexeme;
          if (j >= stop || tokens[j].kind != SCOPE)
            break;
          ++j;
        }
        return text;
      };
      auto name = readPath();
      if (name.empty() || j >= stop)
        continue;
      if (kind == USING && !opened && tokens[j - 1].kind == SCOPE &&
          tokens[j].kind == LEFT_BRACE) {
        // Grouped selection supplies the same bindings as separate usings.
        const auto firstMember = ++j;
        std::size_t memberCount = 0;
        while (j < stop && (tokens[j].kind == IDENTIFIER ||
                            isPathSegmentKeyword(tokens[j].kind))) {
          ++memberCount;
          ++j;
          if (j >= stop || tokens[j].kind != COMMA)
            break;
          ++j;
        }
        if (memberCount != 0 && j + 1 < stop && tokens[j].kind == RIGHT_BRACE &&
            tokens[j + 1].kind == SEMICOLON) {
          if (usingGroupPrefixFits(name.size() + 2, pathSegments,
                                   memberCount)) {
            const auto receiver = usingReceiver(name);
            for (auto member = firstMember; member < j; member += 2)
              rememberUsing(receiver, "::" + tokens[member].lexeme);
          }
          cursor = j + 1;
        }
        continue;
      }
      if (kind == NAMESPACE && tokens[j].kind == LEFT_BRACE) {
        const auto &scope = stack.back().scope;
        for (auto split = name.find("::");;
             split = name.find("::", split + 2)) {
          scopeNames[scope + name.substr(0, split)] |= conditional == 0;
          if (split == std::string::npos)
            break;
        }
        stack.push_back({scope + name + "::"});
        cursor = j;
      } else if (kind == NAMESPACE && tokens[j].kind == EQUAL) {
        ++j;
        const auto target = readPath();
        if (j < stop && tokens[j].kind == SEMICOLON && !target.empty()) {
          const auto key = stack.back().scope + name;
          addPaths(namespaceAliases[key], namespaceTargets(target),
                   conditional == 0);
          aliases[key].insert(target);
          cursor = j;
        }
      } else if (kind == USING && tokens[j].kind == SEMICOLON) {
        if (opened) {
          rememberUsing(usingReceiver(name));
        } else if (auto split = name.rfind("::"); split != std::string::npos) {
          rememberUsing(usingReceiver(name.substr(0, split)),
                        name.substr(split));
        }
        cursor = j;
      }
    }
  }

  Candidate lookup(const std::string &path, const std::string &scope,
                   Names &seen, unsigned depth = 0) const {
    Candidate result;
    if (depth >= 64 || !seen.insert(scope + " " + path).second)
      return result;
    for (auto prefix = scope;; prefix = parent(prefix)) {
      if (auto it = imported.find(prefix + path); it != imported.end())
        result.add(it->second);
      for (auto split = path.find("::"); split != std::string::npos;
           split = path.find("::", split + 2)) {
        const auto qualifier = prefix + path.substr(0, split);
        const auto tail = path.substr(split);
        if (auto known = namespaceAliases.find(qualifier);
            known != namespaceAliases.end() && !known->second.empty()) {
          for (const auto &[target, required] : known->second) {
            auto candidate = lookup(target + tail, "", seen, depth + 1);
            candidate.required &= required;
            result.add(candidate);
          }
          continue;
        }
        const auto it = aliases.find(qualifier);
        if (it == aliases.end())
          continue;
        for (const auto &target : it->second)
          result.add(lookup(target + tail, prefix, seen, depth + 1));
      }
      if (result.required || prefix.empty())
        break;
    }
    return result;
  }
  Candidate binding(const std::vector<Token> &tokens, std::size_t end) const {
    std::size_t first = end;
    while (first >= 2 && tokens[first - 1].kind == TokenKind::SCOPE &&
           tokens[first - 2].kind == TokenKind::IDENTIFIER)
      first -= 2;
    std::string path;
    for (auto i = first; i <= end; ++i)
      path += tokens[i].lexeme;
    return select(path);
  }
  Candidate select(const std::string &path) const {
    Names seen;
    auto result = lookup(path, stack.back().scope, seen);
    if (result.required)
      return result;
    const auto split = path.find("::");
    if (split != std::string::npos &&
        hasUnconditional(namespaceTargets(path.substr(0, split), false)))
      return result;
    const auto selected = "::" + path.substr(0, split);
    const auto suffix =
        split == std::string::npos ? std::string() : path.substr(split);
    visitUsingScopes([&](const auto &uses, const auto &scope) {
      for (const auto &[receiver, member, guarded] : uses) {
        if (!member.empty() && member != selected)
          continue;
        const auto tail = member.empty() ? "::" + path : member + suffix;
        const auto consider = [&](const auto &prefix, const auto &lookupScope,
                                  bool required) {
          Names visited;
          auto candidate = lookup(prefix + tail, lookupScope, visited);
          candidate.required &= required && !guarded;
          result.add(candidate);
        };
        if (receiver->targets.empty())
          consider(receiver->spelling, scope, true);
        for (const auto &[target, required] : receiver->targets)
          consider(target, std::string(), required);
      }
      return result.required;
    });
    return result;
  }
};
ProceduralPrefix::ProceduralPrefix(ProceduralInputs &inputs, Import load)
    : impl(new Impl{inputs, *inputs.impl, std::move(load)}) {}
ProceduralPrefix::~ProceduralPrefix() = default;
// A caller can also provide macros to a sibling. Read declaration headers
// from the proven prefix before requesting those siblings. Only the parser
// sees the empty remainder of the unfinished body; nothing here publishes
// executable syntax, imports from a suffix, or speculative diagnostics.
void ProceduralPrefix::stageMember(SourceUnitId id,
                                   const std::vector<Token> &tokens,
                                   std::size_t begin, std::size_t end) {
  using enum TokenKind;
  impl->member = id;
  impl->advance(tokens, end);
  auto &index = impl->index;
  const auto *unit = index.graph.findUnit(id);
  const auto *text = unit ? index.sources.find(unit->path.string()) : nullptr;
  if (!text || end >= tokens.size())
    return;
  index.pending[id] = {impl->visited, begin};
  if (!std::any_of(tokens.begin() + begin, tokens.begin() + end,
                   [](const Token &t) { return t.kind == HASH_MACRO; }))
    return;
  std::vector<TokenKind> closes;
  std::size_t through = begin;
  for (auto i = begin; i < end; ++i) {
    const auto kind = tokens[i].kind;
    if (kind == LEFT_BRACE)
      closes.push_back(RIGHT_BRACE);
    if (kind == HASH_IF || kind == HASH_IFDEF || kind == HASH_IFNDEF)
      closes.push_back(HASH_ENDIF);
    if (!closes.empty() && kind == closes.back())
      closes.pop_back();
    if (kind == LEFT_BRACE || kind == RIGHT_BRACE || kind == HASH_ENDIF ||
        kind == SEMICOLON)
      through = i + 1;
  }
  std::vector<Token> header(tokens.begin() + begin, tokens.begin() + through);
  const auto &at = tokens[end];
  for (auto it = closes.rbegin(); it != closes.rend(); ++it)
    header.emplace_back(*it, *it == RIGHT_BRACE ? "}" : "#endif",
                        std::monostate{}, at.position, at.line, at.source);
  header.emplace_back(END_OF_FILE, "", std::monostate{}, at.position, at.line,
                      at.source);
  Parser parser(std::move(header), *text);
  auto program = parser.parse();
  auto &surface = index.units[id];
  surface = {};
  collect(program.declarations(), "", false, false, false, surface);
  ProceduralInputs::Impl::NamespaceCache namespaceCache;
  for (const auto &decl : surface.macros) {
    Names visiting;
    const auto mode = index.resolve(id, decl.scope, decl.target, visiting,
                                    decl.name.position, namespaceCache);
    if (mode)
      surface.members[decl.scope + decl.name.lexeme].add(
          {mode, !decl.conditional, decl.name});
  }
}
// Registered files share private declarations. This does not import a
// sibling's dependencies or expose those declarations to external clients.
void ProceduralPrefix::includeMember(SourceUnitId id) {
  if (!id)
    return;
  if (std::find(impl->peers.begin(), impl->peers.end(), id) ==
      impl->peers.end())
    impl->peers.push_back(id);
  const auto found = impl->index.units.find(id);
  if (found == impl->index.units.end())
    return;
  impl->includeNamespaces(id, found->second, false);
  for (const auto &[name, candidate] : found->second.members)
    impl->imported[name].add(candidate);
  for (const auto &[name, bindings] : found->second.aliases)
    for (const auto &binding : bindings)
      if (binding.name.kind != TokenKind::USING)
        impl->aliases[name].insert(binding.target);
}
// A peer may declare another macro after an earlier call. Once a sibling
// supplies that call's grammar we can extend the proven prefix. An unknown
// call is opaque only when both scans end at the same byte. No imports or
// diagnostics escape the probe. Each successful iteration advances at least
// one member all the way to its end.
void ProceduralPrefix::advanceMembers(const CompileLimits &limits,
                                      const std::function<bool()> &cancelled) {
  auto &index = impl->index;
  auto peers = impl->peers;
  if (!impl->member || std::none_of(peers.begin(), peers.end(), [&](auto id) {
        return index.pending.contains(id);
      }))
    return;
  peers.push_back(impl->member);
  std::unordered_set<SourceUnitId> completed;
  struct Unresolved {};
  bool changed;
  do {
    changed = false;
    impl->blockedPeer = false;
    for (const auto id : peers) {
      if (completed.contains(id))
        continue;
      const auto pending = index.pending.find(id);
      if (pending == index.pending.end())
        continue;
      const auto *unit = index.graph.findUnit(id);
      const auto *text =
          unit ? index.sources.find(unit->path.string()) : nullptr;
      if (!text || (cancelled && cancelled()))
        continue;
      ProceduralPrefix probe(impl->owner, [&](const auto &tokens, auto i,
                                              bool) {
        for (auto &edge : index.graph.imports())
          if (edge.requester == id &&
              edge.declaration.start ==
                  (edge.reexport && i ? tokens[i - 1] : tokens[i]).position &&
              edge.target)
            return *edge.target;
        throw Unresolved{};
      });

      for (auto other : peers)
        if (other != id)
          probe.includeMember(other);
      std::vector<std::size_t> unknown;
      Lexer lexer;
      lexer.selectProceduralSource(
          [&](const auto &tokens, auto end) {
            probe.impl->advance(tokens, end);
            const auto match = probe.impl->binding(tokens, end);
            if (match.mode == Conflict)
              throw Unresolved{};
            if (!match.mode)
              unknown.push_back(tokens.size());
            return match.mode == Source;
          },
          limits, cancelled);
      try {
        auto tokens = lexer.scan(*text, unit->path.string());
        if (lexer.hadError())
          throw Unresolved{};
        for (const auto opening : unknown) {
          const auto group = balancedSyntax(tokens, opening);
          if (!group.complete)
            throw Unresolved{};
          const auto start = tokens[opening].position;
          const auto size = tokens[group.end].position + 1 - start;
          if (size > limits.syntaxBytes)
            throw Unresolved{};
          Lexer alternate;
          auto other = alternate.scanProceduralGroup(
              text->substr(start, size), unit->path.string(), 0,
              ProceduralInputKind::Source, limits, cancelled);
          if (other.problem != ProceduralGroupScan::Problem::None ||
              other.offset != size)
            throw Unresolved{};
        }
        probe.stageMember(id, tokens, pending->second.begin, tokens.size() - 1);
        completed.insert(id);
        changed = true;
        if (id != impl->member)
          includeMember(id);
      } catch (const Unresolved &) {
        if (id != impl->member)
          impl->blockedPeer = true;
      }
    }
  } while (changed);
}
bool ProceduralPrefix::selectsSource(const std::vector<Token> &tokens,
                                     std::size_t end) {
  impl->advance(tokens, end);
  const auto match = impl->binding(tokens, end);
  if (!match.mode && impl->blockedPeer) {
    impl->index.diagnostics.push_back(
        makeDiagnostic(DiagnosticId::MacroExpansion, tokens[end],
                       {"Cannot establish the input grammar across mutually "
                        "dependent module files. "
                        "Place a macro signature before the dependent calls or "
                        "in the interface."}));
    throw AmbiguousInput{};
  }
  if (match.mode == Conflict) {
    impl->index.diagnostics.push_back(
        makeDiagnostic(DiagnosticId::MacroExpansion, tokens[end],
                       {"Possible bindings use different procedural input "
                        "grammars. Qualify the macro name."}));
    // No suffix may be interpreted as an import after an ambiguous boundary.
    throw AmbiguousInput{};
  }
  return match.mode == Source;
}
} // namespace lang
