#include "../../src/driver/doc_site_model.h"
#include "../../src/driver/doc_site_paths.h"
#include "gti/driver/documentation_html.h"
#include "unit_test.h"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace lang;
using namespace lang::driver;
using Kind = DocumentationKind;
using Status = DocLinkResult::Status;

int failures = 0;

void expect(bool condition, std::string_view what) {
  if (!condition) {
    std::cerr << "failed: " << what << '\n';
    ++failures;
  }
}

std::string lower(std::string value) {
  for (char &c : value)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

constexpr std::string_view app = "app@1.0.0";
constexpr std::string_view dep = "dep@2.0.0";

// Builds an index as the compiler does, one declaration at a time.
struct Fixture {
  DocumentationIndex index;

  Fixture() {
    index.packageName = "app";
    index.packageVersion = "1.0.0";
    index.packages = {{.identity = std::string(dep),
                       .name = "dep",
                       .version = "2.0.0",
                       .description = "A dependency.",
                       .license = {},
                       .readmeMarkdown = {},
                       .dependencies = {},
                       .selected = false},
                      {.identity = std::string(app),
                       .name = "app",
                       .version = "1.0.0",
                       .description = "Shapes & <areas>.",
                       .license = "MIT",
                       .readmeMarkdown =
                           "# app\n\nIntro.\n\n## Use\n\nSee [`Circle`].\n\n"
                           "And [`Missing`].\n\n"
                           "[guide](docs/guide.md) [licence](LICENSE) "
                           "[gone](#gone) ![logo](logo.png) [up](../x) "
                           "[line](./src/app.shapes.gti#L2) "
                           "[past](src/app.shapes.gti#L99) [use](#use)\n",
                       .dependencies = {std::string(dep), "gone@1.0.0"},
                       .selected = true}};
  }

  DocumentationDeclaration &add(Kind kind, std::string qualified,
                                std::string presented,
                                std::string module = "app.shapes",
                                std::string owner = {},
                                std::string_view package = app) {
    DocumentationDeclaration declaration;
    const auto separator = qualified.rfind("::");
    declaration.name = separator == std::string::npos
                           ? qualified
                           : qualified.substr(separator + 2);
    declaration.kind = kind;
    declaration.source.unit = std::string(package) + "/src/" + module + ".gti";
    declaration.source.start = index.declarations.size() * 10;
    declaration.source.end = declaration.source.start + 1;
    declaration.source.line = index.declarations.size() + 1;
    declaration.groupKey = declaration.source.unit + "|" +
                           std::string(documentationKindName(kind)) + "|" +
                           qualified;
    declaration.key = declaration.groupKey + "|" + presented;
    declaration.qualifiedName = std::move(qualified);
    declaration.signature = presented;
    DocumentationPackageFacts facts;
    facts.packageIdentity = package;
    facts.module = std::move(module);
    facts.ownerKey = std::move(owner);
    facts.presentation.text = std::move(presented);
    declaration.package = std::move(facts);
    index.declarations.push_back(std::move(declaration));
    return index.declarations.back();
  }
};

std::string file(const DocumentationSite &site, std::string_view path) {
  for (const DocumentationSiteFile &entry : site.files)
    if (entry.path == path)
      return entry.contents;
  std::cerr << "no page " << path << '\n';
  ++failures;
  return {};
}

bool contains(const std::string &text, std::string_view part) {
  return text.find(part) != std::string::npos;
}

std::vector<std::string> attributes(const std::string &html,
                                    std::string_view name) {
  const std::string opening = " " + std::string(name) + "=\"";
  std::vector<std::string> result;
  for (auto at = html.find(opening); at != std::string::npos;
       at = html.find(opening, at)) {
    at += opening.size();
    result.push_back(html.substr(at, html.find('"', at) - at));
  }
  return result;
}

std::string joined(std::string_view page, std::string_view link) {
  std::vector<std::string> parts;
  const auto append = [&](std::string_view path) {
    while (!path.empty()) {
      const auto slash = path.find('/');
      const std::string part(path.substr(0, slash));
      if (part == ".." && !parts.empty())
        parts.pop_back();
      else
        parts.push_back(part);
      if (slash == std::string_view::npos)
        break;
      path.remove_prefix(slash + 1);
    }
  };
  const auto slash = page.rfind('/');
  if (slash != std::string_view::npos)
    append(page.substr(0, slash));
  append(link);
  std::string result;
  for (const std::string &part : parts)
    result += (result.empty() ? "" : "/") + part;
  return result;
}

// Every internal link must reach a page and an id that exist.
void checkLinks(const DocumentationSite &site) {
  std::map<std::string, std::set<std::string>> ids;
  std::set<std::string> folded;
  for (const DocumentationSiteFile &entry : site.files) {
    expect(folded.insert(lower(entry.path)).second,
           "distinct file " + entry.path);
    auto &known = ids[entry.path];
    if (entry.path.ends_with(".html"))
      for (const std::string &id : attributes(entry.contents, "id"))
        expect(known.insert(id).second, entry.path + ": id " + id);
  }
  expect(std::is_sorted(
             site.files.begin(), site.files.end(),
             [](const auto &a, const auto &b) { return a.path < b.path; }),
         "sorted files");
  for (const DocumentationSiteFile &entry : site.files) {
    if (!entry.path.ends_with(".html"))
      continue;
    for (const std::string &link : attributes(entry.contents, "href")) {
      if (link.starts_with("https://"))
        continue;
      const auto hash = link.find('#');
      const std::string path = link.substr(0, hash);
      const std::string target =
          path.empty() ? entry.path : joined(entry.path, path);
      if (!ids.contains(target)) {
        expect(false, entry.path + " links to missing " + link);
      } else if (hash != std::string::npos) {
        expect(ids[target].contains(link.substr(hash + 1)),
               entry.path + " links to missing anchor " + link);
      }
    }
  }
}

} // namespace

