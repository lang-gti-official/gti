#include "region_choice.h"

#include "gti/ast.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <span>

namespace gti_test {

namespace {

using lang::RegionScheme;
using lang::RegionType;
using lang::SchemeOutlives;
using lang::SchemeOwner;
using lang::SchemeRegion;
using lang::SchemeRegionKind;
using lang::SemanticType;
using lang::TypeRef;

using Names = std::vector<std::string>;

void visit(const RegionType &type,
           const std::function<void(const RegionType &)> &use) {
  use(type);
  for (const RegionType &argument : type.arguments)
    visit(argument, use);
}

std::set<SchemeRegion> bindersOf(const RegionType &type) {
  std::set<SchemeRegion> bound;
  visit(type, [&](const RegionType &part) {
    const auto &regions = part.binder.printable().regions;
    bound.insert(regions.begin(), regions.end());
  });
  return bound;
}

// The lifetimes a type writes, outermost first and a signature's result before
// its parameters, as a scheme lists its places.
void writtenNames(const TypeRef &type, Names &names) {
  if (type.referenceLifetime)
    names.push_back(type.referenceLifetime->name.lexeme);
  for (const TypeRef &lifetime : type.lifetimeArguments)
    names.push_back(lifetime.name.last().lexeme);
  if (type.isFunctionSignature() && !type.arguments.empty()) {
    writtenNames(type.arguments.back(), names);
    for (std::size_t index = 0; index + 1 < type.arguments.size(); ++index)
      writtenNames(type.arguments[index], names);
    return;
  }
  if (type.qualifiedOwner)
    writtenNames(*type.qualifiedOwner, names);
  for (const TypeRef &argument : type.arguments)
    writtenNames(argument, names);
}

class Judge {
public:
  Judge(const RegionScheme &scheme, lang::RegionSchemeProvider &schemes,
        const lang::SemanticModel &model)
      : scheme(scheme), schemes(schemes), model(model) {}

  std::vector<std::string> run() {
    switch (scheme.owner.kind) {
    case SchemeOwner::Kind::Function:
      function();
      break;
    case SchemeOwner::Kind::Constructor:
      constructor();
      break;
    case SchemeOwner::Kind::Class:
      nominal();
      classMembers();
      break;
    case SchemeOwner::Kind::Enum:
      nominal();
      payloads();
      break;
    case SchemeOwner::Kind::Destructor:
      receiverIsOwner();
      break;
    case SchemeOwner::Kind::Lambda:
      lambda();
      break;
    case SchemeOwner::Kind::Variable:
      visit(*scheme.variable, [&](const RegionType &part) {
        for (const SchemeRegion region : part.regions)
          if (region != lang::staticSchemeRegion &&
              scheme.regions[region].kind != SchemeRegionKind::Bound)
            fail("a variable has a lifetime other than static");
      });
      break;
    }
    return std::move(problems);
  }

private:
  void fail(std::string problem) { problems.push_back(std::move(problem)); }

  // Every lifetime that `type` writes is the one of that name, in its place.
  void written(const TypeRef &type, const RegionType &described,
               const std::string &what) {
    // A member alias can use any part of what its owner names.
    Names expected;
    if (!type.qualifiedOwner)
      writtenNames(type, expected);
    std::erase(expected, "_");
    if (expected.empty())
      return;
    ++regionChoiceCounts().written;
    Names found;
    visit(described, [&](const RegionType &part) {
      // An exact specialization repeats the lifetimes of its arguments.
      std::span<const SchemeRegion> regions = part.regions;
      if (part.erased.kind == SemanticType::Class && !part.arguments.empty())
        if (const auto *info = model.findClassType(part.erased.classId);
            info->declaration != nullptr && info->genericParameters.empty())
          regions = regions.first(std::min(
              regions.size(), info->declaration->lifetimeParameters().size()));
      for (const SchemeRegion region : regions)
        if (const std::string &name = scheme.regions[region].name;
            !name.empty())
          found.push_back(name);
      // `T<a>`: what the parameter holds outlives `a`.
      if (part.erased.genericParameterId != 0 && part.regions.empty())
        for (const SchemeOutlives &bound : scheme.declared)
          if (bound.longer ==
              SchemeOutlives::Term(part.erased.genericParameterId))
            if (const std::string &name = scheme.regions[bound.shorter].name;
                std::ranges::find(expected, name) != expected.end())
              found.push_back(name);
    });
    // An unwritten lifetime can be one of these too.
    for (const char *name : {"static", "this"})
      if (std::ranges::find(expected, name) == expected.end())
        std::erase(found, name);
    // `T<a>` gives one lifetime to every slot of `T`.
    const auto once = [&](Names names) {
      if (aliased(type, described))
        std::ranges::sort(names);
      names.erase(std::unique(names.begin(), names.end()), names.end());
      return names;
    };
    if (found.size() >= expected.size() && once(found) == once(expected))
      return;
    const auto list = [](const Names &names) {
      std::string text;
      for (const std::string &name : names)
        text += (text.empty() ? "" : " ") + name;
      return text;
    };
    fail(what + " writes [" + list(expected) + "] but has [" + list(found) +
         "]");
  }

