#include "doc_site_model.h"

#include <algorithm>
#include <array>
#include <set>
#include <tuple>
#include <utility>

namespace lang::driver {
namespace {

using Declaration = DocumentationDeclaration;
using Kind = DocumentationKind;

std::string_view unitPackage(std::string_view unit) {
  return unit.substr(0, unit.find('/'));
}

std::string_view unitPath(std::string_view unit) {
  const auto slash = unit.find('/');
  return slash == std::string_view::npos ? unit : unit.substr(slash + 1);
}

std::string_view parentName(std::string_view name) {
  const auto separator = name.rfind("::");
  return separator == std::string_view::npos ? std::string_view()
                                             : name.substr(0, separator);
}

// `operator` symbols never contain "::", but a conversion target may.
std::string_view enclosingName(const Declaration &declaration) {
  const std::string_view qualified = declaration.qualifiedName;
  const std::string_view name = declaration.name;
  if (qualified == name)
    return {};
  if (qualified.size() > name.size() + 2 && qualified.ends_with(name) &&
      qualified.substr(0, qualified.size() - name.size()).ends_with("::"))
    return qualified.substr(0, qualified.size() - name.size() - 2);
  return parentName(qualified);
}

std::string_view lastName(const Declaration &declaration) {
  const std::string_view enclosing = enclosingName(declaration);
  return enclosing.empty() ? std::string_view(declaration.qualifiedName)
                           : std::string_view(declaration.qualifiedName)
                                 .substr(enclosing.size() + 2);
}

bool isMemberKind(Kind kind) {
  return kind == Kind::Enumerator || kind == Kind::Constructor ||
         kind == Kind::Destructor || kind == Kind::Method ||
         kind == Kind::Field || kind == Kind::Operator ||
         kind == Kind::Function || kind == Kind::GlobalVariable;
}

bool isOverloadable(Kind kind) {
  return kind == Kind::Function || kind == Kind::Operator ||
         kind == Kind::Macro || kind == Kind::Method;
}

bool authoredBefore(const Declaration *left, const Declaration *right) {
  return std::tie(left->source.unit, left->source.start, left->key) <
         std::tie(right->source.unit, right->source.start, right->key);
}

std::string operatorWord(std::string_view name) {
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 40>
      words{{{"==", "eq"},         {"!=", "ne"},         {"<=>", "cmp"},
             {"<", "lt"},          {">", "gt"},          {"<=", "le"},
             {">=", "ge"},         {"+", "plus"},        {"-", "minus"},
             {"*", "star"},        {"/", "slash"},       {"%", "percent"},
             {"()", "call"},       {"[]", "index"},      {"=", "assign"},
             {"!", "not"},         {"&&", "and"},        {"||", "or"},
             {"->", "arrow"},      {"<<", "shl"},        {">>", "shr"},
             {"&", "amp"},         {"|", "pipe"},        {"^", "caret"},
             {"~", "tilde"},       {"++", "inc"},        {"--", "dec"},
             {"+=", "plus-eq"},    {"-=", "minus-eq"},   {"*=", "star-eq"},
             {"/=", "slash-eq"},   {"%=", "percent-eq"}, {"&=", "amp-eq"},
             {"|=", "pipe-eq"},    {"^=", "caret-eq"},   {"<<=", "shl-eq"},
             {">>=", "shr-eq"},    {",", "comma"},       {"->*", "arrow-star"},
             {"co_await", "await"}}};
  std::string_view symbol = name.substr(8);
  while (!symbol.empty() && symbol.front() == ' ')
    symbol.remove_prefix(1);
  for (const auto &[spelling, word] : words)
    if (symbol == spelling)
      return "operator-" + std::string(word);
  return "operator-" + std::string(symbol);
}

// Readable file and anchor spelling of a possibly nested name.
std::string addressName(const DocItem &item) {
  std::string result;
  const std::string_view name = item.localName;
  for (std::size_t i = 0; i < name.size(); ++i) {
    if (name.substr(i).starts_with("::")) {
      result += '.';
      ++i;
    } else {
      result += name[i];
    }
  }
  return result;
}

std::string memberAnchor(const Declaration &declaration) {
  std::string name = declaration.name;
  if (declaration.kind == Kind::Operator && name.starts_with("operator"))
    name = operatorWord(name);
  else if (declaration.kind == Kind::Destructor)
    name = name.substr(name.starts_with('~') ? 1 : 0);
  std::string kind(documentationKindName(declaration.kind));
  return kind + "." + encodeSiteName(name);
}

std::string_view pagePrefix(const Declaration &declaration) {
  switch (declaration.kind) {
  case Kind::Function:
    return "fn.";
  case Kind::TypeAlias:
    return "type.";
  case Kind::NamespaceAlias:
    return "alias.";
  case Kind::GlobalVariable:
    return docKindName(declaration) == "constant" ? "constant." : "variable.";
  case Kind::Namespace:
  case Kind::Concept:
  case Kind::Class:
  case Kind::Struct:
  case Kind::Interface:
  case Kind::Union:
  case Kind::Enum:
  case Kind::Enumerator:
  case Kind::Constructor:
  case Kind::Destructor:
  case Kind::Method:
  case Kind::Operator:
  case Kind::Field:
  case Kind::Macro:
    break;
  }
  return {};
}

DocLinkKind linkKind(Kind kind) {
  switch (kind) {
  case Kind::Namespace:
  case Kind::NamespaceAlias:
    return DocLinkKind::Namespace;
  case Kind::Concept:
    return DocLinkKind::Concept;
  case Kind::TypeAlias:
  case Kind::Class:
  case Kind::Struct:
  case Kind::Interface:
  case Kind::Union:
  case Kind::Enum:
    return DocLinkKind::Type;
  case Kind::Constructor:
  case Kind::Destructor:
  case Kind::Function:
  case Kind::Method:
  case Kind::Operator:
    return DocLinkKind::Function;
  case Kind::Enumerator:
  case Kind::Field:
  case Kind::GlobalVariable:
    return DocLinkKind::Field;
  case Kind::Macro:
    return DocLinkKind::Macro;
  }
  return DocLinkKind::Any;
}

std::string_view disambiguator(DocLinkKind kind) {
  switch (kind) {
  case DocLinkKind::Type:
    return "type";
  case DocLinkKind::Function:
    return "fn";
  case DocLinkKind::Field:
    return "value";
  case DocLinkKind::Macro:
    return "macro";
  case DocLinkKind::Namespace:
    return "namespace";
  case DocLinkKind::Module:
    return "module";
  case DocLinkKind::Concept:
    return "concept";
  case DocLinkKind::Any:
    break;
  }
  return {};
}

// Parameters and qualifiers after the name, to match an override to its base.
std::string_view callShape(const Declaration &declaration) {
  if (!declaration.signature)
    return {};
  const std::string_view signature = *declaration.signature;
  const auto name = signature.find(declaration.name + "(");
  if (name == std::string_view::npos)
    return {};
  std::string_view shape = signature.substr(name + declaration.name.size());
  for (const std::string_view suffix : {" override", " = 0", " final"})
    if (const auto at = shape.rfind(suffix); at != std::string_view::npos)
      shape = shape.substr(0, at);
  return shape;
}

} // namespace

bool isDocType(DocumentationKind kind) {
  return kind == Kind::Class || kind == Kind::Struct ||
         kind == Kind::Interface || kind == Kind::Union || kind == Kind::Enum;
}

std::string_view docKindName(const DocumentationDeclaration &declaration) {
  switch (declaration.kind) {
  case Kind::GlobalVariable: {
    const bool constant = declaration.package ? declaration.package->constant
                                              : !declaration.mutableBinding;
    return constant ? "constant" : "variable";
  }
  case Kind::TypeAlias:
    return "type alias";
  case Kind::NamespaceAlias:
    return "namespace alias";
  default:
    return documentationKindName(declaration.kind);
  }
}

DocSiteModel::DocSiteModel(const DocumentationIndex &index) {
  collectPackages(index);
  collectModules(index);
  collectItems(index);
  collectRelations(index);
  findImports();
  allocatePaths(index);
  registerNames();
}

std::size_t DocSiteModel::addPackage(std::string_view identity) {
  const auto [found, inserted] =
      packageByIdentity.try_emplace(std::string(identity), packages.size());
  if (inserted) {
    DocPackage package;
    package.identity = identity;
    const auto version = identity.rfind('@');
    package.name = identity.substr(0, version);
    if (version != std::string_view::npos)
      package.version = identity.substr(version + 1);
    packages.push_back(std::move(package));
  }
  return found->second;
}

std::size_t DocSiteModel::packageOf(const Declaration &declaration) {
  return addPackage(declaration.package &&
                            !declaration.package->packageIdentity.empty()
                        ? std::string_view(declaration.package->packageIdentity)
                        : unitPackage(declaration.source.unit));
}

void DocSiteModel::collectPackages(const DocumentationIndex &index) {
  for (const DocumentationPackage &facts : index.packages)
    if (facts.selected)
      addPackage(facts.identity);
  std::set<std::string_view> identities;
  for (const DocumentationPackage &facts : index.packages)
    identities.insert(facts.identity);
  // Without package facts, the units still name their packages.
  for (const Declaration &declaration : index.declarations)
    identities.insert(
        declaration.package && !declaration.package->packageIdentity.empty()
            ? std::string_view(declaration.package->packageIdentity)
            : unitPackage(declaration.source.unit));
  if (packages.empty()) {
    const std::string selected =
        index.packageVersion.empty()
            ? index.packageName
            : index.packageName + "@" + index.packageVersion;
    if (identities.contains(selected) || identities.empty())
      addPackage(selected);
    else
      addPackage(*identities.begin());
  }
  packages.front().selected = true;
  for (const std::string_view identity : identities)
    addPackage(identity);
  for (const DocumentationPackage &facts : index.packages) {
    DocPackage &package = packages[packageByIdentity.at(facts.identity)];
    package.facts = &facts;
    package.name = facts.name;
    package.version = facts.version;
    for (const std::string &dependency : facts.dependencies)
      if (const auto found = packageByIdentity.find(dependency);
          found != packageByIdentity.end())
        package.dependencies.push_back(found->second);
  }
  if (packages.front().name.empty())
    packages.front().name =
        index.packageName.empty() ? "GTI API" : index.packageName;
}

std::size_t DocSiteModel::addModule(std::size_t package, std::string_view key,
                                    std::string_view name) {
  const auto [found, inserted] =
      moduleByKey.try_emplace(std::string(key), modules.size());
  if (inserted) {
    DocModule module;
    module.key = key;
    module.name = name;
    module.package = package;
    modules.push_back(std::move(module));
  }
  return found->second;
}

void DocSiteModel::collectModules(const DocumentationIndex &index) {
  for (const DocumentationModule &facts : index.modules) {
    const std::size_t package = addPackage(facts.packageIdentity);
    const std::string key = !facts.key.empty() ? facts.key
                            : !facts.units.empty()
                                ? facts.units.front()
                                : facts.packageIdentity + '\n' + facts.name;
    const std::size_t id = addModule(package, key, facts.name);
    if (modules[id].facts != nullptr)
      continue;
    modules[id].facts = &facts;
    modules[id].executable = facts.executable;
    modules[id].units = facts.units;
    modules[id].importName = facts.importName;
  }
  // A unit or name that is also part of the library means the library's.
  for (const bool executable : {false, true})
    for (std::size_t id = 0; id < modules.size(); ++id)
      if (modules[id].executable == executable) {
        for (const std::string &unit : modules[id].facts->units)
          moduleByUnit.try_emplace(unit, id);
        if (!executable)
          moduleByName.try_emplace({modules[id].package, modules[id].name}, id);
      }
}

std::size_t DocSiteModel::moduleOf(std::size_t package,
                                   const Declaration &declaration) {
  const std::string_view key =
      declaration.package ? std::string_view(declaration.package->moduleKey)
                          : std::string_view();
  const std::string_view name =
      declaration.package ? std::string_view(declaration.package->module)
                          : std::string_view();
  const std::string &unit = declaration.source.unit;
  std::size_t id = noDocEntry;
  if (const auto listed = moduleByUnit.find(unit);
      key.empty() && listed != moduleByUnit.end() &&
      modules[listed->second].package == package) {
    id = listed->second;
  } else if (key.empty() && !name.empty()) {
    id = moduleNamed(package, name);
  }
  if (id == noDocEntry) {
    // A unit without a module header is listed under its own path.
    id = addModule(package, key.empty() ? std::string_view(unit) : key,
                   name.empty() ? unitPath(unit) : name);
    if (!name.empty())
      moduleByName.try_emplace({package, std::string(name)}, id);
  }
  std::vector<std::string> &units = modules[id].units;
  if (std::find(units.begin(), units.end(), unit) == units.end())
    units.push_back(unit);
  return id;
}

std::size_t DocSiteModel::moduleKeyed(std::string_view key) const {
  const auto found = moduleByKey.find(key);
  return found == moduleByKey.end() ? noDocEntry : found->second;
}

std::size_t DocSiteModel::programOf(std::size_t module) const {
  return module != noDocEntry && modules[module].executable ? module
                                                            : noDocEntry;
}

std::size_t DocSiteModel::addNamespace(std::size_t package, std::size_t program,
                                       std::string_view name) {
  const auto [found, inserted] = namespaceByName.try_emplace(
      {package, program, std::string(name)}, namespaces.size());
  const std::size_t result = found->second;
  if (inserted) {
    DocNamespace &added = namespaces.emplace_back();
    added.qualifiedName = name;
    added.package = package;
    added.program = program;
    if (!name.empty()) {
      const std::size_t parent =
          addNamespace(package, program, parentName(name));
      namespaces[result].parent = parent;
      namespaces[parent].children.push_back(result);
    }
  }
  return result;
}

void DocSiteModel::collectItems(const DocumentationIndex &index) {
  std::vector<const Declaration *> ordered;
  ordered.reserve(index.declarations.size());
  std::map<std::pair<std::size_t, std::string_view>, const Declaration *> types;
  for (const Declaration &declaration : index.declarations) {
    if (!byKey.try_emplace(declaration.key, &declaration).second)
      continue;
    ordered.push_back(&declaration);
    byUnit[declaration.source.unit].push_back(&declaration);
    if (isDocType(declaration.kind))
      types.try_emplace({packageOf(declaration), declaration.qualifiedName},
                        &declaration);
  }
  std::sort(ordered.begin(), ordered.end(), authoredBefore);

  const auto ownerOf =
      [&](const Declaration &declaration) -> const Declaration * {
    if (declaration.package && !declaration.package->ownerKey.empty()) {
      const auto found = byKey.find(declaration.package->ownerKey);
      return found == byKey.end() || found->second == &declaration
                 ? nullptr
                 : found->second;
    }
    const std::string_view name =
        declaration.ownerQualifiedName
            ? std::string_view(*declaration.ownerQualifiedName)
            : enclosingName(declaration);
    const auto found = types.find({packageOf(declaration), name});
    return found == types.end() || found->second == &declaration
               ? nullptr
               : found->second;
  };

  std::map<std::tuple<std::size_t, std::size_t, Kind, std::string_view>,
           std::size_t>
      overloads;
  std::vector<std::pair<std::size_t, const Declaration *>> owners;
  for (const Declaration *declaration : ordered) {
    const std::size_t package = packageOf(*declaration);
    if (declaration->kind == Kind::Namespace) {
      namespaces[addNamespace(package,
                              programOf(moduleOf(package, *declaration)),
                              declaration->qualifiedName)]
          .declarations.push_back(declaration);
      continue;
    }
    const Declaration *owner = ownerOf(*declaration);
    if (owner != nullptr && isMemberKind(declaration->kind) &&
        (isDocType(owner->kind) || owner->kind == Kind::Enumerator)) {
      membersByOwner[owner->key].push_back(declaration);
      continue;
    }
    const std::size_t module = moduleOf(package, *declaration);
    if (isOverloadable(declaration->kind)) {
      const auto [found, inserted] =
          overloads.try_emplace({package, programOf(module), declaration->kind,
                                 declaration->qualifiedName},
                                items.size());
      if (!inserted) {
        items[found->second].declarations.push_back(declaration);
        itemByKey.emplace(declaration->key, found->second);
        continue;
      }
    }
    const std::size_t id = items.size();
    DocItem &item = items.emplace_back();
    item.kind = declaration->kind;
    item.qualifiedName = declaration->qualifiedName;
    item.package = package;
    item.module = module;
    item.declarations.push_back(declaration);
    modules[item.module].items.push_back(id);
    itemByKey.emplace(declaration->key, id);
    if (owner != nullptr && isDocType(owner->kind))
      owners.emplace_back(id, owner);
  }
  for (const auto &[id, owner] : owners)
    items[id].owner = itemByKey.at(owner->key);

  for (std::size_t id = 0; id < items.size(); ++id) {
    DocItem &item = items[id];
    const DocItem *outer = &item;
    // Malformed ownership cannot make this walk endless.
    for (std::size_t depth = 0;
         outer->owner != noDocEntry && depth < items.size(); ++depth)
      outer = &items[outer->owner];
    const std::string_view space = enclosingName(*outer->declarations.front());
    item.nameSpace = addNamespace(item.package, programOf(item.module), space);
    item.localName = item.qualifiedName;
    if (!space.empty() && item.qualifiedName.starts_with(space) &&
        std::string_view(item.qualifiedName)
            .substr(space.size())
            .starts_with("::"))
      item.localName = item.qualifiedName.substr(space.size() + 2);
    namespaces[item.nameSpace].items.push_back(id);
    if (item.owner != noDocEntry)
      items[item.owner].nested.push_back(id);

    const Declaration &declaration = *item.declarations.front();
    const auto members = membersByOwner.find(declaration.key);
    if (members == membersByOwner.end())
      continue;
    std::set<std::string> used;
    const auto anchorFor = [&](const std::string &wanted) {
      std::string anchor = wanted;
      for (std::size_t copy = 2; !used.insert(anchor).second; ++copy)
        anchor = wanted + "-" + std::to_string(copy);
      return anchor;
    };
    for (const Declaration *member : members->second) {
      DocMember entry;
      entry.declaration = member;
      entry.anchor = anchorFor(memberAnchor(*member));
      if (const auto payload = membersByOwner.find(member->key);
          payload != membersByOwner.end())
        for (const Declaration *field : payload->second)
          entry.payload.push_back(
              {field,
               anchorFor(entry.anchor + "." + memberAnchor(*field)),
               {}});
      item.members.push_back(std::move(entry));
    }
  }

  for (std::size_t package = 0; package < packages.size(); ++package)
    packages[package].globalNamespace = addNamespace(package, noDocEntry, "");
  for (std::size_t module = 0; module < modules.size(); ++module) {
    if (modules[module].executable)
      addNamespace(modules[module].package, module, "");
    std::map<std::string_view, std::set<std::string_view>> spellings;
    for (const std::size_t id : modules[module].items)
      spellings[items[id].localName].insert(items[id].qualifiedName);
    for (const std::size_t id : modules[module].items)
      items[id].listedName = spellings[items[id].localName].size() > 1
                                 ? items[id].qualifiedName
                                 : items[id].localName;
  }
}

void DocSiteModel::collectRelations(const DocumentationIndex &index) {
  for (std::size_t id = 0; id < items.size(); ++id) {
    const Declaration &declaration = *items[id].declarations.front();
    if (!declaration.package)
      continue;
    for (const DocumentationText &base : declaration.package->bases) {
      const auto first = std::min_element(
          base.references.begin(), base.references.end(),
          [](const auto &a, const auto &b) { return a.offset < b.offset; });
      if (first == base.references.end())
        continue;
      if (const std::size_t target = itemOf(first->targetKey);
          target != noDocEntry && target != id)
        items[target].derived.push_back(id);
    }
  }
  for (const DocumentationConformance &conformance : index.conformances) {
    std::set<std::size_t> listed;
    const auto list = [&](std::string_view key) {
      const std::size_t item = itemOf(key);
      if (item != noDocEntry && listed.insert(item).second)
        items[item].conformances.push_back(&conformance);
    };
    list(conformance.conceptKey);
    for (const std::string &key : conformance.argumentKeys)
      list(key);
  }
}

void DocSiteModel::findImports() {
  for (std::size_t first = 0; first < modules.size(); ++first) {
    if (modules[first].facts == nullptr ||
        modules[first].facts->importName.empty())
      continue;
    std::set<std::size_t> seen{first};
    std::vector<std::size_t> pending{first};
    while (!pending.empty()) {
      const DocModule &module = modules[pending.back()];
      pending.pop_back();
      if (module.facts == nullptr)
        continue;
      for (const std::string &name : module.facts->reexports) {
        const std::size_t next = moduleNamed(module.package, name);
        if (next == noDocEntry || !seen.insert(next).second)
          continue;
        if (modules[next].importName.empty())
          modules[next].importName = modules[first].facts->importName;
        pending.push_back(next);
      }
    }
  }
}

void DocSiteModel::allocatePaths(const DocumentationIndex &index) {
  // A reopened namespace of another package holds nothing of its own.
  std::vector<bool> shown(namespaces.size());
  for (std::size_t id = 0; id < namespaces.size(); ++id) {
    const bool documented = std::any_of(
        namespaces[id].declarations.begin(), namespaces[id].declarations.end(),
        [](const Declaration *d) {
          return d->documentationMarkdown.has_value();
        });
    if (namespaces[id].items.empty() && !documented)
      continue;
    for (std::size_t space = id; !namespaces[space].qualifiedName.empty();
         space = namespaces[space].parent)
      shown[space] = true;
  }

  const SitePaths::Id home = paths.fixed(SitePaths::root, "index.html");
  paths.fixed(SitePaths::root, "static");
  paths.fixed(SitePaths::root, "search-index.js");
  const SitePaths::Id sourceRoot = paths.fixed(SitePaths::root, "src");

  std::map<std::string_view, std::size_t> versions;
  for (const DocPackage &package : packages)
    ++versions[package.name];
  std::vector<SitePaths::Id> packageDirectories;
  std::vector<std::string> packageSpellings;
  for (DocPackage &package : packages) {
    packageSpellings.push_back(versions[package.name] > 1 &&
                                       !package.version.empty()
                                   ? package.name + "-" + package.version
                                   : package.name);
    const SitePaths::Id directory = paths.directory(
        SitePaths::root, package.identity, packageSpellings.back());
    packageDirectories.push_back(directory);
    package.page =
        package.selected ? home : paths.fixed(directory, "index.html");
    package.allItems = paths.fixed(directory, "all.html");
    paths.fixed(directory, "index.html");
  }

  std::vector<SitePaths::Id> directories(namespaces.size(), SitePaths::root);
  std::vector<std::size_t> order(namespaces.size());
  for (std::size_t id = 0; id < order.size(); ++id)
    order[id] = id;
  std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
    return std::tie(namespaces[a].package, namespaces[a].program,
                    namespaces[a].qualifiedName) <
           std::tie(namespaces[b].package, namespaces[b].program,
                    namespaces[b].qualifiedName);
  });
  for (const std::size_t id : order) {
    DocNamespace &space = namespaces[id];
    if (space.qualifiedName.empty()) {
      directories[id] = packageDirectories[space.package];
      space.page = packages[space.package].page;
      if (space.program != noDocEntry) {
        DocModule &program = modules[space.program];
        directories[id] =
            paths.directory(directories[id], "executable\n" + program.key,
                            "executable." + program.name);
        program.page = space.page = paths.fixed(directories[id], "index.html");
      }
      continue;
    }
    if (!shown[id])
      continue;
    const std::string_view parent = namespaces[space.parent].qualifiedName;
    const std::string name =
        parent.empty() ? space.qualifiedName
                       : space.qualifiedName.substr(parent.size() + 2);
    directories[id] = paths.directory(directories[space.parent], name, name);
    space.page = paths.fixed(directories[id], "index.html");
    (space.program == noDocEntry ? packages[space.package].namespaces
                                 : modules[space.program].namespaces)
        .push_back(id);
    for (const Declaration *declaration : space.declarations)
      targets.emplace(declaration->key, DocTarget{space.page, {}});
  }
  for (DocNamespace &space : namespaces) {
    std::erase_if(space.children, [&](std::size_t id) { return !shown[id]; });
    std::sort(space.children.begin(), space.children.end(),
              [&](std::size_t a, std::size_t b) {
                return namespaces[a].qualifiedName <
                       namespaces[b].qualifiedName;
              });
  }

  for (DocItem &item : items) {
    const Declaration &declaration = *item.declarations.front();
    std::string prefix(pagePrefix(declaration));
    if (prefix.empty())
      prefix = std::string(documentationKindName(item.kind)) + ".";
    std::string name = addressName(item);
    if (item.kind == Kind::Operator) {
      const std::string_view last = lastName(declaration);
      if (last.starts_with("operator"))
        name = operatorWord(last);
    }
    // Overloads share a page, so their page is identified by name alone.
    const std::string key =
        isOverloadable(item.kind)
            ? prefix + item.qualifiedName
            : prefix + item.qualifiedName + '\n' + declaration.key;
    item.page = paths.file(directories[item.nameSpace], key, prefix, name);
  }
  for (std::size_t id = 0; id < modules.size(); ++id) {
    DocModule &module = modules[id];
    if (module.executable) {
      packages[module.package].executables.push_back(id);
      continue;
    }
    module.page = paths.file(packageDirectories[module.package],
                             "module\n" + module.key, "module.", module.name);
    packages[module.package].modules.push_back(id);
  }
  for (DocPackage &package : packages)
    for (std::vector<std::size_t> *list :
         {&package.modules, &package.executables})
      std::sort(list->begin(), list->end(), [&](std::size_t a, std::size_t b) {
        return std::tie(modules[a].name, a) < std::tie(modules[b].name, b);
      });

  for (const DocumentationSourceFile &file : index.sources) {
    const auto package = packageByIdentity.find(file.packageIdentity);
    if (package == packageByIdentity.end() ||
        !packages[package->second].selected || sourceByUnit.contains(file.unit))
      continue;
    SitePaths::Id directory = paths.directory(
        sourceRoot, file.packageIdentity, packageSpellings[package->second]);
    std::string_view rest = file.relativePath;
    for (auto slash = rest.find('/'); slash != std::string_view::npos;
         slash = rest.find('/')) {
      directory = paths.directory(directory, rest.substr(0, slash),
                                  rest.substr(0, slash));
      rest.remove_prefix(slash + 1);
    }
    DocSourcePage page;
    page.file = &file;
    page.package = package->second;
    page.lines = static_cast<std::size_t>(
        std::count(file.text.begin(), file.text.end(), '\n'));
    if (!file.text.empty() && file.text.back() != '\n')
      ++page.lines;
    page.page = paths.file(directory, rest, {}, rest);
    sourceByUnit.emplace(file.unit, sources.size());
    sources.push_back(page);
  }
  for (std::size_t id = 0; id < modules.size(); ++id)
    for (const std::string &unit : modules[id].units)
      if (const auto found = sourceByUnit.find(unit);
          found != sourceByUnit.end())
        sources[found->second].module = id;

  paths.assign();
  for (const DocItem &item : items) {
    for (std::size_t i = 0; i < item.declarations.size(); ++i)
      targets.emplace(
          item.declarations[i]->key,
          DocTarget{item.page, item.declarations.size() == 1
                                   ? std::string()
                                   : "overload-" + std::to_string(i + 1)});
    for (const DocMember &member : item.members) {
      targets.emplace(member.declaration->key,
                      DocTarget{item.page, member.anchor});
      for (const DocMember &field : member.payload)
        targets.emplace(field.declaration->key,
                        DocTarget{item.page, field.anchor});
    }
  }
}

