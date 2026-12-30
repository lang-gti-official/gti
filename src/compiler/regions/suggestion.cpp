// Names the lifetimes that a signature leaves out (see suggestion.h).
//
// A relation between two lifetimes of a signature is written by giving both
// the same name. That is stricter than `a outlives b`, never looser, so a body
// that needs the relation has it. What the name costs the callers they see.

#include "suggestion.h"

#include "gti/lexer.h"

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

  SuggestedLifetimes make(const std::vector<SuggestionTarget> &targets) {
    for (const SuggestionTarget &target : targets) {
      declaration(target.body);
      name(target.body, target.needs);
    }
    // What callers were asked for so far has to be written once the shorter
    // lifetime is.
    for (const SuggestionTarget &target : targets)
      follow({target.body, target.inferred});
    // Everything that a class with a new lifetime keeps under it.
    while (!renamed.empty()) {
      const ClassId id = *renamed.begin();
      renamed.erase(renamed.begin());
      for (const SuggestionReliance &reliance : reliances)
        if (reliance.body.ownerClass == id)
          follow(reliance);
    }
    SuggestedLifetimes result;
    const auto add = [&](const SuggestionBody &body) {
      if (std::ranges::none_of(result.signatures, [&](const auto &known) {
            return known.owner == body.owner;
          }))
        result.signatures.push_back(signature(body));
    };
    for (const SuggestionTarget &target : targets)
      add(target.body);
    for (const SuggestionReliance &reliance : reliances)
      add(reliance.body);
    for (const Entry &entry : entries) {
      Declaration written = entry.written;
      for (const auto &[slot, edit] : entry.edits)
        written.edits.push_back(edit);
      if (!written.edits.empty())
        result.text.declarations.push_back(std::move(written));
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
  struct ByOwner {
    bool operator()(const SchemeOwner &left, const SchemeOwner &right) const {
      return std::pair(left.kind, left.id) < std::pair(right.kind, right.id);
    }
  };
  std::map<SchemeOwner, std::map<SchemeRegion, std::string>, ByOwner> ownNames;
  // The lifetimes that slots of a result get.
  std::map<SchemeOwner, std::map<std::size_t, SchemeRegion>, ByOwner>
      resultNames;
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
            std::size_t written = 0, bool partial = false) {
    require(!token.generated);
    const auto [found, added] = entries[into].edits.emplace(
        Slot{token.position, index}, Edit{.place = place,
                                          .token = tokenSpan(token),
                                          .name = name,
                                          .index = index,
                                          .written = written,
                                          .partial = partial});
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
                     const std::string &name, bool partial = false) {
    if (index >= type.lifetimeArguments.size())
      edit(into, Edit::Place::Argument, type.name.last(), name, index,
           type.lifetimeArguments.size(), partial);
    else if (type.lifetimeArguments[index].name.last().lexeme != name)
      edit(into, Edit::Place::Instead,
           type.lifetimeArguments[index].name.last(), name, 0, 0, partial);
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
    std::map<std::size_t, std::string> names;
    std::size_t named = 0;
    for (std::size_t i = 0; i < type.regions.size(); ++i)
      if (const auto name = pick(slot++, type.regions[i])) {
        // The class can only be given what it declares.
        const RegionScheme &open =
            schemes.regionScheme({Owner::Class, type.erased.classId});
        require(!open.incomplete && open.receiver &&
                i < open.receiver->regions.size());
        const SchemeRegion own = open.receiver->regions[i];
        nameOf(type.erased.classId, own);
        names.emplace(number(type.erased.classId, own), *name);
      }
    for (std::size_t i = 0; i < type.regions.size(); ++i)
      named += names.contains(i) ||
               (i < syntax.lifetimeArguments.size() &&
                syntax.lifetimeArguments[i].name.last().lexeme != "_");
    for (const auto &[index, name] : names)
      writeArgument(into, syntax, index, name, named != type.regions.size());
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
      resultNames[scheme.owner].emplace(slot, chosen);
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
    if (writesNothing(reliance.body))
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

  // Whether it is the constructor of a struct that has none of its own.
  static bool writesNothing(const SuggestionBody &body) {
    return body.constructor && body.constructor->name().generated;
  }

  // What the signature says with all that is written.
  SuggestedSignature signature(const SuggestionBody &body) {
    SuggestedSignature result{.owner = body.owner};
    const RegionScheme scheme = schemes.regionScheme(body.owner);
    if (scheme.incomplete || writesNothing(body))
      return result;
    std::map<std::string, std::vector<std::size_t>> positions;
    for (SchemeRegion region = 1; region < scheme.regions.size(); ++region)
      if (named(body, scheme, region)) {
        result.named.insert(region - 1);
        positions[nameOf(body, scheme, region)].push_back(region - 1);
      }
    for (const auto &[name, same] : positions)
      for (const std::size_t longer : same) {
        if (name == "static")
          result.same.emplace_back(longer, staticSlotPosition);
        for (const std::size_t shorter : same)
          if (longer != shorter)
            result.same.emplace_back(longer, shorter);
      }
    if (const auto found = resultNames.find(body.owner);
        found != resultNames.end())
      for (const auto &[slot, region] : found->second)
        result.result.emplace(
            slot,
            region == staticSchemeRegion
                ? SuggestionEnd{.kind = Kind::Static}
                : SuggestionEnd{.kind = Kind::Position,
                                .index = static_cast<std::size_t>(region - 1)});
    return result;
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

SuggestedLifetimes
suggestLifetimes(const HirProgram &hir, RegionSchemeProvider &schemes,
                 const std::vector<SuggestionTarget> &targets,
                 const std::vector<SuggestionReliance> &reliances) {
  if (std::ranges::any_of(targets, [](const SuggestionTarget &target) {
        return target.body.function && target.body.function->isOverride();
      }))
    return {.text = {.none = "the base class decides what an override can "
                             "promise"}};
  try {
    return Suggestion(hir, schemes, reliances).make(targets);
  } catch (const Unwritable &refused) {
    return {.text = {.none = refused.why}};
  }
}

std::optional<SourceSpan> writtenPlace(const Expr &expression) {
  if (const auto &whole = expression.writtenOrigin())
    return *whole;
  const Token anchor = expressionAnchorToken(expression);
  if (anchor.generated || anchor.lexeme.empty())
    return std::nullopt;
  SourceSpan place = tokenSpan(anchor);
  bool together = !place.source.empty();
  const auto add = [&](const std::optional<SourceSpan> &part) {
    if (!part || part->source != place.source) {
      together = false;
      return;
    }
    if (part->start < place.start) {
      place.start = part->start;
      place.line = part->line;
    }
    place.end = std::max(place.end, part->end);
  };
  const auto operand = [&](const ExprPtr &one) {
    add(one ? writtenPlace(*one) : std::nullopt);
  };
  if (const auto *call = exprAs<Call>(&expression)) {
    operand(call->callee());
  } else if (const auto *get = exprAs<Get>(&expression)) {
    operand(get->object());
  } else if (const auto *binary = exprAs<Binary>(&expression)) {
    operand(binary->left());
    operand(binary->right());
  } else if (const auto *logical = exprAs<Logical>(&expression)) {
    operand(logical->left());
    operand(logical->right());
  } else if (const auto *unary = exprAs<Unary>(&expression)) {
    operand(unary->right());
  } else if (const auto *postfix = exprAs<Postfix>(&expression)) {
    operand(postfix->expression());
  } else if (const auto *index = exprAs<Index>(&expression)) {
    // The closing bracket is not kept. It follows the index.
    operand(index->object());
    operand(index->index());
    ++place.end;
  } else if (const auto *made = exprAs<DirectInitializer>(&expression)) {
    if (!made->closingBrace().generated)
      add(tokenSpan(made->closingBrace()));
  } else if (const auto *name = exprAs<QualifiedName>(&expression)) {
    add(tokenSpan(name->name().segments.front()));
  } else if (const auto *cast = exprAs<Conversion>(&expression)) {
    if (!cast->paren().generated)
      add(tokenSpan(cast->paren()));
  } else if (const auto *group = exprAs<Grouping>(&expression)) {
    return group->expression() ? writtenPlace(*group->expression())
                               : std::nullopt;
  }
  return together ? std::optional(place) : std::nullopt;
}

} // namespace lang::regions

namespace lang {
namespace {

// A source by its tokens, so that no comment or literal is taken for code.
class Written {
public:
  explicit Written(const std::string &text)
      : text(text), tokens(Lexer().scan(text)) {}

  // The first token that does not begin before a place in the text.
  [[nodiscard]] std::size_t from(std::size_t place) const {
    return static_cast<std::size_t>(
        std::ranges::lower_bound(tokens, place, {}, &Token::position) -
        tokens.begin());
  }
  [[nodiscard]] TokenKind kind(std::size_t at) const {
    return at < tokens.size() ? tokens[at].kind : TokenKind::END_OF_FILE;
  }
  [[nodiscard]] bool ended(std::size_t at) const {
    return kind(at) == TokenKind::END_OF_FILE;
  }
  [[nodiscard]] std::size_t begin(std::size_t at) const {
    return at < tokens.size() ? tokens[at].position : text.size();
  }
  [[nodiscard]] std::size_t end(std::size_t at) const {
    const Token &token = tokens[at];
    return token.position +
           (token.sourceLength != 0 ? token.sourceLength : token.lexeme.size());
  }
  [[nodiscard]] std::string spelling(std::size_t at) const {
    return text.substr(begin(at), end(at) - begin(at));
  }
  [[nodiscard]] int line(std::size_t at) const { return tokens[at].line; }

  // Counts parentheses and brackets, and says whether one is open.
  static bool group(TokenKind kind, std::size_t &depth) {
    if (kind == TokenKind::LEFT_PAREN || kind == TokenKind::LEFT_BRACKET)
      ++depth;
    else if ((kind == TokenKind::RIGHT_PAREN ||
              kind == TokenKind::RIGHT_BRACKET) &&
             depth != 0)
      --depth;
    return depth != 0;
  }

  // The `>` that closes the brackets at `open`.
  [[nodiscard]] std::optional<std::size_t> closing(std::size_t open) const {
    std::size_t depth = 0, groups = 0;
    for (std::size_t at = open; !ended(at); ++at) {
      if (group(kind(at), groups))
        continue;
      if (kind(at) == TokenKind::LEFT_BRACE || kind(at) == TokenKind::SEMICOLON)
        return std::nullopt;
      if (kind(at) == TokenKind::LESS)
        ++depth;
      else if (kind(at) == TokenKind::GREATER && --depth == 0)
        return at;
    }
    return std::nullopt;
  }

  // The symbols of `operator()` and `operator[]` are two tokens.
  [[nodiscard]] std::size_t symbolEnd(std::size_t place) const {
    const std::size_t next = from(place);
    if (next == 0 || (kind(next - 1) != TokenKind::LEFT_PAREN &&
                      kind(next - 1) != TokenKind::LEFT_BRACKET))
      return place;
    return ended(next) ? place : end(next);
  }

  // Where a declaration's head ends: before its body, its initializers or `;`.
  [[nodiscard]] std::size_t headEnd(std::size_t at) const {
    for (std::size_t groups = 0; !ended(at); ++at)
      if (!group(kind(at), groups) &&
          (kind(at) == TokenKind::LEFT_BRACE ||
           kind(at) == TokenKind::SEMICOLON || kind(at) == TokenKind::COLON ||
           kind(at) == TokenKind::EQUAL))
        break;
    return at;
  }

  // The first place in the body at `at` that has the name as an argument in
  // angle brackets.
  [[nodiscard]] std::optional<std::size_t>
  argumentInBody(std::size_t at, const std::string &name) const {
    if (kind(at) != TokenKind::LEFT_BRACE)
      return std::nullopt;
    for (std::size_t depth = 0; !ended(at); ++at) {
      if (kind(at) == TokenKind::LEFT_BRACE)
        ++depth;
      else if (kind(at) == TokenKind::RIGHT_BRACE && --depth == 0)
        break;
      else if (kind(at) == TokenKind::IDENTIFIER &&
               (kind(at - 1) == TokenKind::LESS ||
                kind(at - 1) == TokenKind::COMMA) &&
               (kind(at + 1) == TokenKind::GREATER ||
                kind(at + 1) == TokenKind::COMMA) &&
               spelling(at) == name)
        return at;
    }
    return std::nullopt;
  }

  // The tokens from `first` up to `last` on one line, with the edits made, or
  // nothing if one of them is elsewhere.
  [[nodiscard]] std::optional<std::string>
  line(std::size_t first, std::size_t last,
       const std::vector<WrittenSuggestion::Edit> &edits) const {
    std::string result;
    auto edit = edits.begin();
    const auto insert = [&](std::size_t place) {
      for (; edit != edits.end() && edit->start == place && edit->end == place;
           ++edit)
        result += edit->replacement;
    };
    for (std::size_t at = first; at < last; ++at) {
      if (at != first) {
        insert(end(at - 1));
        if (begin(at) != end(at - 1))
          result += ' ';
      }
      insert(begin(at));
      if (edit != edits.end() && edit->start == begin(at) &&
          edit->end == end(at))
        result += (edit++)->replacement;
      else
        result += spelling(at);
    }
    if (first != last)
      insert(end(last - 1));
    return edit == edits.end() ? std::optional(result) : std::nullopt;
  }

private:
  const std::string &text;
  std::vector<Token> tokens;
};

} // namespace

std::set<std::string> regions::foreignFiles(const SourceGraph &graph) {
  std::set<std::string> foreign;
  const auto &units = graph.sourceUnits();
  const auto entry = std::ranges::find(units, true, &SourceUnit::entry);
  if (entry != units.end())
    for (const SourceUnit &unit : units)
      if (unit.role != entry->role ||
          unit.packageIdentity != entry->packageIdentity)
        foreign.insert(unit.path.string());
  return foreign;
}

std::optional<WrittenSuggestion>
writeSuggestion(const LifetimeSuggestion &suggestion,
                const SourceManager &sources) {
  using Place = LifetimeSuggestion::Edit::Place;
  WrittenSuggestion result;
  std::map<std::string, Written> written;
  for (const LifetimeSuggestion::Declaration &declaration :
       suggestion.declarations) {
    const std::string *text = sources.find(declaration.name.source);
    if (!text)
      return std::nullopt;
    const Written &source =
        written.try_emplace(declaration.name.source, *text).first->second;
    std::vector<WrittenSuggestion::Edit> edits;
    // The lifetimes that stand no longer where they stood.
    std::set<std::string> replaced;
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
      else if (edit.place == Place::Instead) {
        edits.push_back({at.source, at.start, at.end, edit.name});
        replaced.insert(text->substr(at.start, at.end - at.start));
      } else
        lists[source.symbolEnd(at.end)].emplace(edit.index, &edit);
    }
    for (const auto &[end, list] : lists) {
      const bool parameters = list.begin()->second->place == Place::Parameter;
      const std::size_t open = source.from(end);
      const bool has = source.kind(open) == TokenKind::LESS;
      const std::optional<std::size_t> close =
          has ? source.closing(open) : std::nullopt;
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
      const std::string &file = declaration.name.source;
      if (has)
        edits.push_back(
            {file, source.begin(*close), source.begin(*close), ", " + names});
      else
        edits.push_back({file, end, end, "<" + names + ">"});
    }
    std::ranges::sort(edits, {}, &WrittenSuggestion::Edit::start);
    // The head as it will be, on one line. It starts after what comes before
    // it on its own line, such as the class it is in.
    std::size_t start = text->find_last_of("\n{};", declaration.start.start);
    start = start == std::string::npos ? 0 : start + 1;
    const std::size_t end =
        source.headEnd(source.from(source.symbolEnd(declaration.name.end)));
    std::optional<std::string> line =
        source.line(source.from(start), end, edits);
    if (!line)
      return std::nullopt;
    for (const std::string &name : replaced)
      if (const auto use = source.argumentInBody(end, name))
        result.uses.push_back(
            {declaration.name.source, source.line(*use), name});
    result.heads.push_back(
        {declaration.name.source, declaration.name.line, *std::move(line)});
    std::ranges::move(edits, std::back_inserter(result.edits));
  }
  return result;
}

} // namespace lang