GTI_UNIT_TEST(documentation_site_paths) {
  const std::string longName(300, 'a');
  std::vector<std::string> raw{"Button",
                               "button",
                               "BUTTON",
                               "bUTTON",
                               "Button-1",
                               "button-1",
                               "BUTTON-3f",
                               "con",
                               "CON",
                               "con-",
                               "Con.txt",
                               "nul",
                               "com1",
                               "lpt9.gti",
                               "index",
                               "index.html",
                               "all",
                               "static",
                               "",
                               "-",
                               ".",
                               "..",
                               "...",
                               "-2e",
                               "a/b",
                               "a-2fb",
                               "a\\b",
                               "a b",
                               "a%20b",
                               "a?b#c",
                               "\xC3\xA9",
                               "e\xCC\x81",
                               "-c3-a9",
                               "\xFF",
                               "a:b",
                               "operator==",
                               "operator()",
                               "<script>",
                               "\"quote\"",
                               longName,
                               longName + "b",
                               longName + "B",
                               std::string(300, 'A'),
                               std::string("nul\0byte", 8)};
  // Names that look like generated ones, over two rounds.
  for (int round = 0; round < 2; ++round) {
    SitePaths generated;
    std::vector<SitePaths::Id> ids;
    for (const std::string &name : raw)
      ids.push_back(generated.file(SitePaths::root, name, "", name, ""));
    generated.assign();
    std::set<std::string> known(raw.begin(), raw.end());
    for (const SitePaths::Id id : ids)
      if (known.insert(generated.path(id)).second)
        raw.push_back(generated.path(id));
  }

  const auto assign = [&](bool reversed) {
    SitePaths paths;
    paths.fixed(SitePaths::root, "index.html");
    paths.fixed(SitePaths::root, "static");
    std::vector<std::string> names = raw;
    if (reversed)
      std::reverse(names.begin(), names.end());
    std::map<std::string, SitePaths::Id> ids;
    for (const std::string &name : names) {
      ids["dir " + name] = paths.directory(SitePaths::root, name, name);
      ids["page " + name] = paths.file(SitePaths::root, name, "", name);
      ids["bare " + name] =
          paths.file(SitePaths::root, "bare" + name, "", name, "");
      // The same spelling twice, as for two private types of one name.
      ids["twin " + name] =
          paths.file(SitePaths::root, "twin" + name, "", name);
      ids["child " + name] = paths.file(ids["dir " + name], name, "fn.", name);
    }
    paths.assign();
    std::map<std::string, std::string> result;
    for (const auto &[label, id] : ids)
      result[label] = paths.path(id);
    return result;
  };
  const auto forward = assign(false);
  expect(forward == assign(true), "independent of registration order");
  std::set<std::string> used{"index.html", "static"};
  for (const auto &[label, path] : forward) {
    expect(used.insert(lower(path)).second, "distinct path for " + label);
    std::string_view rest = path;
    while (!rest.empty()) {
      const auto slash = rest.find('/');
      const std::string part = lower(std::string(rest.substr(0, slash)));
      const std::string base = part.substr(0, part.find('.'));
      expect(!part.empty() && part != "." && part != ".." &&
                 part.back() != '.' && part.size() <= 200,
             "usable component in " + path);
      expect(base != "con" && base != "nul" && base != "com1" && base != "lpt9",
             "device name in " + path);
      expect(std::all_of(part.begin(), part.end(),
                         [](unsigned char c) {
                           return c < 0x80U &&
                                  (std::isalnum(c) != 0 || c == '_' ||
                                   c == '.' || c == '-');
                         }),
             "portable characters in " + path);
      if (slash == std::string_view::npos)
        break;
      rest.remove_prefix(slash + 1);
    }
  }

  SitePaths plain;
  const auto upper = plain.file(SitePaths::root, "Button", "fn.", "Button");
  const auto lowerCase = plain.file(SitePaths::root, "button", "fn.", "button");
  const auto alone = plain.file(SitePaths::root, "Card", "fn.", "Card");
  plain.assign();
  expect(plain.path(upper) == "fn.Button-8.html", "capital mask");
  expect(plain.path(lowerCase) == "fn.button.html",
         "lower case keeps its name");
  expect(plain.path(alone) == "fn.Card.html", "undisputed name");

  expect(relativeHref("a/b/c.html", "a/d/e.html", "x y") == "../d/e.html#x%20y",
         "relative link");
  expect(relativeHref("a/b.html", "a/b.html", "x") == "#x", "same page");
  expect(relativeHref("a/b.html", "a/b.html") == "b.html", "page itself");
  expect(relativeHref("index.html", "ab/c.html") == "ab/c.html", "from root");
  expect(relativeHref("ab/c.html", "a/c.html") == "../a/c.html",
         "no shared directory");
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(documentation_site_pages) {
  Fixture fixture;
  DocumentationIndex &index = fixture.index;
  const std::string shape =
      fixture.add(Kind::Interface, "ui::Shape", "interface Shape").key;
  auto &area = fixture.add(Kind::Method, "ui::Shape::area",
                           "virtual int32_t area() = 0", "app.shapes", shape);
  area.documentationMarkdown = "The area, as [`Self::area`] says.";
  const std::string areaKey = area.key;
  auto &circle =
      fixture.add(Kind::Struct, "ui::Circle", "struct Circle : public Shape");
  circle.documentationMarkdown = "A circle.\n\n# Example\n\nText.";
  circle.package->bases = {{"public ui::Shape", {{7, 9, shape}}}};
  circle.package->presentation.references = {{23, 5, shape}};
  circle.package->hiddenMembers = true;
  const std::string circleKey = circle.key;
  auto &overriding =
      fixture.add(Kind::Method, "ui::Circle::area", "int32_t area() override",
                  "app.shapes", circleKey);
  overriding.package->overriding = true;
  fixture.add(Kind::Constructor, "ui::Circle::Circle", "Circle()", "app.shapes",
              circleKey);
  fixture.add(Kind::Constructor, "ui::Circle::Circle", "Circle(int32_t radius)",
              "app.shapes", circleKey);
  fixture.add(Kind::Field, "ui::Circle::zeta", "int32_t zeta = 1", "app.shapes",
              circleKey);
  auto &secret = fixture.add(Kind::Field, "ui::Circle::alpha", "int32_t alpha",
                             "app.shapes", circleKey);
  secret.package->access = "private";
  secret.package->exported = false;
  fixture.add(Kind::Struct, "ui::Circle::Part", "struct Part", "app.shapes",
              circleKey);
  fixture.add(Kind::Function, "ui::internal", "void internal()")
      .package->exported = false;
  const std::string event =
      fixture.add(Kind::Enum, "ui::Event", "enum class Event").key;
  const std::string click = fixture
                                .add(Kind::Enumerator, "ui::Event::Click",
                                     "Click(int32_t x)", "app.shapes", event)
                                .key;
  fixture.add(Kind::Field, "ui::Event::Click::x", "int32_t x", "app.shapes",
              click);
  fixture.add(Kind::Function, "ui::Button", "void Button(ui::Circle circle)")
      .package->presentation.references = {{12, 10, circleKey}};
  fixture.add(Kind::Function, "ui::button", "void button()", "app.more");
  fixture.add(Kind::Function, "ui::button", "void button(int32_t x)",
              "app.shapes");
  auto &same = fixture.add(Kind::Operator, "ui::operator==",
                           "bool operator==(ui::Circle a, ui::Circle b)");
  same.package->presentation.references = {{16, 10, circleKey},
                                           {30, 10, circleKey}};
  auto &measurable =
      fixture.add(Kind::Concept, "ui::measurable", "concept measurable<T>");
  measurable.package->associatedTypes = {{"typename unit_type", {}}};
  measurable.package->operations = {
      {"unit_type measure(T& item)", {}, "Measure one item."}};
  const std::string conceptKey = measurable.key;
  fixture.add(Kind::GlobalVariable, "limit", "constexpr int32_t limit = 3")
      .package->constant = true;
  const std::string outer =
      fixture.add(Kind::Struct, "Outer", "struct Outer").key;
  fixture.add(Kind::Struct, "Outer::Inner", "struct Inner", "app.shapes",
              outer);
  fixture.add(Kind::Function, "far::deep::go", "void go()");
  // Reopens the dependency's namespace without adding to it.
  fixture.add(Kind::Namespace, "dep", "namespace dep");
  fixture.add(Kind::Namespace, "ui", "namespace ui");
  fixture.add(Kind::Namespace, "ui", "namespace ui", "app.more");
  const std::string part = fixture
                               .add(Kind::Struct, "dep::Engine",
                                    "struct Engine", "dep.engine", {}, dep)
                               .key;
  index.conformances = {
      {.packageIdentity = std::string(app),
       .module = "app.shapes",
       .conceptKey = conceptKey,
       .argumentKeys = {circleKey, part},
       .presentation = {"for measurable<ui::Circle>",
                        {{4, 10, conceptKey}, {15, 10, circleKey}}},
       .documentationMarkdown = "Measures.",
       .source = {.unit = std::string(app) + "/src/app.shapes.gti",
                  .line = 2,
                  .start = 0,
                  .end = 0}}};
  index.modules = {{.packageIdentity = std::string(app),
                    .name = "app",
                    .importName = "app",
                    .units = {std::string(app) + "/src/app.gti"},
                    .documentationMarkdown = "Everything.",
                    .reexports = {"app.shapes", "app.unknown"},
                    .executable = false}};
  index.sources = {{.unit = std::string(app) + "/src/app.shapes.gti",
                    .packageIdentity = std::string(app),
                    .relativePath = "src/app.shapes.gti",
                    .text = "one\ntwo </span>\nthree\n"},
                   {.unit = std::string(dep) + "/src/dep.engine.gti",
                    .packageIdentity = std::string(dep),
                    .relativePath = "src/dep.engine.gti",
                    .text = "private\n"}};

  const DocumentationSite site = renderDocumentationSite(index);
  checkLinks(site);

  const std::string home = file(site, "index.html");
  expect(contains(home, "Shapes &amp; &lt;areas&gt;."), "description");
  expect(contains(home, "Licence MIT") && contains(home, "Version 1.0.0"),
         "package facts");
  expect(contains(home, "id=\"readme.use\"") && !contains(home, ">app</h2>"),
         "readme without its own title");
  expect(contains(home, "<p>guide licence gone logo up <a href=\"src/app/src/"
                        "app.shapes.gti.html#L2\">line</a> <a href=\"src/app/"
                        "src/app.shapes.gti.html\">past</a> <a href=\""
                        "#readme.use\">use</a></p>"),
         "readme links");
  const auto readme = home.find("<h2 id=\"readme\"");
  const auto modules = home.find("<h2 id=\"modules\"");
  const auto spaces = home.find("<h2 id=\"namespaces\"");
  expect(home.find("Shapes &amp;") < readme && readme < modules &&
             modules < spaces && spaces < home.find("<h2 id=\"dependencies\""),
         "landing page order");
  expect(contains(home, "href=\"dep/index.html\"") &&
             contains(home, "gone@1.0.0"),
         "dependencies");
  expect(!contains(home, ">dep</a></dt><dd></dd>"), "reopened namespace");
  expect(contains(home, "id=\"constants\""), "global declarations");

  expect(contains(home, "struct.Outer.html") && !contains(home, "Outer.Inner"),
         "nested types belong to their type");
  expect(contains(home, "far/index.html\">far</a></dt><dd>1 namespace</dd>"),
         "namespace of namespaces");

  const std::string page = file(site, "app/ui/struct.Circle.html");
  const auto before = [&](std::string_view first, std::string_view second) {
    const auto a = page.find(first), b = page.find(second);
    expect(a != std::string::npos && b != std::string::npos && a < b,
           std::string(first) + " before " + std::string(second));
  };
  before("class=\"decl\"", "A circle.");
  before("A circle.", "id=\"fields\"");
  before("id=\"field.zeta\"", "id=\"field.alpha\"");
  before("id=\"fields\"", "id=\"constructors\"");
  before("id=\"constructors\"", "id=\"methods\"");
  before("id=\"nested-types\"", "id=\"bases\"");
  expect(contains(page, "// private members not shown"), "hidden members");
  expect(contains(page, "<span class=\"tok-keyword\">private</span>:") &&
             contains(page, "<span class=\"badge\">private</span>"),
         "access labels");
  expect(contains(page, "id=\"constructor.Circle-2\""), "constructor overload");
  expect(contains(page, "Documentation from <a href=\"interface.Shape.html"
                        "#method.area\">Shape::area</a>") &&
             contains(page, "The area, as"),
         "inherited documentation");
  expect(contains(page, "Implements") && contains(page, "Conformances"),
         "relations");
  expect(contains(page, "<code>import app;</code>"), "re-exported import");
  expect(contains(page, "href=\"struct.Circle.Part.html\""), "nested type");
  expect(contains(page, "id=\"doc.example\"") &&
             contains(page, "href=\"#doc.example\""),
         "documentation heading in the sidebar");
  expect(contains(file(site, "app/ui/interface.Shape.html"), "Implemented by"),
         "implementors of an interface");

  const std::string concepts = file(site, "app/ui/concept.measurable.html");
  expect(contains(concepts, "Associated types") &&
             contains(concepts, "Operations") &&
             contains(concepts, "Measure one item.") &&
             contains(concepts, "Implementors") &&
             contains(concepts, "Measures."),
         "concept page");
  expect(contains(file(site, "dep/dep/struct.Engine.html"), "Conformances"),
         "conformance across packages");
  expect(contains(file(site, "app/ui/enum.Event.html"),
                  "id=\"enumerator.Click.field.x\""),
         "payload field");
  const std::string button = file(site, "app/ui/fn.Button-8.html");
  expect(contains(button, "<span class=\"name\">Button</span>") &&
             contains(button, "href=\"struct.Circle.html\""),
         "presented declaration");
  expect(contains(file(site, "app/ui/fn.button.html"), "id=\"overload-2\""),
         "overloads of two units on one page");
  expect(contains(file(site, "app/ui/fn.internal.html"),
                  "<span class=\"badge\">not exported</span>"),
         "internal declaration");
  file(site, "app/ui/operator.operator-eq.html");
  file(site, "app/module.app.shapes.html");
  const std::string module = file(site, "app/module.app.html");
  expect(module.find("Everything.") < module.find("id=\"reexports\""),
         "module documentation comes first");
  file(site, "app/all.html");
  const std::string source = file(site, "src/app/src/app.shapes.gti.html");
  expect(contains(source, "id=\"L2\"") && !contains(source, "two </span>"),
         "source page");
  for (const DocumentationSiteFile &entry : site.files)
    expect(!entry.path.starts_with("src/dep"), "dependency source");

  const std::string search = file(site, "search-index.js");
  expect(search.starts_with("window.GTI_DOC_INDEX={\"packages\":[\"app\"") &&
             contains(search, "\"enumerator.Click.field.x\""),
         "search index");

  expect(site.warnings.size() == 1 &&
             site.warnings[0].unit == std::string(app) + "/README.md" &&
             site.warnings[0].line == 9 &&
             contains(site.warnings[0].message, "Missing"),
         "readme warning");

  // The result depends on the index only, not on the order of its entries.
  std::reverse(index.declarations.begin(), index.declarations.end());
  const DocumentationSite again = renderDocumentationSite(index);
  expect(again.files.size() == site.files.size(), "same pages");
  for (std::size_t i = 0; i < std::min(again.files.size(), site.files.size());
       ++i)
    expect(again.files[i].path == site.files[i].path &&
               again.files[i].contents == site.files[i].contents,
           "same contents of " + site.files[i].path);
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(documentation_site_untrusted) {
  Fixture fixture;
  const std::string hostile = "</script><img src=x onerror=alert(1)>\"'&";
  auto &type = fixture.add(Kind::Struct, "a::" + hostile, "struct " + hostile);
  type.documentationMarkdown = hostile;
  type.package->access = hostile;
  type.package->bases = {{hostile, {{500, 900, "no such key"}}}};
  type.package->presentation.references = {{3, 900000, type.key}, {900, 1, ""}};
  const std::string key = type.key;
  type.package->ownerKey = key; // its own owner
  auto &first = fixture.add(Kind::Struct, "First", "struct First", "m", "x");
  const std::string firstKey = first.key;
  auto &second =
      fixture.add(Kind::Struct, "Second", "struct Second", "m", firstKey);
  const std::string secondKey = second.key;
  fixture.index.declarations[1].package->ownerKey = secondKey;
  fixture.add(Kind::Field, "lost", "int32_t lost", hostile, "unknown owner");
  fixture.index.packages[1].readmeMarkdown = hostile;
  fixture.index.packages[1].license = hostile;
  fixture.index.packages[0].name = "static";
  fixture.index.modules = {{.packageIdentity = std::string(app),
                            .name = hostile,
                            .importName = hostile,
                            .units = {},
                            .documentationMarkdown = hostile,
                            .reexports = {hostile},
                            .executable = true}};
  fixture.index.sources = {{.unit = std::string(app) + "/../../x",
                            .packageIdentity = std::string(app),
                            .relativePath = "../../" + hostile,
                            .text = hostile}};
  const DocumentationSite site = renderDocumentationSite(fixture.index);
  checkLinks(site);
  for (const DocumentationSiteFile &entry : site.files) {
    expect(!contains(entry.path, ".."), "contained path " + entry.path);
    if (!entry.path.starts_with("static/"))
      expect(!contains(entry.contents, "<img") &&
                 !contains(entry.contents, "\"'&\""),
             "escaped text in " + entry.path);
  }

  // Without package facts the site still renders, from units and signatures.
  Fixture bare;
  bare.index.packages.clear();
  bare.add(Kind::Struct, "ui::Circle", "struct ui::Circle");
  bare.add(Kind::Field, "ui::Circle::radius", "int32_t radius")
      .ownerQualifiedName = "ui::Circle";
  for (DocumentationDeclaration &declaration : bare.index.declarations)
    declaration.package.reset();
  const DocumentationSite plain = renderDocumentationSite(bare.index);
  checkLinks(plain);
  expect(
      contains(file(plain, "app/ui/struct.Circle.html"), "id=\"field.radius\""),
      "members without facts");
  const DocumentationSite empty = renderDocumentationSite({});
  checkLinks(empty);
  file(empty, "index.html");
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(documentation_site_scaling) {
  // A page must not grow with the project it belongs to.
  const auto largest = [](std::size_t count) {
    Fixture fixture;
    for (std::size_t i = 0; i < count; ++i) {
      const std::string name = "item" + std::to_string(i);
      fixture.add(Kind::Function, "a::" + name, "void " + name + "()",
                  "m" + std::to_string(i % 200));
      fixture.add(Kind::Struct, "n" + std::to_string(i) + "::S", "struct S",
                  "large");
    }
    std::size_t result = 0;
    const DocumentationSite site = renderDocumentationSite(fixture.index);
    for (const DocumentationSiteFile &entry : site.files)
      if (contains(entry.path, "/fn.") || contains(entry.path, "/struct."))
        result = std::max(result, entry.contents.size());
    return result;
  };
  const std::size_t small = largest(200), large = largest(2000);
  expect(large < small + 600, "item page of " + std::to_string(large) +
                                  " bytes, was " + std::to_string(small));
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(documentation_site_links) {
  Fixture fixture;
  fixture.add(Kind::Struct, "ui::Button", "struct Button", "app.button");
  const std::string button = fixture.index.declarations.back().key;
  fixture.add(Kind::Constructor, "ui::Button::Button", "Button()", "app.button",
              button);
  fixture.add(Kind::Method, "ui::Button::click", "void click()", "app.button",
              button);
  fixture.add(Kind::Method, "ui::Button::click", "void click(int32_t x)",
              "app.button", button);
  fixture.add(Kind::Field, "ui::Button::size", "int32_t size", "app.button",
              button);
  fixture.add(Kind::Function, "ui::size", "int32_t size()", "app.button");
  fixture.add(Kind::Struct, "Size", "struct Size", "app.button");
  fixture.add(Kind::Struct, "ui::detail::Row", "struct Row", "app.button");
  fixture.add(Kind::Struct, "other::Row", "struct Row", "app.other");
  fixture.add(Kind::Struct, "third::Row", "struct Row", "app.third");
  fixture.add(Kind::Struct, "ui::Twin", "struct Twin", "app.button");
  fixture.add(Kind::Function, "ui::Twin", "void Twin()", "app.button");
  fixture.add(Kind::Struct, "dep::Button", "struct Button", "dep.main", {},
              dep);
  fixture.add(Kind::Struct, "dep::Engine", "struct Engine", "dep.main", {},
              dep);
  const DocSiteModel model(fixture.index);
  const std::size_t inButton = model.items[model.itemOf(button)].module;

  const auto check = [&](std::string_view path, std::string_view title,
                         DocLinkKind kind = DocLinkKind::Any,
                         DocScope scope = {}) {
    if (scope.name.empty())
      scope = {.name = "ui::Button",
               .selfType = "ui::Button",
               .package = 0,
               .module = 0};
    scope.module = scope.module == noDocEntry ? noDocEntry : inButton;
    const DocResolution found = model.resolve({path, kind}, scope);
    expect(found.title == title, std::string(path) + " is '" + found.title +
                                     "', not '" + std::string(title) + "'");
    return found;
  };
  check("click", "method ui::Button::click");
  check("size", "field ui::Button::size");
  check("size", "function ui::size", DocLinkKind::Function);
  check("Button", "struct ui::Button");
  check("Button::Button", "constructor ui::Button::Button");
  check("Self::click", "method ui::Button::click");
  check("Self::nothing", "");
  check("::Size", "struct Size");
  check("::Button", "");
  check("Size", "struct Size");
  // The declaration's module comes before the rest of its package.
  check("Row", "struct ui::detail::Row");
  check("Engine", "struct dep::Engine");
  check("dep::Button", "struct dep::Button");
  check("app.other", "module app.other", DocLinkKind::Module);
  check("ui", "namespace ui");
  check("absent", "");
  const DocScope outside{
      .name = "elsewhere", .selfType = {}, .package = 0, .module = noDocEntry};
  check("click", "", DocLinkKind::Any, outside);
  check("Button::click", "method ui::Button::click", DocLinkKind::Any, outside);
  const DocResolution rows = check("Row", "", DocLinkKind::Any, outside);
  expect(rows.status == Status::Ambiguous && rows.candidates.size() == 3,
         "ambiguous rows");
  const DocResolution twins = check("Twin", "");
  expect(twins.status == Status::Ambiguous &&
             twins.candidates ==
                 std::vector<std::string>{"fn@ui::Twin", "type@ui::Twin"},
         "candidates name a disambiguator");
  check("Twin", "struct ui::Twin", DocLinkKind::Type);
  return failures == 0 ? 0 : 1;
}

GTI_UNIT_TEST(documentation_site_executables) {
  Fixture fixture;
  DocumentationIndex &index = fixture.index;
  const std::string library = std::string(app) + "/src/lib.gti";
  const auto place = [&](DocumentationDeclaration &declaration,
                         std::string unit) -> DocumentationDeclaration & {
    declaration.source.unit = unit;
    declaration.package->moduleKey = unit;
    declaration.key = unit + "|" + declaration.key;
    return declaration;
  };
  index.modules = {{.key = library,
                    .packageIdentity = std::string(app),
                    .name = "tool",
                    .importName = "app",
                    .units = {library}}};
  // Two programs, one named like the library's module.
  for (const std::string name : {"tool", "other"}) {
    const std::string unit = std::string(app) + "/src/" + name + "_main.gti";
    index.modules.push_back({.key = unit,
                             .packageIdentity = std::string(app),
                             .name = name,
                             .importName = {},
                             .units = {unit},
                             .documentationMarkdown = {},
                             .reexports = {},
                             .executable = true,
                             .targets = {name}});
    place(fixture.add(Kind::Function, "main", "int32_t main()", name), unit)
        .documentationMarkdown = "Start " + name + " with [`Config`].";
    place(fixture.add(Kind::Struct, "Config", "struct Config", name), unit);
    // Without a module identity the listed unit decides.
    auto &helper =
        place(fixture.add(Kind::Function, "ui::help", "void help()", ""), unit);
    helper.package->moduleKey.clear();
  }
  place(fixture.add(Kind::Struct, "Config", "struct Config", "tool"), library)
      .documentationMarkdown = "For the library, not [`main`].";
  for (const std::string name :
       {"Widget", "alt::Widget", "geo::Widget", "geo::inner::Widget"})
    place(fixture.add(Kind::Struct, name, "struct Widget", "tool"), library);

  const DocumentationSite site = renderDocumentationSite(index);
  checkLinks(site);
  const std::string home = file(site, "index.html");
  expect(contains(home, "id=\"executables\"") &&
             contains(home, "href=\"app/executable.tool/index.html\"") &&
             contains(home, "href=\"app/executable.other/index.html\""),
         "executables on the landing page");
  const auto section =
      home.substr(home.find("id=\"structs\""), home.find("id=\"executables\"") -
                                                   home.find("id=\"structs\""));
  expect(contains(section, "app/struct.Config.html") &&
             !contains(section, "executable."),
         "library tables without an executable's declarations");
  expect(!contains(home, "id=\"functions\"") &&
             !contains(home, "href=\"app/ui/"),
         "no executable functions or namespaces in the library");
  std::size_t modules = 0;
  for (const DocumentationSiteFile &entry : site.files)
    modules += entry.path.starts_with("app/module.") ? 1 : 0;
  expect(modules == 1, "no module invented for an executable's file");

  const std::string tool = file(site, "app/executable.tool/index.html");
  expect(contains(tool, "Executable</span> tool") &&
             contains(tool, "fn.main.html") &&
             contains(tool, "struct.Config.html") &&
             contains(tool, "ui/fn.help.html"),
         "an executable's page lists its declarations");
  const std::string main = file(site, "app/executable.tool/fn.main.html");
  expect(contains(main, "Start tool") && !contains(main, "Start other") &&
             contains(main, "href=\"struct.Config.html\" title=") &&
             contains(main, "In executable"),
         "each executable has its own main and Config");
  expect(contains(file(site, "app/struct.Config.html"), "In module"),
         "library Config");
  expect(contains(file(site, "app/all.html"),
                  "href=\"executable.other/fn.main.html\">main</a> "
                  "<span class=\"n\">other</span>"),
         "all items name the executable");
  expect(contains(file(site, "search-index.js"), "[\"\",0,\"tool\"]"),
         "search names the executable");

  const std::string widget = file(site, "app/geo/inner/struct.Widget.html");
  const std::string sidebar = widget.substr(widget.find("In module"));
  for (const std::string_view name :
       {">Widget</a>", ">alt::Widget</a>", ">geo::Widget</a>",
        ">geo::inner::Widget</a>"})
    expect(
        contains(sidebar, std::string("</span>") + std::string(name.substr(1))),
        "sidebar tells apart " + std::string(name));
  return failures == 0 ? 0 : 1;
}