void DocSiteModel::addName(Name name) {
  // The last segment of an operator is its whole spelling.
  std::string_view qualified = name.qualified;
  const auto separator = qualified.rfind("::");
  const std::string last(separator == std::string_view::npos
                             ? qualified
                             : qualified.substr(separator + 2));
  namesByLast[last].push_back(names.size());
  names.push_back(std::move(name));
}

void DocSiteModel::registerNames() {
  const auto add = [&](const Declaration &declaration, const DocItem &item,
                       const DocTarget &target, bool member) {
    const DocLinkKind kind = linkKind(declaration.kind);
    addName({.qualified = declaration.qualifiedName,
             .target = target,
             .group = std::to_string(item.page) + ' ' +
                      std::string(documentationKindName(declaration.kind)) +
                      ' ' + declaration.qualifiedName,
             .kind = std::string(docKindName(declaration)),
             .linkKind = kind,
             .package = item.package,
             .module = item.module,
             .program = programOf(item.module),
             .constructor = declaration.kind == Kind::Constructor ||
                            declaration.kind == Kind::Destructor,
             .member = member});
  };
  for (const DocItem &item : items) {
    add(*item.declarations.front(), item, {item.page, {}}, false);
    for (const DocMember &member : item.members) {
      add(*member.declaration, item, {item.page, member.anchor}, true);
      for (const DocMember &field : member.payload)
        add(*field.declaration, item, {item.page, field.anchor}, true);
    }
  }
  const auto addPlace = [&](std::string_view name, SitePaths::Id page,
                            std::string_view kind, DocLinkKind link,
                            std::size_t package, std::size_t module,
                            std::size_t program) {
    addName({.qualified = std::string(name),
             .target = {page, {}},
             .group = std::to_string(page),
             .kind = std::string(kind),
             .linkKind = link,
             .package = package,
             .module = module,
             .program = program,
             .constructor = false,
             .member = false});
  };
  for (std::size_t id = 0; id < packages.size(); ++id) {
    const auto addSpaces = [&](const std::vector<std::size_t> &spaces) {
      for (const std::size_t space : spaces)
        addPlace(namespaces[space].qualifiedName, namespaces[space].page,
                 "namespace", DocLinkKind::Namespace, id, noDocEntry,
                 namespaces[space].program);
    };
    addSpaces(packages[id].namespaces);
    for (const std::size_t module : packages[id].executables) {
      addSpaces(modules[module].namespaces);
      addPlace(modules[module].name, modules[module].page, "executable",
               DocLinkKind::Module, id, module, module);
    }
    for (const std::size_t module : packages[id].modules) {
      addPlace(modules[module].name, modules[module].page, "module",
               DocLinkKind::Module, id, module, noDocEntry);
      if (modules[module].facts != nullptr &&
          !modules[module].facts->importName.empty() &&
          modules[module].facts->importName != modules[module].name)
        addPlace(modules[module].facts->importName, modules[module].page,
                 "module", DocLinkKind::Module, id, module, noDocEntry);
    }
  }
}

