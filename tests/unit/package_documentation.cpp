// Package documentation indexes describe exactly the reachable public API, and
// the site writer owns only the files its manifest names.
#include "gti/driver/package_documentation.h"
#include "gti/driver/native_toolchain.h"
#include "unit_test.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

namespace fs = std::filesystem;
using lang::DocumentationDeclaration;
using lang::DocumentationIndex;

int failed = 0;

void check(bool condition, const std::string &message) {
  if (condition)
    return;
  ++failed;
  std::cerr << message << '\n';
}

class TemporaryDirectory {
public:
  TemporaryDirectory()
      : root(fs::temp_directory_path() /
             ("gti-package-doc-" +
              std::to_string(std::chrono::steady_clock::now()
                                 .time_since_epoch()
                                 .count()))) {
    fs::create_directories(root);
  }
  ~TemporaryDirectory() {
    std::error_code error;
    fs::remove_all(root, error);
  }
  TemporaryDirectory(const TemporaryDirectory &) = delete;
  TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;

  void write(std::string_view relative, std::string_view contents) const {
    fs::create_directories((root / relative).parent_path());
    std::ofstream output(root / relative, std::ios::binary);
    output << contents;
    check(static_cast<bool>(output), "Could not write a fixture file");
  }
  [[nodiscard]] std::string read(std::string_view relative) const {
    std::ifstream input(root / relative, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
  }
  fs::path root;
};

DocumentationIndex document(const fs::path &start, bool includePrivate,
                            bool includeDependencies,
                            std::optional<std::string> package = std::nullopt) {
  auto result = lang::driver::documentPackage(
      {.start = start,
       .package = std::move(package),
       .includePrivate = includePrivate,
       .includeDependencies = includeDependencies});
  if (!result.index) {
    std::string message = "documentation failed: " + result.error;
    for (const auto &diagnostic : result.diagnostics)
      message += "\n" + diagnostic.primary.source + ":" +
                 std::to_string(diagnostic.primary.line) + ": " +
                 diagnostic.message;
    throw std::runtime_error(message);
  }
  return std::move(*result.index);
}

const DocumentationDeclaration *find(const DocumentationIndex &index,
                                     std::string_view qualifiedName) {
  const auto found = std::find_if(
      index.declarations.begin(), index.declarations.end(),
      [&](const auto &entry) { return entry.qualifiedName == qualifiedName; });
  return found == index.declarations.end() ? nullptr : &*found;
}

const DocumentationDeclaration &get(const DocumentationIndex &index,
                                    std::string_view qualifiedName) {
  const auto *found = find(index, qualifiedName);
  if (found == nullptr || !found->package)
    throw std::runtime_error("missing " + std::string(qualifiedName));
  return *found;
}

void presents(const DocumentationIndex &index, std::string_view qualifiedName,
              std::string_view expected) {
  const auto &entry = get(index, qualifiedName);
  check(entry.package->presentation.text == expected,
        std::string(qualifiedName) + " presents as '" +
            entry.package->presentation.text + "'");
}

// Every reference must cover the spelled name, and link `name` to `target`.
void links(const lang::DocumentationText &text, std::string_view name,
           const std::string &target) {
  for (const auto &reference : text.references)
    if (std::string_view(text.text).substr(reference.offset,
                                           reference.length) == name &&
        reference.targetKey == target)
      return;
  check(false, "'" + text.text + "' does not link " + std::string(name) +
                   " to '" + target + "'");
}

constexpr std::string_view manifest = "manifest-version = 1\n"
                                      "[package]\nname = \"sample-kit\"\n"
                                      "version = \"1.2.3\"\n"
                                      "description = \"Sample package.\"\n"
                                      "license = \"MIT\"\n"
                                      "[modules]\nmain = \"src/api.gti\"\n"
                                      "extra = \"src/extra.gti\"\n"
                                      "[module-discovery]\nexclude = "
                                      "[\"src/hidden.gti\", "
                                      "\"src/shared.gti\"]\n"
                                      "[dependencies]\n"
                                      "helper = { path = \"helper\" }\n"
                                      "[targets.tool]\n"
                                      "kind = \"executable\"\n"
                                      "root = \"src/tool.gti\"\n"
                                      "[targets.also]\nkind = \"executable\"\n"
                                      "root = \"src/tool.gti\"\n"
                                      "[targets.extra]\nkind = \"executable\"\n"
                                      "root = \"src/extra_main.gti\"\n";

constexpr std::string_view api = R"(/// The main module.
///
/// Second paragraph.
export module main;
export import "shared.gti";
import "hidden.gti";
import helper;
import std.string;

/// First half.
export namespace geo {
/// The answer.
constexpr int answer = 40 + 2;
int first() { return hidden_helper(); }
}

/// Something measurable.
export concept measurable<T> {
  /// The unit.
  typename unit_type;
  /// Measures an item.
  unit_type measure(T& item);
};

export interface Drawable {
  int draw();
};

export class Base {
  int secret = 1;
public:
  Base() = default;
  virtual int area() { return this.secret; }
};

/// A circle.
export class Circle : public Base, public Drawable {
  struct Hidden {
    int leaked = 0;
    int leaked_method() { return 1; }
  };
public:
  struct Nested { int inner = 0; };
  using unit = int;
  int radius = 2;
  Circle() = default;
  int area() override { return 3; }
  int draw() override { return 4; }
  Circle scaled(int by = 1 + 1, std::string_view label = "a > b") {
    return Circle();
  }
};

/// Circles measure.
for concept measurable<Circle> {
  using unit_type = int;
  int measure(Circle& item) { return item.radius; }
};

struct Internal {
  int inside = 0;
};
for concept measurable<Internal> {
  using unit_type = int;
  int measure(Internal& item) { return item.inside; }
};

export enum class Color : uint8_t { red = 1, green = 0x4, blue };
export enum Command { stop, translate(int32_t x, Color y) };
export helper::Tool make_tool(shared_value& value) { return helper::Tool(); }
int private_function() { return 1; }
static int file_local() { return 1; }
)";