  // An alias can put its lifetimes in another order.
  bool aliased(const TypeRef &type, const RegionType &described) const {
    const RegionType *object = &described;
    while (object->erased.kind == SemanticType::Reference ||
           object->erased.kind == SemanticType::RawPointer ||
           object->erased.kind == SemanticType::Array)
      object = &object->arguments.front();
    if (type.lifetimeArguments.size() < 2 ||
        object->erased.kind != SemanticType::Class)
      return false;
    const std::string &name =
        model.findClassType(object->erased.classId)->qualifiedName;
    const std::string &written = type.name.last().lexeme;
    return name != written && !name.ends_with("::" + written);
  }

  // Visits what a program writes: a default argument repeats an earlier one,
  // and a closure's signature repeats what the closure captures.
  void visitWritten(const RegionType &type,
                    const std::function<void(const RegionType &)> &use) const {
    use(type);
    const std::vector<lang::GenericParameter> *parameters = nullptr;
    if (type.erased.kind == SemanticType::Class) {
      if (const auto *info = model.findClassType(type.erased.classId);
          info != nullptr && info->declaration != nullptr)
        parameters = &info->declaration->genericParameters();
    } else if (type.erased.kind == SemanticType::Enum) {
      if (const auto *info = model.findEnumType(type.erased.enumId);
          info != nullptr && info->declaration != nullptr)
        parameters = &info->declaration->genericParameters();
    }
    std::size_t count = type.arguments.size();
    if (type.erased.lambdaId != 0)
      if (const auto *lambda = model.findLambda(type.erased.lambdaId))
        count = std::min(count, lambda->captures.size());
    for (std::size_t index = 0; index < count; ++index)
      if (parameters == nullptr || index >= parameters->size() ||
          !(*parameters)[index].defaultType)
        visitWritten(type.arguments[index], use);
  }

  // Two places that write no lifetime have different ones.
  void unwritten(const std::vector<const RegionType *> &types,
                 const std::set<SchemeRegion> &known, const std::string &what) {
    std::map<SchemeRegion, std::size_t> uses;
    for (const RegionType *type : types)
      visitWritten(*type, [&](const RegionType &part) {
        for (const SchemeRegion region : part.regions)
          if (scheme.regions[region].kind == SchemeRegionKind::Elided &&
              !known.contains(region))
            ++uses[region];
      });
    for (const auto &[region, count] : uses) {
      ++regionChoiceCounts().unwritten;
      if (count != 1)
        fail(what + " share the unwritten lifetime " + std::to_string(region));
    }
  }

  std::set<SchemeRegion> ownerRegions() const {
    std::set<SchemeRegion> regions;
    if (scheme.receiver)
      visit(*scheme.receiver, [&](const RegionType &part) {
        regions.insert(part.regions.begin(), part.regions.end());
      });
    return regions;
  }

  // A member's object is its class with the class's own lifetimes, in order.
  void receiverIsOwner() {
    const RegionType *self = &*scheme.receiver;
    if (self->erased.kind == SemanticType::Reference) {
      if (scheme.regions[self->regions.front()].name != "this")
        fail("the receiver's borrow is not its own");
      self = &self->arguments.front();
    }
    const RegionScheme &owner =
        schemes.regionScheme({SchemeOwner::Kind::Class, self->erased.classId});
    if (owner.incomplete || !owner.receiver)
      return;
    ++regionChoiceCounts().members;
    if (!(*owner.receiver == *self))
      fail("the receiver is not the class's own type");
    for (const SchemeRegion region : owner.receiver->regions)
      if (region >= scheme.regions.size() ||
          scheme.regions[region].name != owner.regions[region].name)
        fail("a member numbers its class's lifetimes differently");
  }

