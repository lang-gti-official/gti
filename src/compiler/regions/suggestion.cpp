// Names the lifetimes that a signature leaves out (see suggestion.h).
//
// A relation between two lifetimes of a signature is written by giving both
// the same name. That is stricter than `a outlives b`, never looser, so a body
// that needs the relation has it. What the name costs the callers they see.

#include "suggestion.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace lang::regions {
namespace {

using Edit = LifetimeSuggestion::Edit;
using Declaration = LifetimeSuggestion::Declaration;
using Kind = SuggestionEnd::Kind;
using Owner = SchemeOwner::Kind;

// There is no way to write it that this file knows.
struct Unwritable {
  const char *why;
};
constexpr const char *hidden =
    "an alias, a macro or a type's form hides where they belong";
// No signature makes the object that a method consumes last for its result.
constexpr const char *consumed =
    "the method consumes the object that its result borrows";
constexpr const char *sameAlready =
    "it needs one lifetime where two are written";

class Suggestion {
public:
  Suggestion(const HirProgram &hir, RegionSchemeProvider &schemes,
             const std::vector<SuggestionReliance> &reliances)
      : schemes(schemes), reliances(reliances) {
    for (const HirClassInstance &type : hir.classInstances())
      if (type.source)
        classes.emplace(type.declaration, type.source);
  }

  LifetimeSuggestion make(const SuggestionBody &body,
                          const std::vector<SuggestionNeed> &needs,
                          const InferredRelations &inferred) {
    declaration(body);
    name(body, needs);
    // What callers were asked for so far has to be written once the shorter
    // lifetime is.
    follow({body, &inferred});
    // Everything that a class with a new lifetime keeps under it.
    while (!renamed.empty()) {
      const ClassId id = *renamed.begin();
      renamed.erase(renamed.begin());
      for (const SuggestionReliance &reliance : reliances)
        if (reliance.body.ownerClass == id)
          follow(reliance);
    }
    LifetimeSuggestion result;
    for (const Entry &entry : entries) {
      Declaration written = entry.written;
      for (const auto &[slot, edit] : entry.edits)
        written.edits.push_back(edit);
      if (!written.edits.empty())
        result.declarations.push_back(std::move(written));
    }
    return result;
  }

private:
  // A token and the place behind it, or the number of an argument.
  using Slot = std::pair<std::size_t, std::size_t>;
  struct Entry {
    Declaration written;
    std::map<Slot, Edit> edits;
  };
  using Pick = std::function<std::optional<std::string>(std::size_t slot,
                                                        SchemeRegion region)>;

  RegionSchemeProvider &schemes;
  const std::vector<SuggestionReliance> &reliances;
  std::map<ClassId, const ClassDecl *> classes;
  std::vector<Entry> entries;
  std::map<std::pair<std::string, std::size_t>, std::size_t> entryOf;
  // The lifetimes that a class or a signature gets, by the region they name.
  std::map<ClassId, std::map<SchemeRegion, std::string>> classNames;
  std::map<SchemeOwner, std::map<SchemeRegion, std::string>,
           bool (*)(const SchemeOwner &, const SchemeOwner &)>
      ownNames{[](const SchemeOwner &left, const SchemeOwner &right) {
        return std::pair(left.kind, left.id) < std::pair(right.kind, right.id);
      }};
  std::set<ClassId> renamed;

  static void require(bool possible, const char *why = hidden) {
    if (!possible)
      throw Unwritable{why};
  }

  // ---- What is changed ----

  std::size_t entry(const Token &name, const Token &start) {
    require(!name.generated && !start.generated && start.source == name.source);
    const SourceSpan at = tokenSpan(name);
    const auto [found, added] =
        entryOf.emplace(std::pair(at.source, at.start), entries.size());
    if (added)
      entries.push_back({.written = {.start = start.position < name.position
                                                  ? tokenSpan(start)
                                                  : at,
                                     .name = at},
                         .edits = {}});
    return found->second;
  }

  static const Token &first(const TypeRef &type) {
    return type.name.segments.front();
  }

  std::size_t declaration(const SuggestionBody &body) {
    if (body.constructor)
      return entry(body.constructor->name(), body.constructor->name());
    require(body.function != nullptr);
    return entry(nameToken(*body.function), first(body.function->returnType()));
  }

  // An operator's own name is made up; its symbol is in the source.
  static const Token &nameToken(const FunctionDecl &function) {
    return function.operatorName() ? function.operatorName()->symbol
                                   : function.name();
  }