void writePackage(const TemporaryDirectory &package) {
  package.write("gti.toml", manifest);
  package.write("README.md", "# Sample \xFF\xC3\n");
  package.write("src/api.gti", api);
  package.write("src/shared.gti", "/// Shared values.\n"
                                  "export module sample.shared;\n"
                                  "export struct shared_value {\n"
                                  "  int raw = 0;\n};\n");
  package.write("src/hidden.gti", "export module sample.hidden;\n"
                                  "export int hidden_helper() { return 1; }\n");
  package.write("src/extra.gti", "export module extra;\n"
                                 "/// Second half.\n"
                                 "export namespace geo {\n"
                                 "int second() { return 2; }\n}\n");
  package.write("src/extra_main.gti", "int only_extra() { return 1; }\n"
                                      "int main() { return only_extra(); }\n");
  package.write("src/tool.gti", "import \"api.gti\";\n"
                                "/// Runs the tool.\n"
                                "int run_tool() { return geo::first(); }\n"
                                "int main() { return run_tool(); }\n");
  package.write("helper/gti.toml", "manifest-version = 1\n"
                                   "[package]\nname = \"helper\"\n"
                                   "version = \"0.1.0\"\n"
                                   "[modules]\nmain = \"src/helper.gti\"\n");
  package.write("helper/src/helper.gti", "export module main;\n"
                                         "export namespace helper {\n"
                                         "struct Tool {\n  int id = 0;\n"
                                         "  Tool() = default;\n};\n}\n"
                                         "int unexported() { return 1; }\n");
}

void visibility(const DocumentationIndex &index) {
  for (const std::string_view hidden :
       {"Circle::Hidden", "Circle::Hidden::leaked",
        "Circle::Hidden::leaked_method", "Base::secret", "Internal",
        "Internal::inside", "private_function", "file_local", "hidden_helper",
        "unexported", "measurable::unit_type"})
    check(find(index, hidden) == nullptr,
          "public index lists " + std::string(hidden));
  for (const std::string_view shown :
       {"Circle::Nested", "Circle::Nested::inner", "Circle::unit",
        "shared_value", "geo::second", "helper::Tool", "run_tool", "main"})
    (void)get(index, shown);
  check(get(index, "Base").package->hiddenMembers &&
            !get(index, "Drawable").package->hiddenMembers,
        "hidden members are not reported");
}