  // Does what `parameter` holds reach a place with `region`?
  bool supplies(const RegionType &parameter, SchemeRegion region) const {
    if (region == lang::staticSchemeRegion)
      return false;
    std::set<SchemeRegion> regions;
    std::set<lang::GenericParameterId> parameters;
    visit(parameter, [&](const RegionType &part) {
      regions.insert(part.regions.begin(), part.regions.end());
      if (part.erased.genericParameterId != 0)
        parameters.insert(part.erased.genericParameterId);
    });
    std::set<SchemeRegion> reached;
    const std::function<bool(SchemeRegion)> from = [&](SchemeRegion shorter) {
      if (regions.contains(shorter))
        return true;
      if (!reached.insert(shorter).second)
        return false;
      return std::ranges::any_of(
          scheme.declared, [&](const SchemeOutlives &bound) {
            if (bound.shorter != shorter)
              return false;
            if (const auto *longer = std::get_if<SchemeRegion>(&bound.longer))
              return from(*longer);
            return parameters.contains(
                std::get<lang::GenericParameterId>(bound.longer));
          });
    };
    return from(region);
  }

  void function() {
    const lang::FunctionInfo *info = model.findFunction(scheme.owner.id);
    if (info == nullptr || info->declaration == nullptr || !scheme.result)
      return;
    if (scheme.receiver)
      receiverIsOwner();
    const auto &syntax = info->declaration->parameters();
    std::vector<const RegionType *> types;
    for (std::size_t index = 0; index < syntax.size(); ++index) {
      written(syntax[index].type, scheme.parameters[index],
              "parameter " + std::to_string(index + 1));
      types.push_back(&scheme.parameters[index]);
    }
    unwritten(types, {}, "its parameters");
    if (info->declaration->returnType().name.last().kind ==
        lang::TokenKind::AUTO)
      return;
    const RegionType &result =
        info->isAsync ? scheme.result->arguments.front() : *scheme.result;
    written(info->declaration->returnType(), result, "the result");
    // What a call of an `async` function borrows, its task holds.
    resultOrigin(*info, info->isAsync ? *scheme.result : result);
  }

  // Today's checker says which input a returned borrow comes from, without
  // schemes. The result's own lifetime has to be one that input supplies.
  void resultOrigin(const lang::FunctionInfo &info, const RegionType &result) {
    if (result.regions.empty() ||
        (result.erased.kind != SemanticType::Reference &&
         result.erased.kind != SemanticType::StringView && !info.isAsync))
      return;
    const SchemeRegion region = result.regions.front();
    if (info.returnBorrowOrigin == lang::BorrowOriginKind::Receiver &&
        scheme.receiver) {
      ++regionChoiceCounts().results;
      if (!supplies(*scheme.receiver, region))
        fail("the result borrows the receiver but has another lifetime");
    } else if (info.returnBorrowOrigin == lang::BorrowOriginKind::Argument) {
      // For text, today's checker follows the body to the parameter. A scheme
      // is only the signature: an unwritten result borrows the receiver.
      if (scheme.receiver && result.erased.kind == SemanticType::StringView &&
          info.declaration->returnType().lifetimeArguments.empty() &&
          scheme.receiver->erased.kind == SemanticType::Reference &&
          region == scheme.receiver->regions.front()) {
        ++regionChoiceCounts().textFromReceiver;
        return;
      }
      std::vector<std::size_t> origins = info.returnBorrowParameters;
      if (origins.empty())
        origins.push_back(info.returnBorrowParameter);
      ++regionChoiceCounts().results;
      for (const std::size_t origin : origins)
        if (origin < scheme.parameters.size() &&
            !supplies(scheme.parameters[origin], region))
          fail("the result borrows parameter " + std::to_string(origin + 1) +
               " but has another lifetime");
    }
  }

