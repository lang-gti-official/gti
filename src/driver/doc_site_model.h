#pragma once

#include "doc_site_paths.h"

#include "gti/documentation.h"
#include "gti/driver/doc_markdown.h"

#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace lang::driver {

inline constexpr std::size_t noDocEntry = static_cast<std::size_t>(-1);

struct DocTarget {
  SitePaths::Id page = SitePaths::root;
  std::string anchor;
};

struct DocMember {
  const DocumentationDeclaration *declaration = nullptr;
  std::string anchor;
  std::vector<DocMember> payload; // fields of an enumerator
};

// One page: a type, or every overload of a function.
struct DocItem {
  DocumentationKind kind = DocumentationKind::Function;
  std::string qualifiedName;
  // Spelling within the namespace, such as `Outer::Inner`.
  std::string localName;
  // As listed beside the rest of its module: qualified when the local name
  // alone would not tell two entries apart.
  std::string listedName;
  std::size_t package = 0;
  std::size_t module = noDocEntry;
  std::size_t nameSpace = noDocEntry;
  std::size_t owner = noDocEntry;
  std::size_t position = 0; // in its module's list
  std::vector<const DocumentationDeclaration *> declarations;
  std::vector<DocMember> members; // authored order
  std::vector<std::size_t> nested;
  // Types naming this one as a base.
  std::vector<std::size_t> derived;
  std::vector<const DocumentationConformance *> conformances;
  SitePaths::Id page = SitePaths::root;
};

struct DocNamespace {
  std::string qualifiedName; // empty for the global namespace
  std::size_t package = 0;
  // The executable it belongs to. Each one has its own namespaces, so that
  // they never merge with the library's or with each other's.
  std::size_t program = noDocEntry;
  std::size_t parent = noDocEntry;
  std::vector<const DocumentationDeclaration *> declarations;
  std::vector<std::size_t> items;
  std::vector<std::size_t> children;
  SitePaths::Id page = SitePaths::root;
};

struct DocModule {
  std::string key;
  std::string name;
  std::size_t package = 0;
  bool executable = false;
  std::vector<std::size_t> namespaces; // of an executable, sorted
  const DocumentationModule *facts = nullptr;
  std::vector<std::string> units;
  std::vector<std::size_t> items; // authored order
  // How a consumer brings the module's declarations into scope.
  std::string importName;
  SitePaths::Id page = SitePaths::root;
};

struct DocPackage {
  std::string identity;
  std::string name;
  std::string version;
  const DocumentationPackage *facts = nullptr;
  bool selected = false;
  // The library: sorted, without the global namespace and executables.
  std::vector<std::size_t> namespaces;
  std::size_t globalNamespace = noDocEntry;
  std::vector<std::size_t> modules;
  std::vector<std::size_t> executables;
  std::vector<std::size_t> dependencies;
  SitePaths::Id page = SitePaths::root;
  SitePaths::Id allItems = SitePaths::root;
};

struct DocSourcePage {
  const DocumentationSourceFile *file = nullptr;
  std::size_t package = 0;
  std::size_t module = noDocEntry;
  std::size_t lines = 0;
  SitePaths::Id page = SitePaths::root;
};

struct DocScope {
  // The documented type or namespace, as a qualified name.
  std::string_view name;
  std::string_view selfType;
  std::size_t package = 0;
  std::size_t module = noDocEntry;
};

struct DocResolution {
  DocLinkResult::Status status = DocLinkResult::Status::Unresolved;
  DocTarget target;
  std::string title;
  std::vector<std::string> candidates;
};

[[nodiscard]] bool isDocType(DocumentationKind kind);
// The name shown to readers: a constant is not a "global variable".
[[nodiscard]] std::string_view
docKindName(const DocumentationDeclaration &declaration);

// Pages, addresses and names of a documentation site. Refers to the index,
// which must outlive it.
class DocSiteModel {
public:
  explicit DocSiteModel(const DocumentationIndex &index);

  std::vector<DocPackage> packages; // the selected one first
  std::vector<DocModule> modules;
  std::deque<DocNamespace> namespaces;
  std::deque<DocItem> items;
  std::vector<DocSourcePage> sources;
  SitePaths paths;

  // Null when the key is not on any page.
  [[nodiscard]] const DocTarget *target(std::string_view key) const;
  [[nodiscard]] const DocumentationDeclaration *
  declaration(std::string_view key) const;
  [[nodiscard]] const DocSourcePage *source(std::string_view unit) const;
  [[nodiscard]] const std::vector<const DocumentationDeclaration *> *
  declarationsIn(std::string_view unit) const;
  // The declaration whose documentation an undocumented override inherits.
  [[nodiscard]] const DocumentationDeclaration *
  inheritedDocumentation(const DocumentationDeclaration &declaration) const;
  [[nodiscard]] std::size_t itemOf(std::string_view key) const;
  [[nodiscard]] std::size_t moduleKeyed(std::string_view key) const;
  // The executable a module is, or noDocEntry for the library.
  [[nodiscard]] std::size_t programOf(std::size_t module) const;
  [[nodiscard]] std::size_t moduleNamed(std::size_t package,
                                        std::string_view name) const;

  // Names in documentation prose. Presented code links by key instead.
  [[nodiscard]] DocResolution resolve(const DocLinkRequest &request,
                                      const DocScope &scope) const;

private:
  struct Name {
    std::string qualified;
    DocTarget target;
    // Entries of one group are overloads of each other.
    std::string group;
    std::string kind; // disambiguator
    DocLinkKind linkKind = DocLinkKind::Any;
    std::size_t package = 0;
    std::size_t module = noDocEntry;
    std::size_t program = noDocEntry;
    bool constructor = false;
    bool member = false;
  };

  std::size_t packageOf(const DocumentationDeclaration &declaration);
  std::size_t addPackage(std::string_view identity);
  std::size_t addModule(std::size_t package, std::string_view key,
                        std::string_view name);
  std::size_t moduleOf(std::size_t package,
                       const DocumentationDeclaration &declaration);
  std::size_t addNamespace(std::size_t package, std::size_t program,
                           std::string_view name);
  void collectPackages(const DocumentationIndex &index);
  void collectModules(const DocumentationIndex &index);
  void collectItems(const DocumentationIndex &index);
  void collectRelations(const DocumentationIndex &index);
  void findImports();
  void allocatePaths(const DocumentationIndex &index);
  void registerNames();
  void addName(Name name);

  std::unordered_map<std::string_view, const DocumentationDeclaration *> byKey;
  std::unordered_map<std::string_view, std::size_t> itemByKey;
  std::unordered_map<std::string_view, DocTarget> targets;
  std::unordered_map<std::string_view, std::size_t> sourceByUnit;
  std::unordered_map<std::string_view,
                     std::vector<const DocumentationDeclaration *>>
      byUnit;
  std::unordered_map<std::string_view,
                     std::vector<const DocumentationDeclaration *>>
      membersByOwner;
  std::map<std::string, std::size_t, std::less<>> packageByIdentity;
  std::map<std::pair<std::size_t, std::string>, std::size_t> moduleByName;
  std::map<std::tuple<std::size_t, std::size_t, std::string>, std::size_t>
      namespaceByName;
  std::map<std::string, std::size_t, std::less<>> moduleByKey;
  std::unordered_map<std::string_view, std::size_t> moduleByUnit;
  std::vector<Name> names;
  std::unordered_map<std::string, std::vector<std::size_t>> namesByLast;
};

} // namespace lang::driver