const DocTarget *DocSiteModel::target(std::string_view key) const {
  const auto found = targets.find(key);
  return key.empty() || found == targets.end() ? nullptr : &found->second;
}

const Declaration *DocSiteModel::declaration(std::string_view key) const {
  const auto found = byKey.find(key);
  return key.empty() || found == byKey.end() ? nullptr : found->second;
}

const DocSourcePage *DocSiteModel::source(std::string_view unit) const {
  const auto found = sourceByUnit.find(unit);
  return found == sourceByUnit.end() ? nullptr : &sources[found->second];
}

const std::vector<const Declaration *> *
DocSiteModel::declarationsIn(std::string_view unit) const {
  const auto found = byUnit.find(unit);
  return found == byUnit.end() ? nullptr : &found->second;
}

std::size_t DocSiteModel::itemOf(std::string_view key) const {
  const auto found = itemByKey.find(key);
  return key.empty() || found == itemByKey.end() ? noDocEntry : found->second;
}

std::size_t DocSiteModel::moduleNamed(std::size_t package,
                                      std::string_view name) const {
  const auto found = moduleByName.find({package, std::string(name)});
  return found == moduleByName.end() ? noDocEntry : found->second;
}

const Declaration *
DocSiteModel::inheritedDocumentation(const Declaration &declaration) const {
  if (declaration.documentationMarkdown || !declaration.package ||
      !declaration.package->overriding)
    return nullptr;
  std::set<std::string_view> seen;
  std::vector<std::string_view> pending{declaration.package->ownerKey};
  for (std::size_t next = 0; next < pending.size(); ++next) {
    const Declaration *type = this->declaration(pending[next]);
    if (type == nullptr || !type->package || !seen.insert(type->key).second)
      continue;
    if (next != 0) {
      std::vector<const Declaration *> named;
      if (const auto members = membersByOwner.find(type->key);
          members != membersByOwner.end())
        for (const Declaration *member : members->second)
          if (member->kind == declaration.kind &&
              member->name == declaration.name)
            named.push_back(member);
      if (named.size() > 1)
        std::erase_if(named, [&](const Declaration *member) {
          return callShape(*member) != callShape(declaration);
        });
      if (named.size() == 1 && named.front()->documentationMarkdown)
        return named.front();
    }
    for (const DocumentationText &base : type->package->bases) {
      const auto first = std::min_element(
          base.references.begin(), base.references.end(),
          [](const auto &a, const auto &b) { return a.offset < b.offset; });
      if (first != base.references.end())
        pending.push_back(first->targetKey);
    }
  }
  return nullptr;
}