  void constructor() {
    receiverIsOwner();
    std::vector<const RegionType *> types;
    for (const RegionType &parameter : scheme.parameters)
      types.push_back(&parameter);
    unwritten(types, ownerRegions(), "its parameters");
    const lang::ClassTypeInfo *owner =
        model.findClassType(scheme.receiver->erased.classId);
    if (owner == nullptr || owner->declaration == nullptr)
      return;
    for (const auto &member : owner->declaration->members()) {
      const auto *syntax = lang::stmtAs<lang::ConstructorDecl>(member.get());
      if (syntax == nullptr)
        continue;
      const lang::ConstructorInfo *info = model.findConstructor(*syntax);
      if (info == nullptr || info->id != scheme.owner.id ||
          syntax->parameters().size() != scheme.parameters.size())
        continue;
      for (std::size_t index = 0; index < scheme.parameters.size(); ++index)
        written(syntax->parameters()[index].type, scheme.parameters[index],
                "parameter " + std::to_string(index + 1));
    }
  }

  // Members use only lifetimes that the type shows. One that is missing there
  // would be a borrow nobody sees.
  void shown(const RegionType &member, const RegionType &self,
             const std::string &what) {
    std::set<SchemeRegion> visible = bindersOf(member);
    visible.insert(lang::staticSchemeRegion);
    visible.merge(bindersOf(self));
    visit(self, [&](const RegionType &part) {
      visible.insert(part.regions.begin(), part.regions.end());
    });
    visit(member, [&](const RegionType &part) {
      for (const SchemeRegion region : part.regions)
        if (!visible.contains(region))
          fail(what + " has a lifetime its type does not show");
    });
  }

  void nominal() {
    const auto lifetimes = scheme.owner.kind == SchemeOwner::Kind::Class
                               ? model.findClassType(scheme.owner.id)
                                     ->declaration->lifetimeParameters()
                               : model.findEnumType(scheme.owner.id)
                                     ->declaration->lifetimeParameters();
    for (std::size_t index = 0; index < lifetimes.size(); ++index)
      if (index >= scheme.receiver->regions.size() ||
          scheme.regions[scheme.receiver->regions[index]].name !=
              lifetimes[index].name.lexeme)
        fail("its own lifetimes are out of order");
    std::set<SchemeRegion> used;
    std::vector<const RegionType *> types;
    for (const lang::SchemeMember &member : scheme.members) {
      ++regionChoiceCounts().members;
      shown(member.type, *scheme.receiver, "a member");
      visit(member.type, [&](const RegionType &part) {
        used.insert(part.regions.begin(), part.regions.end());
      });
      // A recursive member repeats its type's lifetimes.
      if (!reaches(member.type.erased))
        types.push_back(&member.type);
    }
    std::set<SchemeRegion> patterns;
    for (const RegionType &argument : scheme.receiver->arguments)
      visit(argument, [&](const RegionType &part) {
        patterns.insert(part.regions.begin(), part.regions.end());
      });
    unwritten(types, patterns, "its members");
    for (const SchemeRegion region : scheme.receiver->regions)
      if (scheme.regions[region].kind == SchemeRegionKind::Elided &&
          !used.contains(region) && !patterns.contains(region))
        fail("it shows an unwritten lifetime that no member has");
  }

  // Whether a value of `type` can contain this declaration again.
  bool reaches(const SemanticType &type) const {
    const bool isClass = scheme.owner.kind == SchemeOwner::Kind::Class;
    std::set<std::pair<bool, std::size_t>> seen;
    const std::function<bool(const SemanticType &)> find =
        [&](const SemanticType &part) {
          const bool ofClass = part.kind == SemanticType::Class;
          if (ofClass || part.kind == SemanticType::Enum) {
            const std::size_t id = ofClass ? part.classId : part.enumId;
            if (ofClass == isClass && id == scheme.owner.id)
              return true;
            if (seen.emplace(ofClass, id).second) {
              if (const auto *info =
                      ofClass ? model.findClassType(id) : nullptr) {
                for (const auto &field : info->fields)
                  if (find(field.type))
                    return true;
                for (const auto &base : info->bases)
                  if (find(base.type))
                    return true;
              }
              if (const auto *info = ofClass ? nullptr : model.findEnumType(id))
                for (const auto &variant : info->enumerators)
                  if (std::ranges::any_of(variant.payloadTypes, find))
                    return true;
            }
          }
          return std::ranges::any_of(part.arguments, find);
        };
    return find(type);
  }