void modules(const DocumentationIndex &index) {
  check(index.modules.size() == 6,
        "wrong module count " + std::to_string(index.modules.size()));
  const auto module = [&](std::string_view name) -> const auto & {
    const auto found = std::find_if(
        index.modules.begin(), index.modules.end(), [&](const auto &candidate) {
          return candidate.name == name && !candidate.executable &&
                 candidate.packageIdentity == "sample-kit@1.2.3";
        });
    if (found == index.modules.end())
      throw std::runtime_error("no module " + std::string(name));
    return *found;
  };
  const auto &sample = module("main");
  check(sample.documentationMarkdown == "The main module.\n\nSecond paragraph.",
        "module documentation was lost");
  check(sample.importName == "sample_kit" &&
            module("extra").importName == "sample_kit.extra" &&
            module("sample.shared").importName.empty(),
        "wrong import names");
  check(sample.reexports == std::vector<std::string>{"sample.shared"},
        "re-exports were not recorded");
  check(!sample.executable && sample.targets.empty(),
        "a library module is marked executable");
  // A target may share its root with another or its name with a module, so
  // only the key identifies a module.
  const auto containing = [&](std::string_view name) -> const auto & {
    const auto &facts = *get(index, name).package;
    const auto found = std::find_if(index.modules.begin(), index.modules.end(),
                                    [&](const auto &candidate) {
                                      return candidate.key == facts.moduleKey;
                                    });
    if (found == index.modules.end() || found->name != facts.module)
      throw std::runtime_error(std::string(name) + " has no module");
    return *found;
  };
  const auto &tool = containing("run_tool");
  check(tool.executable &&
            tool.targets == std::vector<std::string>{"also", "tool"} &&
            tool.units ==
                std::vector<std::string>{"sample-kit@1.2.3/src/tool.gti"},
        "a shared executable root lost a target");
  const auto &extra = containing("only_extra");
  const auto &library = containing("geo::second");
  check(extra.name == "extra" && library.name == "extra" && extra.executable &&
            !library.executable && extra.key != library.key,
        "a target and a module with one name are confused");
  std::vector<std::string> moduleKeys;
  for (const auto &candidate : index.modules)
    moduleKeys.push_back(candidate.key);
  std::sort(moduleKeys.begin(), moduleKeys.end());
  check(std::adjacent_find(moduleKeys.begin(), moduleKeys.end()) ==
            moduleKeys.end(),
        "module keys repeat");
  check(sample.units ==
            std::vector<std::string>{"sample-kit@1.2.3/src/api.gti"},
        "wrong module units");
  const auto &space = get(index, "geo");
  check(space.documentationMarkdown == "First half.\n\nSecond half.",
        "reopened namespace lost documentation");
  check(std::count_if(index.declarations.begin(), index.declarations.end(),
                      [](const auto &entry) {
                        return entry.qualifiedName == "geo";
                      }) == 1,
        "reopened namespace is listed twice");
  check(index.packages.size() == 2 && index.packages[0].selected &&
            index.packages[0].name == "sample-kit" &&
            index.packages[0].description == "Sample package." &&
            index.packages[0].license == "MIT" &&
            index.packages[0].readmeMarkdown ==
                "# Sample \xEF\xBF\xBD\xEF\xBF\xBD\n" &&
            index.packages[0].dependencies ==
                std::vector<std::string>{"helper@0.1.0"},
        "package metadata is incomplete");
  check(index.sources.size() == 5 &&
            std::all_of(index.sources.begin(), index.sources.end(),
                        [](const auto &source) {
                          return source.packageIdentity == "sample-kit@1.2.3" &&
                                 !source.text.empty();
                        }),
        "wrong source files");
}

void presentation(const DocumentationIndex &index) {
  presents(index, "Circle", "class Circle : public Base, public Drawable");
  presents(index, "Base::area", "virtual int32_t area()");
  presents(index, "Circle::area", "int32_t area() override");
  presents(index, "Circle::radius", "int32_t radius = 2");
  presents(index, "Circle::scaled",
           "Circle scaled(int32_t by = 1 + 1, std::string_view label = "
           "\"a > b\")");
  presents(index, "geo::answer", "constexpr int32_t answer = 40 + 2");
  presents(index, "Color::green", "green = 4");
  presents(index, "Color::blue", "blue");
  presents(index, "Command::translate", "translate(int32_t x, Color y)");
  presents(index, "make_tool", "helper::Tool make_tool(shared_value& value)");

  const std::string circle = get(index, "Circle").key;
  const std::string color = get(index, "Color").key;
  const auto &type = *get(index, "Circle").package;
  if (type.bases.size() != 2 || type.bases[0].text != "public Base")
    throw std::runtime_error("bases were lost");
  links(type.presentation, "Base", get(index, "Base").key);
  links(type.bases[1], "Drawable", get(index, "Drawable").key);
  links(get(index, "Circle::scaled").package->presentation, "Circle", circle);
  links(get(index, "Command::translate").package->presentation, "Color", color);
  links(get(index, "make_tool").package->presentation, "helper::Tool",
        get(index, "helper::Tool").key);
  check(get(index, "Circle::Nested").package->ownerKey == circle &&
            get(index, "Circle::unit").package->ownerKey == circle &&
            get(index, "Color::red").package->ownerKey == color &&
            get(index, "Command::translate::x").package->ownerKey ==
                get(index, "Command::translate").key,
        "wrong owners");
  const auto &answer = *get(index, "geo::answer").package;
  check(answer.constant && answer.value == "40 + 2", "constant value was lost");
  check(get(index, "Color::blue").package->value == "5",
        "implicit enumerator value was lost");
  const auto &area = *get(index, "Circle::area").package;
  check(area.overriding && get(index, "Base::area").package->virtualMember,
        "virtual facts were lost");
}