  void edit(std::size_t into, Edit::Place place, const Token &token,
            const std::string &name, std::size_t index = 0,
            std::size_t written = 0) {
    require(!token.generated);
    const auto [found, added] = entries[into].edits.emplace(
        Slot{token.position, index}, Edit{.place = place,
                                          .token = tokenSpan(token),
                                          .name = name,
                                          .index = index,
                                          .written = written});
    // One place cannot have two names.
    require(added || found->second.name == name);
  }

  // ---- Types ----

  // Whether a slot of `type` gets a name, and how many slots it has.
  static bool picks(const RegionType &type, const Pick &pick,
                    std::size_t &slot) {
    bool found = false;
    for (const SchemeRegion region : type.regions)
      found |= pick(slot++, region).has_value();
    for (const RegionType &argument : type.arguments)
      found |= picks(argument, pick, slot);
    return found;
  }

  void writeSlot(std::size_t into, const std::optional<LifetimeArgument> &old,
                 const Token &behind, const std::string &name) {
    if (!old)
      edit(into, Edit::Place::Behind, behind, name);
    else if (old->name.lexeme != name)
      edit(into, Edit::Place::Instead, old->name, name);
  }

  void writeArgument(std::size_t into, const TypeRef &type, std::size_t index,
                     const std::string &name) {
    if (index >= type.lifetimeArguments.size())
      edit(into, Edit::Place::Argument, type.name.last(), name, index,
           type.lifetimeArguments.size());
    else if (type.lifetimeArguments[index].name.last().lexeme != name)
      edit(into, Edit::Place::Instead,
           type.lifetimeArguments[index].name.last(), name);
  }

  // Writes the names that `pick` has for the slots of a written type. `slot`
  // counts them as TypeTable::flatten does.
  void write(std::size_t into, const TypeRef &syntax, const RegionType &type,
             const Pick &pick, std::size_t &slot, bool referent = false,
             std::size_t pointers = 0) {
    std::size_t end = slot;
    if (!picks(type, pick, end)) {
      slot = end;
      return;
    }
    require(!syntax.isFunctionSignature() && !syntax.isNativeFunction() &&
            !syntax.packExpansion && !syntax.qualifiedOwner &&
            syntax.arrayExtents.empty() && !type.packExpansion);
    if (type.erased.kind == SemanticType::Reference) {
      require(!referent && syntax.reference && type.regions.size() == 1 &&
              type.arguments.size() == 1);
      if (const auto name = pick(slot, type.regions.front()))
        writeSlot(into, syntax.referenceLifetime, *syntax.reference, *name);
      ++slot;
      write(into, syntax, type.arguments.front(), pick, slot, true);
      return;
    }
    require(referent || !syntax.reference);
    if (type.erased.kind == SemanticType::RawPointer) {
      require(pointers < syntax.pointers.size() && type.regions.empty() &&
              type.arguments.size() == 1);
      write(into, syntax, type.arguments.front(), pick, slot, referent,
            pointers + 1);
      return;
    }
    require(pointers == syntax.pointers.size());
    const std::string &written = syntax.name.last().lexeme;
    if (type.erased.kind == SemanticType::StringView ||
        type.erased.kind == SemanticType::CString) {
      require(written == (type.erased.kind == SemanticType::StringView
                              ? "string_view"
                              : "c_string"));
      if (const auto name = pick(slot, type.regions.front()))
        writeArgument(into, syntax, 0, *name);
      ++slot;
      return;
    }
    if (type.erased.kind == SemanticType::UniqueOwner) {
      require(type.regions.empty() && type.arguments.size() == 1 &&
              syntax.arguments.size() == 1);
      write(into, syntax.arguments[0], type.arguments[0], pick, slot);
      return;
    }
    // An alias shows neither the slots nor their order.
    const auto found = classes.find(type.erased.classId);
    require(type.erased.classId != 0 && found != classes.end() &&
            found->second->name().lexeme == written &&
            syntax.arguments.size() == type.arguments.size());
    for (std::size_t i = 0; i < type.regions.size(); ++i)
      if (const auto name = pick(slot++, type.regions[i])) {
        // The class can only be given what it declares.
        const RegionScheme &open =
            schemes.regionScheme({Owner::Class, type.erased.classId});
        require(!open.incomplete && open.receiver &&
                i < open.receiver->regions.size());
        const SchemeRegion own = open.receiver->regions[i];
        nameOf(type.erased.classId, own);
        writeArgument(into, syntax, number(type.erased.classId, own), *name);
      }
    for (std::size_t i = 0; i < type.arguments.size(); ++i)
      write(into, syntax.arguments[i], type.arguments[i], pick, slot);
  }