DocResolution DocSiteModel::resolve(const DocLinkRequest &request,
                                    const DocScope &scope) const {
  DocResolution result;
  std::string path(request.path);
  bool absolute = false;
  if (path.starts_with("Self::")) {
    if (scope.selfType.empty())
      return result;
    path = std::string(scope.selfType) + path.substr(4);
    absolute = true;
  } else if (path == "Self") {
    path = scope.selfType;
    absolute = true;
  } else if (path.starts_with("::")) {
    path.erase(0, 2);
    absolute = true;
  }
  const auto separator = path.rfind("::");
  const auto found = namesByLast.find(
      separator == std::string::npos ? path : path.substr(separator + 2));
  if (path.empty() || found == namesByLast.end())
    return result;
  const bool compound = separator != std::string::npos;

  std::vector<std::size_t> direct = packages[scope.package].dependencies;
  const auto isDirect = [&](std::size_t package) {
    return std::find(direct.begin(), direct.end(), package) != direct.end();
  };

  // Returns true when the step decides the link.
  const auto step = [&](bool constructors, auto &&matches) {
    std::vector<const Name *> chosen;
    std::set<std::string_view> groups;
    for (const std::size_t id : found->second) {
      const Name &name = names[id];
      if (request.kind != DocLinkKind::Any && request.kind != name.linkKind)
        continue;
      // Modules are a different kind of name, used only when nothing else fits.
      if (request.kind == DocLinkKind::Any &&
          name.linkKind == DocLinkKind::Module)
        continue;
      if (name.constructor && !constructors)
        continue;
      if (matches(name) && groups.insert(name.group).second)
        chosen.push_back(&name);
    }
    if (chosen.empty())
      return false;
    if (chosen.size() == 1) {
      result.status = DocLinkResult::Status::Resolved;
      result.target = chosen.front()->target;
      result.title = chosen.front()->kind + " " + chosen.front()->qualified;
      return true;
    }
    result.status = DocLinkResult::Status::Ambiguous;
    std::set<std::string> spellings;
    for (const Name *name : chosen)
      spellings.insert(std::string(disambiguator(name->linkKind)) + "@" +
                       name->qualified);
    result.candidates.assign(spellings.begin(), spellings.end());
    return true;
  };
  const auto endsWithPath = [&](const Name &name) {
    // A lone word names a declaration, not some type's member.
    if (name.member && !compound)
      return false;
    return name.qualified == path ||
           (name.qualified.size() > path.size() + 2 &&
            name.qualified.ends_with(path) &&
            std::string_view(name.qualified)
                .substr(0, name.qualified.size() - path.size())
                .ends_with("::"));
  };
  // An executable sees its own declarations, then the library's. The library
  // does not see an executable's, which a README may still name.
  std::vector<std::size_t> programs;
  if (programOf(scope.module) != noDocEntry)
    programs.push_back(scope.module);
  programs.push_back(noDocEntry);
  const auto own = [&](const Name &name, std::size_t program) {
    return name.package == scope.package && name.program == program;
  };
  const auto search = [&](bool constructors) {
    if (!absolute)
      for (std::string_view outer = scope.name; !outer.empty();
           outer = parentName(outer)) {
        const std::string qualified = std::string(outer) + "::" + path;
        for (const std::size_t program : programs)
          if (step(constructors, [&](const Name &name) {
                return own(name, program) && name.qualified == qualified;
              }))
            return true;
      }
    for (const std::size_t program : programs)
      if (step(constructors, [&](const Name &name) {
            return own(name, program) && name.qualified == path;
          }))
        return true;
    if (!absolute) {
      if (scope.module != noDocEntry &&
          step(constructors, [&](const Name &name) {
            return name.package == scope.package &&
                   name.module == scope.module && endsWithPath(name);
          }))
        return true;
      for (const std::size_t program : programs)
        if (step(constructors, [&](const Name &name) {
              return own(name, program) && endsWithPath(name);
            }))
          return true;
    }
    for (const bool near : {true, false}) {
      const auto depends = [&](const Name &name) {
        return name.package != scope.package && name.program == noDocEntry &&
               isDirect(name.package) == near;
      };
      if (step(constructors, [&](const Name &name) {
            return depends(name) && name.qualified == path;
          }))
        return true;
      if (!absolute && step(constructors, [&](const Name &name) {
            return depends(name) && endsWithPath(name);
          }))
        return true;
    }
    return step(constructors, [&](const Name &name) {
      return name.package == scope.package &&
             (name.qualified == path || (!absolute && endsWithPath(name)));
    });
  };
  if (search(false) || search(true) || request.kind != DocLinkKind::Any)
    return result;
  for (const std::size_t id : found->second) {
    const Name &name = names[id];
    if (name.linkKind == DocLinkKind::Module && name.package == scope.package &&
        name.qualified == path) {
      result.status = DocLinkResult::Status::Resolved;
      result.target = name.target;
      result.title = "module " + name.qualified;
      break;
    }
  }
  return result;
}

} // namespace lang::driver