void concepts(const DocumentationIndex &index) {
  const auto &contract = *get(index, "measurable").package;
  check(contract.associatedTypes.size() == 1 &&
            contract.associatedTypes[0].text == "typename unit_type" &&
            contract.associatedTypes[0].documentationMarkdown == "The unit.",
        "associated types were lost");
  check(contract.operations.size() == 1 &&
            contract.operations[0].text == "unit_type measure(T& item)" &&
            contract.operations[0].documentationMarkdown == "Measures an item.",
        "concept operations were lost");
  if (index.conformances.size() != 1)
    throw std::runtime_error("wrong conformance count");
  const auto &block = index.conformances.front();
  check(block.presentation.text == "for concept measurable<Circle>" &&
            block.conceptKey == get(index, "measurable").key &&
            block.argumentKeys ==
                std::vector<std::string>{get(index, "Circle").key} &&
            block.documentationMarkdown == "Circles measure.",
        "wrong conformance '" + block.presentation.text + "'");
  links(block.presentation, "Circle", get(index, "Circle").key);
}

void packageIndex() {
  const TemporaryDirectory package;
  writePackage(package);
  const DocumentationIndex index = document(package.root, false, true);
  check(index.packageName == "sample-kit" && index.packageVersion == "1.2.3",
        "package identity was lost");
  visibility(index);
  modules(index);
  presentation(index);
  concepts(index);
  std::vector<std::string> keys;
  for (const auto &entry : index.declarations)
    keys.push_back(entry.key);
  std::sort(keys.begin(), keys.end());
  check(std::adjacent_find(keys.begin(), keys.end()) == keys.end(),
        "declaration keys repeat");

  const std::string json = lang::serializeDocumentationIndexJson(index);
  check(json.find("\"presentation\"") != std::string::npos &&
            json.find("\"conformances\"") != std::string::npos &&
            json.find("Runs the tool.") != std::string::npos &&
            json.find(package.root.string()) == std::string::npos &&
            json.find("this.secret") == std::string::npos,
        "package JSON lost facts, or published a path or source text");
  check(json == lang::serializeDocumentationIndexJson(
                    document(package.root, false, true)),
        "package JSON is not deterministic");

  const DocumentationIndex own = document(package.root, false, false);
  check(find(own, "helper::Tool") == nullptr && own.packages.size() == 1,
        "--no-deps kept a dependency");
  links(get(own, "make_tool").package->presentation, "helper::Tool", "");

  const DocumentationIndex all = document(package.root, true, true);
  check(get(all, "Circle::Hidden").package->access == "private" &&
            get(all, "Base::secret").package->access == "private" &&
            !get(all, "Internal").package->exported &&
            !get(all, "hidden_helper").package->exported &&
            get(all, "Circle").package->exported &&
            find(all, "unexported") == nullptr && all.conformances.size() == 2,
        "private index is wrong");
}

void failures() {
  const TemporaryDirectory package;
  package.write("gti.toml", "manifest-version = 1\n[package]\n"
                            "name = \"broken\"\nversion = \"1.0.0\"\n"
                            "[modules]\nmain = \"src/api.gti\"\n");
  package.write("src/api.gti",
                "export module main;\n\nexport int bad( { return 1; }\n");
  const auto result = lang::driver::documentPackage({.start = package.root});
  check(!result.index && !result.diagnostics.empty() &&
            result.diagnostics.front().primary.line == 3 &&
            result.sources.find(result.diagnostics.front().primary.source) !=
                nullptr,
        "a source error lost its location");
  for (const auto &diagnostic : result.diagnostics)
    for (const auto &related : diagnostic.related)
      check(related.span.source.find("__gti_documentation_consumer__") ==
                std::string::npos,
            "a note points into the synthetic consumer");
}