  void write(std::size_t into, const TypeRef &syntax, const RegionType &type,
             const Pick &pick) {
    std::size_t slot = 0;
    write(into, syntax, type, pick, slot);
  }

  // ---- Names ----

  static std::string unused(const std::set<std::string> &taken) {
    for (char letter = 'a'; letter <= 'z'; ++letter)
      if (!taken.contains(std::string(1, letter)))
        return std::string(1, letter);
    throw Unwritable{hidden};
  }

  static void take(const std::vector<GenericParameter> &parameters,
                   std::set<std::string> &taken) {
    for (const GenericParameter &parameter : parameters)
      taken.insert(parameter.name.lexeme);
  }

  // Which lifetime argument of the class names a region.
  std::size_t number(ClassId id, SchemeRegion region) {
    const RegionScheme &scheme = schemes.regionScheme({Owner::Class, id});
    if (scheme.regions[region].kind == SchemeRegionKind::Declared)
      return region - 1;
    // New ones follow those that it has. The edits are in the order of their
    // numbers, whatever order they are found in.
    const std::size_t declared = static_cast<std::size_t>(std::ranges::count(
        scheme.regions, SchemeRegionKind::Declared, &SchemeRegionInfo::kind));
    require(region > declared);
    return region - 1;
  }

  // The name of a class's own lifetime. One without a name gets it here, and
  // with it every field that keeps something for that long.
  std::string nameOf(ClassId id, SchemeRegion region) {
    // By value: another scheme can move this one.
    const RegionScheme scheme = schemes.regionScheme({Owner::Class, id});
    require(!scheme.incomplete && region != staticSchemeRegion &&
            region < scheme.regions.size());
    if (scheme.regions[region].kind == SchemeRegionKind::Declared)
      return scheme.regions[region].name;
    require(scheme.regions[region].kind == SchemeRegionKind::Elided);
    if (const auto known = classNames[id].find(region);
        known != classNames[id].end())
      return known->second;
    const auto found = classes.find(id);
    require(found != classes.end());
    const ClassDecl &source = *found->second;
    // Its arguments are patterns, not parameters.
    require(source.genericArgumentPatterns().empty() && source.bases().empty());
    // An earlier lifetime without a name would take this one's place.
    for (SchemeRegion before = 1; before < region; ++before)
      if (scheme.regions[before].kind == SchemeRegionKind::Elided)
        nameOf(id, before);
    std::set<std::string> taken;
    take(source.sourceGenericParameters(), taken);
    std::vector<const VariableDecl *> fields;
    for (const StmtPtr &member : source.members()) {
      if (const auto *method = stmtAs<FunctionDecl>(member.get()))
        take(method->sourceGenericParameters(), taken);
      if (const auto *field = stmtAs<VariableDecl>(member.get());
          field && !field->isStatic())
        fields.push_back(field);
    }
    for (const auto &[other, name] : classNames[id])
      taken.insert(name);
    const std::string name = unused(taken);
    classNames[id].emplace(region, name);
    renamed.insert(id);
    const std::size_t into = entry(source.name(), source.name());
    edit(into, Edit::Place::Parameter, source.name(), name, number(id, region));
    require(fields.size() == scheme.members.size());
    for (std::size_t i = 0; i < fields.size(); ++i) {
      require(scheme.members[i].kind == SchemeMember::Kind::Field);
      const Pick pick = [&](std::size_t, SchemeRegion at) {
        return at == region ? std::optional(name) : std::nullopt;
      };
      std::size_t slot = 0;
      if (picks(scheme.members[i].type, pick, slot))
        write(entry(fields[i]->name(), first(fields[i]->type())),
              fields[i]->type(), scheme.members[i].type, pick);
    }
    return name;
  }