  void classMembers() {
    const auto *info = model.findClassType(scheme.owner.id);
    std::size_t next = 0;
    for (const lang::SchemeMember &member : scheme.members) {
      if (member.kind == lang::SchemeMember::Kind::Base) {
        written(info->bases[member.selection].syntax->type, member.type,
                "base " + std::to_string(member.selection + 1));
        continue;
      }
      const lang::VariableDecl &field = *info->fields[next++].declaration;
      written(field.type(), member.type, "field '" + field.name().lexeme + "'");
    }
  }

  void payloads() {
    const auto *info = model.findEnumType(scheme.owner.id);
    for (const lang::SchemeMember &member : scheme.members)
      for (const lang::EnumeratorInfo &variant : info->enumerators)
        if (variant.variantIndex == member.selection)
          written(variant.declaration->payload[member.element].type,
                  member.type,
                  "a payload of '" + variant.declaration->name.lexeme + "'");
  }

  void lambda() {
    // Everything a capture borrows shows in the closure's type.
    const RegionType *self = &*scheme.receiver;
    if (self->erased.kind == SemanticType::Reference)
      self = &self->arguments.front();
    std::vector<const RegionType *> captures;
    for (const lang::SchemeMember &member : scheme.members) {
      ++regionChoiceCounts().members;
      shown(member.type, *self, "a capture");
      captures.push_back(&member.type);
    }
    unwritten(captures, {}, "its captures");
    const lang::LambdaInfo *info = model.findLambda(scheme.owner.id);
    if (info == nullptr || info->declaration == nullptr)
      return;
    const auto &syntax = info->declaration->parameters();
    std::vector<const RegionType *> types;
    for (std::size_t index = 0;
         index < syntax.size() && index < scheme.parameters.size(); ++index) {
      types.push_back(&scheme.parameters[index]);
      if (syntax[index].type.name.last().kind != lang::TokenKind::AUTO)
        written(syntax[index].type, scheme.parameters[index],
                "parameter " + std::to_string(index + 1));
    }
    unwritten(types, {}, "its parameters");
  }

  const RegionScheme &scheme;
  lang::RegionSchemeProvider &schemes;
  const lang::SemanticModel &model;
  std::vector<std::string> problems;
};

} // namespace

RegionChoiceCounts &regionChoiceCounts() {
  static RegionChoiceCounts counts;
  return counts;
}

std::vector<std::string> judgeRegionChoice(const RegionScheme &scheme,
                                           lang::RegionSchemeProvider &schemes,
                                           const lang::SemanticModel &model) {
  if (scheme.incomplete)
    return {};
  return Judge(scheme, schemes, model).run();
}

std::vector<std::string>
judgeSubstitution(const RegionType &type,
                  const lang::RegionSubstitution &substitution,
                  const RegionType &result) {
  std::vector<std::string> problems;
  const std::function<void(const RegionType &, const RegionType &)> compare =
      [&](const RegionType &open, const RegionType &closed) {
        const auto kind = open.erased.kind;
        if (open.packExpansion || kind == SemanticType::TypePack)
          return;
        if (kind == SemanticType::TypeParameter) {
          const auto bound =
              substitution.types.find(open.erased.genericParameterId);
          if (bound == substitution.types.end())
            return;
          ++regionChoiceCounts().substituted;
          if (bound->second.regions != closed.regions ||
              bound->second.arguments != closed.arguments)
            problems.push_back("a use of a type parameter has other lifetimes "
                               "than its argument");
          return;
        }
        // Another definition or a computed type has other places.
        if (closed.erased.kind != kind ||
            closed.erased.classId != open.erased.classId ||
            closed.regions.size() != open.regions.size())
          return;
        for (std::size_t index = 0; index < open.regions.size(); ++index) {
          const auto bound = substitution.regions.find(open.regions[index]);
          ++regionChoiceCounts().substituted;
          if (closed.regions[index] != (bound == substitution.regions.end()
                                            ? open.regions[index]
                                            : bound->second))
            problems.push_back("a place has another lifetime than the one "
                               "given for it");
        }
        if (open.arguments.size() != closed.arguments.size())
          return;
        for (std::size_t index = 0; index < open.arguments.size(); ++index)
          compare(open.arguments[index], closed.arguments[index]);
      };
  compare(type, result);
  return problems;
}

} // namespace gti_test