// Documentation reads declarations. A body is analyzed only when one needs it,
// and an ordinary analysis of the same source still checks every body.
void declarationsOnly() {
  const TemporaryDirectory package;
  package.write("gti.toml", "manifest-version = 1\n[package]\n"
                            "name = \"partial\"\nversion = \"1.0.0\"\n"
                            "[modules]\nmain = \"src/api.gti\"\n");
  constexpr std::string_view source =
      "export module main;\n"
      "constexpr int doubled(int value) { return value * 2; }\n"
      "export constexpr int size = doubled(4);\n"
      "static_assert(size == 8);\n"
      "export int unfinished() { return missing_name; }\n"
      "export struct Shape {\n  int side = size;\n"
      "  int area() { return missing_name; }\n};\n";
  package.write("src/api.gti", source);
  const DocumentationIndex index = document(package.root, false, true);
  (void)get(index, "unfinished");
  (void)get(index, "Shape::area");
  check(get(index, "size").package->value == "doubled(4)",
        "a constant that calls a function was lost");
  package.write("src/api.gti",
                std::string(source) + "static_assert(doubled(1) == 3);\n");
  check(!lang::driver::documentPackage({.start = package.root}).index,
        "a demanded constexpr body was not evaluated");

  const auto library =
      lang::driver::discoverToolchainLayout(nullptr).standardLibrary;
  lang::FrontendOptions options;
  options.stopAfter = lang::FrontendPhase::Semantics;
  const auto complete = lang::Frontend(options).analyze(
      package.root / "src/api.gti", std::string(source), {library.prelude}, {},
      {library.root});
  check(std::count_if(complete.diagnostics.begin(), complete.diagnostics.end(),
                      [](const auto &diagnostic) {
                        return diagnostic.message.find("missing_name") !=
                               std::string::npos;
                      }) == 2,
        "ordinary analysis skipped a body");
}

void siteWriter() {
  const TemporaryDirectory scratch;
  const fs::path site = scratch.root / "site";
  const auto write = [&](std::vector<lang::driver::DocumentationSiteFile> files,
                         bool defaultLocation = false) {
    return lang::driver::writeDocumentationSite(
        {.directory = site, .defaultLocation = defaultLocation},
        {.files = std::move(files)});
  };
  check(!write({{"index.html", "one"}, {"a/old.html", "old"}}),
        "first site was refused");
  scratch.write("site/a/mine.txt", "mine");
  check(!write({{"index.html", "two"}, {"b/new.html", "new"}}),
        "second site was refused");
  check(scratch.read("site/index.html") == "two" &&
            scratch.read("site/b/new.html") == "new" &&
            !fs::exists(site / "a/old.html") &&
            scratch.read("site/a/mine.txt") == "mine",
        "the site was not replaced");
  for (const auto &entry : fs::directory_iterator(site))
    check(entry.path().filename() != ".gti-doc-staging", "staging remains");

  // The manifest is input like any other: it cannot reach outside the site.
  scratch.write("outside.txt", "keep");
  scratch.write("elsewhere/target.html", "keep");
  fs::create_directory_symlink(scratch.root / "elsewhere", site / "link");
  scratch.write("site/.gti-doc-manifest",
                "gti-doc-manifest 1\n../outside.txt\n" +
                    (scratch.root / "outside.txt").string() +
                    "\nlink/target.html\nindex.html\nb/new.html\n");
  check(!write({{"index.html", "three"}}), "site after edit was refused");
  check(scratch.read("outside.txt") == "keep" &&
            scratch.read("elsewhere/target.html") == "keep" &&
            !fs::exists(site / "b"),
        "a manifest entry escaped, or a stale directory remains");
  check(write({{"link/target.html", "bad"}}).has_value() &&
            write({{"../outside.txt", "bad"}}).has_value() &&
            scratch.read("elsewhere/target.html") == "keep" &&
            scratch.read("outside.txt") == "keep",
        "a site file escaped");

  fs::remove_all(site);
  scratch.write("site/index.html", "mine");
  check(write({{"index.html", "x"}}).has_value() &&
            scratch.read("site/index.html") == "mine",
        "an unrecognized directory was overwritten");
  scratch.write("site/index.json", "{}");
  check(!write({{"index.html", "x"}}, true) &&
            scratch.read("site/index.json") == "{}",
        "earlier output blocks the default location");
  fs::remove_all(site);
  scratch.write("site/notes.txt", "mine");
  check(write({{"index.html", "x"}}, true).has_value(),
        "foreign files in the default location were accepted");
}

} // namespace

GTI_UNIT_TEST(package_documentation) {
  const auto standard =
      lang::serializeDocumentationIndexJson(DocumentationIndex{});
  check(standard ==
            "{\n  \"schema\": \"gti.documentation-index\",\n  \"version\": 1,\n"
            "  \"declarations\": [  ]\n}\n",
        "package fields changed the standard-library JSON");
  packageIndex();
  failures();
  declarationsOnly();
  siteWriter();
  return failed == 0 ? 0 : 1;
}
