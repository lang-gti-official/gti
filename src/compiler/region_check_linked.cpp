// Whether the RFC 0021 check accounts for every body that is linked. The check
// has an analysis of its own, so the two programs are compared by the names
// that stay the same across analyses, and not by instance number.
#include "gti/hir.h"
#include "gti/instance_identities.h"
#include "gti/region_check.h"

#include <algorithm>
#include <sstream>

namespace lang {
namespace {

bool hasCode(const MirBody &body) {
  return std::ranges::any_of(body.blocks, [](const MirBlock &block) {
    return block.terminator.value.has_value() ||
           std::ranges::any_of(block.instructions,
                               [](const auto &one) { return !one.tombstone; });
  });
}

// Whether another object, or another analysis, supplies the body.
bool omitted(const HirProgram &hir, MirBodyAddress address) {
  const auto is = [](const auto *row) { return row && row->bodyOmitted; };
  switch (address.kind) {
  case MirBodyKind::Function:
    return is(hir.findFunctionInstance(address.owner));
  case MirBodyKind::Constructor:
    return is(hir.findConstructorInstance(address.owner));
  case MirBodyKind::Destructor:
    return is(hir.findDestructorInstance(address.owner));
  default:
    return false;
  }
}

class BodyNames {
public:
  explicit BodyNames(const FrontendResult &result)
      : hir(result.hir),
        identities(persistentInstanceIdentities(result.semantics, hir)) {}

  // What the body is written as; several bodies can share it.
  std::string declaration(MirBodyAddress address) const {
    const auto owner = address.owner;
    switch (address.kind) {
    case MirBodyKind::Module:
      return "the module's initializers";
    case MirBodyKind::FieldInitializers:
      return "fields of " + named(classOf(owner));
    case MirBodyKind::StaticFieldInitializers:
      return "static fields of " + named(classOf(owner));
    case MirBodyKind::Function:
      return named(hir.findFunctionInstance(owner));
    case MirBodyKind::Constructor:
      return "constructor " + named(hir.findConstructorInstance(owner));
    case MirBodyKind::Destructor:
      return "destructor " + named(hir.findDestructorInstance(owner));
    case MirBodyKind::Lambda:
      if (const auto *lambda = hir.findLambda(owner); lambda && lambda->source)
        return "closure " + at(lambda->source->bracket());
      return "closure";
    case MirBodyKind::ThreadLocalInitializer:
      for (const auto &storage : hir.threadLocalStorage())
        if (storage.symbol == owner && storage.source)
          return "thread_local " + at(storage.source->name());
      return "thread_local";
    case MirBodyKind::HostedStartup:
      return "startup";
    }
    return "body";
  }

  // The one instance, or empty if its identity is not known.
  std::string instance(MirBodyAddress address) const {
    const auto pick = [&](const std::vector<std::string> &rows) {
      return address.owner && address.owner <= rows.size() &&
                     !rows[address.owner - 1].empty()
                 ? std::to_string(static_cast<int>(address.kind)) + ":" +
                       rows[address.owner - 1]
                 : std::string();
    };
    switch (address.kind) {
    case MirBodyKind::Module:
    case MirBodyKind::ThreadLocalInitializer:
      return declaration(address); // There is one.
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
      return pick(identities.classes);
    case MirBodyKind::Function:
      return pick(identities.functions);
    case MirBodyKind::Constructor:
      return pick(identities.constructors);
    case MirBodyKind::Destructor:
      return pick(identities.destructors);
    case MirBodyKind::Lambda:
      return pick(identities.lambdas);
    case MirBodyKind::HostedStartup:
      break;
    }
    return {};
  }

private:
  const HirProgram &hir;
  PersistentInstanceIdentities identities;

  const HirClassInstance *classOf(std::size_t id) const {
    const auto &rows = hir.classInstances();
    return id && id <= rows.size() ? &rows[id - 1] : nullptr;
  }
  static std::string at(const Token &token) {
    return std::string(token.lexeme) + " (" + std::string(token.source.text()) +
           ":" + std::to_string(token.position) + ")";
  }
  template <class Row> static std::string named(const Row *row) {
    if constexpr (requires { row->source->name(); }) {
      if (row && row->source)
        return at(row->source->name());
    } else {
      if (row && row->declaration)
        return at(row->declaration->name());
    }
    return "a generated member";
  }
};

} // namespace

std::vector<MirBodyAddress> settledRegionBodies(const HirProgram &hir,
                                                const MirProgram &mir) {
  std::vector<MirBodyAddress> result;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(mir)) {
    const MirBody *body = findMirBody(mir, address);
    const RegionRelations *row = mir.regionRelations(address);
    if (omitted(hir, address) ? row && row->determined
                              : body && !hasCode(*body))
      result.push_back(address);
  }
  return result;
}

std::set<std::string> accountedRegionBodies(const FrontendResult &result,
                                            const RegionCheckReport *report) {
  std::set<std::string> found;
  if (!report || !result.hirValid)
    return found;
  const BodyNames names(result);
  const auto add = [&](MirBodyAddress address) {
    if (auto one = names.instance(address); !one.empty())
      found.insert(std::move(one));
    found.insert(names.declaration(address));
  };
  for (const RegionBodyReport &body : report->bodies)
    add(body.address);
  for (const MirBodyAddress address : report->settled)
    add(address);
  return found;
}

std::string formatLinkedBodies(const FrontendResult &built,
                               const std::set<std::string> &accounted) {
  const BodyNames names(built);
  std::size_t bodies = 0, byDeclaration = 0;
  std::vector<std::string> missing;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(built.mir)) {
    const MirBody *body = findMirBody(built.mir, address);
    // The compiler writes the startup, which only calls `main`.
    if (address.kind == MirBodyKind::HostedStartup || !body ||
        (!hasCode(*body) && !omitted(built.hir, address)))
      continue;
    ++bodies;
    std::string name = names.instance(address);
    if (name.empty()) {
      ++byDeclaration;
      name = names.declaration(address);
    }
    if (!accounted.contains(name))
      missing.push_back(names.declaration(address));
  }
  std::ostringstream out;
  out << "region-check linked: bodies=" << bodies
      << " by-declaration=" << byDeclaration
      << " unaccounted=" << missing.size() << '\n';
  for (const std::string &name : missing)
    out << "region-check NOT JUDGED: " << name << '\n';
  return out.str();
}

} // namespace lang
