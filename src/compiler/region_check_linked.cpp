// Whether the RFC 0021 check accounts for every body that is linked. The check
// has an analysis of its own, so the two programs are compared by the names
// that stay the same across analyses, and not by instance number.
#include "gti/hir.h"
#include "gti/instance_identities.h"
#include "gti/region_check.h"
#include "gti/semantic_model.h"

#include <algorithm>
#include <map>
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

// One of several bodies that share a name. Which is which is not known, only
// how many there are.
std::string numbered(const std::string &name, std::size_t index) {
  return name + " #" + std::to_string(index);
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

  // Whether the source has the body. The compiler's own members do not, and
  // nothing tells one of them from another.
  bool written(MirBodyAddress address) const {
    return !declaration(address).ends_with(generated);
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
  static constexpr std::string_view generated = "a generated member";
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
    return std::string(generated);
  }
};

} // namespace

void settleRegionBodies(const HirProgram &hir, const MirProgram &mir,
                        RegionCheckReport &report) {
  std::set<std::pair<MirBodyKind, std::size_t>> judged;
  for (const RegionBodyReport &body : report.bodies)
    judged.emplace(body.address.kind, body.address.owner);
  for (const MirBodyAddress address : enumerateMirBodyAddresses(mir)) {
    if (judged.contains({address.kind, address.owner}))
      continue;
    const MirBody *body = findMirBody(mir, address);
    (body && !hasCode(*body) && !omitted(hir, address) ? report.settled
                                                       : report.unjudged)
        .push_back(address);
  }
}

namespace {

// Where a body is written, or nothing if that is not known.
std::optional<SourceSpan> extentOf(const HirProgram &hir,
                                   MirBodyAddress address) {
  const auto of = [](const auto *row) {
    return row && row->source ? row->source->extent() : std::nullopt;
  };
  switch (address.kind) {
  case MirBodyKind::Function:
    return of(hir.findFunctionInstance(address.owner));
  case MirBodyKind::Constructor:
    return of(hir.findConstructorInstance(address.owner));
  case MirBodyKind::Destructor:
    return of(hir.findDestructorInstance(address.owner));
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    return address.owner && address.owner <= hir.classInstances().size()
               ? of(&hir.classInstances()[address.owner - 1])
               : std::nullopt;
  default:
    return std::nullopt;
  }
}

} // namespace

// An error is matched to a body by where it points. That misses code from a
// macro: `int uses() { return clash!(4); }` holds the expanded statements, but
// a borrow error in them points into the definition of `clash` and names no
// invocation, so an accepted `uses` would stay accepted. Lowering knows which
// body it stops in; its own mark has to replace this rule.
void discountRefusedBodies(const FrontendResult &result,
                           RegionCheckReport &report) {
  std::vector<const SourceSpan *> places;
  bool unplaced = false;
  for (const Diagnostic &diagnostic : result.diagnostics) {
    if (diagnostic.severity != DiagnosticSeverity::Error)
      continue;
    unplaced |= diagnostic.primary.source.empty();
    places.push_back(&diagnostic.primary);
    for (const RelatedDiagnostic &related : diagnostic.related)
      places.push_back(&related.span);
  }
  if (places.empty())
    return;
  for (RegionBodyReport &body : report.bodies) {
    if (body.verdict != RegionVerdict::Accepted)
      continue;
    const auto extent = extentOf(result.hir, body.address);
    const auto inside = [&](const SourceSpan *place) {
      return place->source == extent->source && place->start < extent->end &&
             place->end > extent->start;
    };
    if (unplaced || !extent || std::ranges::any_of(places, inside)) {
      body.verdict = RegionVerdict::Unsupported;
      ++body.unsupported[extent && !unplaced
                             ? "today's checker reported an error in the body"
                             : "today's checker reported an error that may be "
                               "in the body"];
    }
  }
}

std::set<std::string> accountedRegionBodies(const FrontendResult &result,
                                            const RegionCheckReport *report) {
  std::set<std::string> found;
  if (!report || !result.hirValid)
    return found;
  const BodyNames names(result);
  // Bodies that share a name are accounted for only together.
  std::map<std::string, std::pair<std::size_t, bool>> shared;
  const auto add = [&](MirBodyAddress address, bool accounted) {
    if (auto one = names.instance(address); !one.empty()) {
      if (accounted)
        found.insert(std::move(one));
    } else if (names.written(address)) {
      auto &[count, all] =
          shared.try_emplace(names.declaration(address), 0, true).first->second;
      ++count;
      all = all && accounted;
    }
  };
  for (const RegionBodyReport &body : report->bodies)
    add(body.address, true);
  for (const MirBodyAddress address : report->settled)
    add(address, true);
  for (const MirBodyAddress address : report->unjudged)
    add(address, false);
  for (const auto &[name, bodies] : shared)
    for (std::size_t i = 1; bodies.second && i <= bodies.first; ++i)
      found.insert(numbered(name, i));
  return found;
}

std::string formatLinkedBodies(const FrontendResult &built,
                               const std::set<std::string> &accounted) {
  const BodyNames names(built);
  std::size_t bodies = 0, byDeclaration = 0;
  std::vector<std::string> missing;
  std::map<std::string, std::size_t> shared;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(built.mir)) {
    const MirBody *body = findMirBody(built.mir, address);
    // The compiler writes the startup, which only calls `main`.
    if (address.kind == MirBodyKind::HostedStartup || !body ||
        (!hasCode(*body) && !omitted(built.hir, address)))
      continue;
    ++bodies;
    std::string name = names.instance(address);
    if (name.empty() && names.written(address)) {
      ++byDeclaration;
      name = names.declaration(address);
      name = numbered(name, ++shared[name]);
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