  // The name of a lifetime of the signature, if it has or can get one.
  std::string nameOf(const SuggestionBody &body, const RegionScheme &scheme,
                     SchemeRegion region) {
    require(region < scheme.regions.size());
    if (region == staticSchemeRegion)
      return "static";
    const SchemeRegionInfo &info = scheme.regions[region];
    if (info.kind == SchemeRegionKind::Declared || info.name == "this")
      return info.name;
    require(info.kind == SchemeRegionKind::Elided);
    if (belongsToClass(body, region))
      return nameOf(body.ownerClass, region);
    if (const auto known = ownNames[scheme.owner].find(region);
        known != ownNames[scheme.owner].end())
      return known->second;
    // Not a constructor, whose lifetimes are its object's.
    require(body.function && isParameter(scheme, region));
    std::set<std::string> taken;
    take(body.function->sourceGenericParameters(), taken);
    if (const auto owner = classes.find(body.ownerClass);
        owner != classes.end())
      take(owner->second->sourceGenericParameters(), taken);
    for (const auto &[other, name] : classNames[body.ownerClass])
      taken.insert(name);
    for (const auto &[other, name] : ownNames[scheme.owner])
      taken.insert(name);
    const std::string name = unused(taken);
    edit(declaration(body), Edit::Place::Parameter, nameToken(*body.function),
         name,
         body.function->lifetimeParameters().size() +
             ownNames[scheme.owner].size());
    call(body, scheme, region, name);
    return name;
  }

  bool belongsToClass(const SuggestionBody &body, SchemeRegion region) {
    if (body.ownerClass == 0)
      return false;
    const RegionScheme &open =
        schemes.regionScheme({Owner::Class, body.ownerClass});
    return open.receiver && std::ranges::find(open.receiver->regions, region) !=
                                open.receiver->regions.end();
  }

  static bool isParameter(const RegionScheme &scheme, SchemeRegion region) {
    const Pick pick = [&](std::size_t, SchemeRegion at) {
      return at == region ? std::optional<std::string>("") : std::nullopt;
    };
    return std::ranges::any_of(scheme.parameters, [&](const RegionType &type) {
      std::size_t slot = 0;
      return picks(type, pick, slot);
    });
  }

  // Gives an unwritten lifetime of a parameter a name.
  void call(const SuggestionBody &body, const RegionScheme &scheme,
            SchemeRegion region, const std::string &name) {
    require(isParameter(scheme, region));
    if (!ownNames[scheme.owner].emplace(region, name).second) {
      require(ownNames[scheme.owner].at(region) == name);
      return;
    }
    const Pick pick = [&](std::size_t, SchemeRegion at) {
      return at == region ? std::optional(name) : std::nullopt;
    };
    const auto &parameters = body.function ? body.function->parameters()
                                           : body.constructor->parameters();
    require(parameters.size() == scheme.parameters.size());
    const std::size_t into = declaration(body);
    for (std::size_t i = 0; i < parameters.size(); ++i)
      write(into, parameters[i].type, scheme.parameters[i], pick);
  }

  // Whether a name can be chosen for it: nothing written has one yet.
  bool open(const SuggestionBody &body, const RegionScheme &scheme,
            SchemeRegion region) {
    return region != staticSchemeRegion &&
           scheme.regions[region].kind == SchemeRegionKind::Elided &&
           scheme.regions[region].name != "this" &&
           !belongsToClass(body, region) &&
           !ownNames[scheme.owner].contains(region) &&
           isParameter(scheme, region);
  }

  // ---- Relations ----

  static SchemeRegion regionAt(const RegionScheme &scheme,
                               const SuggestionEnd &end) {
    if (end.kind == Kind::Static)
      return staticSchemeRegion;
    require(end.kind != Kind::Consumed, consumed);
    // The signature's own lifetimes come first in the order of the scheme.
    require(end.kind == Kind::Position &&
            end.index + 1 < scheme.regions.size());
    return static_cast<SchemeRegion>(end.index + 1);
  }

  // One name for two lifetimes of the inputs.
  void unite(const SuggestionBody &body, const RegionScheme &scheme,
             SchemeRegion longer, SchemeRegion shorter) {
    if (open(body, scheme, longer))
      call(body, scheme, longer, nameOf(body, scheme, shorter));
    else if (open(body, scheme, shorter))
      call(body, scheme, shorter, nameOf(body, scheme, longer));
    else
      require(nameOf(body, scheme, longer) == nameOf(body, scheme, shorter),
              sameAlready);
  }

