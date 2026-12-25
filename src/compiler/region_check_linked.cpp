// Whether the RFC 0021 check accounts for every body that is linked. The check
// has an analysis of its own, so the two programs are compared by the names
// that stay the same across analyses, and not by instance number.
#include "gti/hir.h"
#include "gti/instance_identities.h"
#include "gti/region_check.h"
#include "gti/semantic_model.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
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

std::string at(const Token &token) {
  return std::string(token.lexeme) + " (" + std::string(token.source.text()) +
         ":" + std::to_string(token.position) + ")";
}

// One of several bodies that share a name. Which is which is not known, only
// how many there are.
std::string numbered(const std::string &name, std::size_t index) {
  return name + " #" + std::to_string(index);
}

class BodyNames {
public:
  BodyNames(const HirProgram &hir, PersistentInstanceIdentities identities)
      : hir(hir), identities(std::move(identities)) {}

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

bool ConstantBodies::Row::sameBody(const Row &other) const {
  return kind == other.kind && source == other.source && types == other.types &&
         values == other.values;
}

std::vector<ConstantBodies::Row>
ConstantBodies::rows(const HirProgram &program) {
  std::vector<Row> found;
  const auto add = [&](MirBodyKind kind, const auto &row, HirClassInstanceId of,
                       std::string name) {
    if (row.bodyOmitted || !row.source || !row.source->body())
      return;
    Row one{kind, row.source, {}, {}, std::move(name)};
    const auto take = [&](const auto &arguments) {
      one.types.insert(one.types.end(), arguments.typeArguments.begin(),
                       arguments.typeArguments.end());
      one.values.insert(one.values.end(), arguments.valueArguments.begin(),
                        arguments.valueArguments.end());
    };
    if (of && of <= program.classInstances().size())
      take(program.classInstances()[of - 1]);
    if constexpr (requires { row.typeArguments; })
      take(row);
    found.push_back(std::move(one));
  };
  for (const auto &row : program.functionInstances())
    if (row.source)
      add(MirBodyKind::Function, row, row.owner.value_or(0),
          at(row.source->name()));
  for (const auto &row : program.constructorInstances())
    if (row.source)
      add(MirBodyKind::Constructor, row, row.owner,
          "constructor " + at(row.source->name()));
  for (const auto &row : program.destructorInstances())
    if (row.source)
      add(MirBodyKind::Destructor, row, row.owner,
          "destructor " + at(row.source->name()));
  // A closure in two instances of a generic function counts as one if its own
  // types are the same. The function around it has a row of its own.
  for (const auto &row : program.lambdaInstances())
    if (row.source)
      found.push_back({MirBodyKind::Lambda,
                       row.source,
                       row.parameterTypes,
                       {},
                       "closure " + at(row.source->bracket())});
  return found;
}

void ConstantBodies::note(const HirProgram &constant,
                          const FunctionDecl *entry) {
  for (Row &row : rows(constant))
    if (row.source != entry &&
        std::ranges::none_of(
            noted, [&](const Row &known) { return known.sameBody(row); }))
      noted.push_back(std::move(row));
}

std::vector<std::string>
ConstantBodies::notIn(const HirProgram &program) const {
  const auto present = rows(program);
  std::vector<std::string> names;
  for (const Row &row : noted)
    if (std::ranges::none_of(present,
                             [&](const Row &one) { return one.sameBody(row); }))
      names.push_back(row.name);
  std::ranges::sort(names);
  return names;
}

void settleRegionBodies(const HirProgram &hir, const MirProgram &mir,
                        const RegionSchemeProvider &schemes,
                        RegionCheckReport &report) {
  const BodyNames names(hir, schemes.instanceIdentities(hir));
  std::set<std::pair<MirBodyKind, std::size_t>> judged;
  for (const RegionBodyReport &body : report.bodies)
    judged.emplace(body.address.kind, body.address.owner);
  for (const MirBodyAddress address : enumerateMirBodyAddresses(mir)) {
    report.names[{address.kind, address.owner}] = {
        names.instance(address),
        names.written(address) ? names.declaration(address) : ""};
    if (judged.contains({address.kind, address.owner}))
      continue;
    const MirBody *body = findMirBody(mir, address);
    (body && !hasCode(*body) && !omitted(hir, address) ? report.settled
                                                       : report.unjudged)
        .push_back(address);
  }
}

std::set<std::string> accountedRegionBodies(const RegionCheckReport *report) {
  std::set<std::string> found;
  if (!report)
    return found;
  // Bodies that share a name are accounted for only together.
  std::map<std::string, std::pair<std::size_t, bool>> shared;
  const auto add = [&](MirBodyAddress address, bool accounted) {
    const auto name = report->names.find({address.kind, address.owner});
    if (name == report->names.end())
      return;
    const auto &[instance, declaration] = name->second;
    if (!instance.empty()) {
      if (accounted)
        found.insert(instance);
    } else if (!declaration.empty()) {
      auto &[count, all] =
          shared.try_emplace(declaration, 0, true).first->second;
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
  const BodyNames names(
      built.hir, persistentInstanceIdentities(built.semantics, built.hir));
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

std::string recordRegionRows(FrontendResult &result,
                             const RegionCheckReport &report, bool part) {
  const BodyNames names(
      result.hir, persistentInstanceIdentities(result.semantics, result.hir));
  // A name that two bodies share says nothing about either.
  std::map<std::string, const RegionBodyReport *> judged;
  for (const RegionBodyReport &body : report.bodies)
    if (const auto name =
            report.names.find({body.address.kind, body.address.owner});
        name != report.names.end() && !name->second.instance.empty())
      if (const auto [known, first] =
              judged.emplace(name->second.instance, &body);
          !first)
        known->second = nullptr;
  static constexpr std::string_view verdicts[] = {"accepted", "rejected",
                                                  "unsupported"};
  std::ostringstream out;
  std::set<std::string> met;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(result.mir)) {
    const std::string name = names.instance(address);
    if (name.empty() || !met.insert(name).second)
      continue;
    // A part has only some of the module's initializers. An edit changes none
    // of them.
    if (part && address.kind == MirBodyKind::Module)
      continue;
    if (omitted(result.hir, address)) {
      const RegionRelations *row = result.mir.regionRelations(address);
      out << "region-check reused: " << names.declaration(address)
          << " row=" << encodeRegionRelations(row ? *row : RegionRelations{})
          << " name=" << name << '\n';
      continue;
    }
    const auto found = judged.find(name);
    if (found == judged.end() || !found->second)
      continue;
    const RegionBodyReport &body = *found->second;
    if (address.kind == MirBodyKind::Function ||
        address.kind == MirBodyKind::Constructor ||
        address.kind == MirBodyKind::Destructor)
      result.mir.recordRegionRelations(address, body.row);
    out << (part ? "region-check part record: " : "region-check record: ")
        << verdicts[static_cast<std::size_t>(body.verdict)] << ' '
        << names.declaration(address)
        << " row=" << encodeRegionRelations(body.row)
        << " constraints=" << body.constraints << " name=" << name << '\n';
  }
  return out.str();
}

std::optional<std::string> settleRegionCheckSetting() {
  const char *const set = std::getenv("GTI_REGION_CHECK");
  if (!set)
    return std::nullopt;
  const std::string_view value = set;
  static constexpr std::string_view words[] = {
      "all", "beside-errors", "past-refusals", "records", "second"};
  const auto known = [&] {
    std::string_view rest = value;
    while (true) {
      const std::size_t comma = rest.find(',');
      if (std::ranges::find(words, rest.substr(0, comma)) == std::end(words))
        return false;
      if (comma == std::string_view::npos)
        return true;
      rest.remove_prefix(comma + 1);
    }
  };
  if (value == "1" || known())
    return std::nullopt;
  if (value.empty() || value == "0" || value == "off") {
    ::unsetenv("GTI_REGION_CHECK");
    return std::nullopt;
  }
  return "unknown value '" + std::string(value) +
         "' of GTI_REGION_CHECK; use 1, or any of all, beside-errors, "
         "past-refusals, records and second with commas between them, or 0 or "
         "off for "
         "no check";
}

void printUncompiledBuildScript(const std::filesystem::path &script) {
  if (regionCheckRequested())
    std::cerr << "region-check NOT JUDGED: this command does not compile the "
                 "build script "
              << script.string() << '\n';
}

} // namespace lang