  void name(const SuggestionBody &body,
            const std::vector<SuggestionNeed> &needs) {
    const RegionScheme scheme = schemes.regionScheme(body.owner);
    require(!scheme.incomplete &&
            std::ranges::none_of(scheme.regions, [](const auto &region) {
              return region.kind == SchemeRegionKind::Bound;
            }));
    // What each slot of the result has to last as long as.
    std::map<std::size_t, std::set<SchemeRegion>> results;
    for (const SuggestionNeed &need : needs) {
      const bool longer = need.longer.kind == Kind::Result;
      const bool shorter = need.shorter.kind == Kind::Result;
      require(!longer || !shorter);
      if (shorter)
        results[need.shorter.index].insert(regionAt(scheme, need.longer));
      else if (longer)
        results[need.longer.index].insert(regionAt(scheme, need.shorter));
      else
        unite(body, scheme, regionAt(scheme, need.longer),
              regionAt(scheme, need.shorter));
    }
    if (results.empty())
      return;
    require(body.function && scheme.result && !body.function->isAsync());
    std::map<std::size_t, std::string> names;
    for (const auto &[slot, inputs] : results) {
      // The first with a name decides for all of them.
      SchemeRegion chosen = *inputs.begin();
      for (const SchemeRegion region : inputs)
        if (!open(body, scheme, region)) {
          chosen = region;
          break;
        }
      for (const SchemeRegion region : inputs)
        if (region != chosen)
          unite(body, scheme, region, chosen);
      names.emplace(slot, nameOf(body, scheme, chosen));
    }
    // A name inside a referenced type would be read as the reference's own.
    if (scheme.result->erased.kind == SemanticType::Reference &&
        !names.contains(0))
      names.emplace(0, nameOf(body, scheme, scheme.result->regions.front()));
    write(declaration(body), body.function->returnType(), *scheme.result,
          [&](std::size_t slot, SchemeRegion) {
            const auto found = names.find(slot);
            return found == names.end() ? std::nullopt
                                        : std::optional(found->second);
          });
  }

  // A body that relies on its callers for a lifetime that now has a name.
  void follow(const SuggestionReliance &reliance) {
    // A struct without a constructor of its own has nothing to write there.
    if (reliance.body.constructor &&
        reliance.body.constructor->name().generated)
      return;
    const RegionScheme scheme = schemes.regionScheme(reliance.body.owner);
    if (scheme.incomplete)
      return;
    for (bool changed = true; changed;) {
      changed = false;
      for (const auto &[longer, shorter] : *reliance.inferred) {
        if (shorter == staticSlotPosition)
          continue;
        const SchemeRegion kept = regionAt(scheme, {Kind::Position, longer});
        const SchemeRegion where = regionAt(scheme, {Kind::Position, shorter});
        if (!open(reliance.body, scheme, kept) ||
            !named(reliance.body, scheme, where))
          continue;
        call(reliance.body, scheme, kept, nameOf(reliance.body, scheme, where));
        changed = true;
      }
    }
  }

  // Whether the source writes a name for it, or will.
  bool named(const SuggestionBody &body, const RegionScheme &scheme,
             SchemeRegion region) {
    if (scheme.regions[region].kind == SchemeRegionKind::Declared ||
        ownNames[scheme.owner].contains(region))
      return true;
    const auto known = classNames.find(body.ownerClass);
    return belongsToClass(body, region) && known != classNames.end() &&
           known->second.contains(region);
  }
};

} // namespace

LifetimeSuggestion
suggestLifetimes(const HirProgram &hir, RegionSchemeProvider &schemes,
                 const SuggestionBody &body,
                 const std::vector<SuggestionNeed> &needs,
                 const InferredRelations &inferred,
                 const std::vector<SuggestionReliance> &reliances) {
  if (body.function && body.function->isOverride())
    return {.none = "the base class decides what an override can promise"};
  try {
    return Suggestion(hir, schemes, reliances).make(body, needs, inferred);
  } catch (const Unwritable &refused) {
    return {.none = refused.why};
  }
}

} // namespace lang::regions

namespace lang {
namespace {

// The place behind the `>` that closes the brackets at `open`.
std::optional<std::size_t> closing(std::string_view text, std::size_t open) {
  std::size_t depth = 0, groups = 0;
  for (std::size_t at = open; at < text.size(); ++at) {
    const char c = text[at];
    if (c == '(' || c == '[')
      ++groups;
    else if ((c == ')' || c == ']') && groups != 0)
      --groups;
    else if (c == '{' || c == ';' || c == '"' || c == '/')
      return std::nullopt;
    else if (groups == 0 && c == '<')
      ++depth;
    else if (groups == 0 && c == '>' && --depth == 0)
      return at;
  }
  return std::nullopt;
}

std::size_t skipSpace(std::string_view text, std::size_t at) {
  while (at < text.size() && (text[at] == ' ' || text[at] == '\n'))
    ++at;
  return at;
}

// The symbols of `operator()` and `operator[]` are two tokens.
std::size_t symbolEnd(std::string_view text, std::size_t end) {
  if (end == 0 || (text[end - 1] != '(' && text[end - 1] != '['))
    return end;
  const std::size_t close = text.find(text[end - 1] == '(' ? ')' : ']', end);
  return close == std::string_view::npos ? end : close + 1;
}

// Where a declaration's head ends: before its body, its initializers or `;`.
std::size_t headEnd(std::string_view text, std::size_t at) {
  std::size_t groups = 0;
  for (; at < text.size(); ++at) {
    const char c = text[at];
    if (c == '(' || c == '[')
      ++groups;
    else if ((c == ')' || c == ']') && groups != 0)
      --groups;
    else if (groups == 0 && c == ':' && at + 1 < text.size() &&
             text[at + 1] == ':')
      ++at;
    else if (groups == 0 && (c == '{' || c == ';' || c == ':' || c == '='))
      break;
  }
  return at;
}

} // namespace

std::optional<WrittenSuggestion>
writeSuggestion(const LifetimeSuggestion &suggestion,
                const SourceManager &sources) {
  using Place = LifetimeSuggestion::Edit::Place;
  WrittenSuggestion result;
  for (const LifetimeSuggestion::Declaration &declaration :
       suggestion.declarations) {
    const std::string *text = sources.find(declaration.name.source);
    if (!text)
      return std::nullopt;
    std::vector<WrittenSuggestion::Edit> edits;
    // The lifetimes that one token gets, by number.
    std::map<std::size_t,
             std::map<std::size_t, const LifetimeSuggestion::Edit *>>
        lists;
    for (const LifetimeSuggestion::Edit &edit : declaration.edits) {
      const SourceSpan &at = edit.token;
      if (at.end > text->size())
        return std::nullopt;
      if (edit.place == Place::Behind)
        edits.push_back({at.source, at.end, at.end, "<" + edit.name + ">"});
      else if (edit.place == Place::Instead)
        edits.push_back({at.source, at.start, at.end, edit.name});
      else
        lists[symbolEnd(*text, at.end)].emplace(edit.index, &edit);
    }
    for (const auto &[end, list] : lists) {
      const bool parameters = list.begin()->second->place == Place::Parameter;
      const std::size_t open = skipSpace(*text, end);
      const bool has = open < text->size() && (*text)[open] == '<';
      const std::optional<std::size_t> close =
          has ? closing(*text, open) : std::nullopt;
      if (has && !close)
        return std::nullopt;
      std::string names;
      std::size_t next = list.begin()->second->written;
      for (const auto &[index, edit] : list) {
        for (; !parameters && next < index; ++next)
          names += names.empty() ? "_" : ", _";
        next = index + 1;
        names += (names.empty() ? "" : ", ") +
                 std::string(parameters ? "lifetime " : "") + edit->name;
      }
      const std::string &source = declaration.name.source;
      if (has)
        edits.push_back({source, *close, *close, ", " + names});
      else
        edits.push_back({source, end, end, "<" + names + ">"});
    }
    std::ranges::sort(edits, {}, &WrittenSuggestion::Edit::start);
    // The head as it will be, on one line. It starts after what comes before
    // it on its own line, such as the class it is in.
    std::size_t start = text->find_last_of("\n{};", declaration.start.start);
    start = start == std::string::npos ? 0 : start + 1;
    start = text->find_first_not_of(" \t", start);
    const std::size_t end =
        headEnd(*text, symbolEnd(*text, declaration.name.end));
    std::string head = text->substr(start, end - start);
    for (auto edit = edits.rbegin(); edit != edits.rend(); ++edit) {
      if (edit->start < start || edit->end > end)
        return std::nullopt;
      head.replace(edit->start - start, edit->end - edit->start,
                   edit->replacement);
    }
    std::string line;
    for (const char c : head)
      if (c != ' ' && c != '\n' && c != '\t')
        line += c;
      else if (!line.empty() && line.back() != ' ')
        line += ' ';
    while (!line.empty() && line.back() == ' ')
      line.pop_back();
    result.heads.push_back(
        {declaration.name.source, declaration.name.line, std::move(line)});
    std::ranges::move(edits, std::back_inserter(result.edits));
  }
  return result;
}

} // namespace lang
