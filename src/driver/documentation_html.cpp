#include "gti/driver/documentation_html.h"

#include "doc_site_assets.h"
#include "doc_site_model.h"

#include "gti/driver/doc_markdown.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

namespace lang::driver {
namespace {

using Declaration = DocumentationDeclaration;
using Kind = DocumentationKind;

// Sidebars list a window of their neighbours, so that the size of a page does
// not depend on the size of the project.
constexpr std::size_t sidebarWindow = 40;
constexpr std::size_t foldedMembers = 12;
constexpr std::size_t wrapColumn = 80;
constexpr std::size_t summaryBytes = 160;

struct Section {
  Kind kind;
  std::string_view id;
  std::string_view title;
};

constexpr std::array<Section, 17> pageSections{{
    {Kind::Macro, "macros", "Macros"},
    {Kind::Concept, "concepts", "Concepts"},
    {Kind::Interface, "interfaces", "Interfaces"},
    {Kind::Class, "classes", "Classes"},
    {Kind::Struct, "structs", "Structs"},
    {Kind::Union, "unions", "Unions"},
    {Kind::Enum, "enums", "Enums"},
    {Kind::TypeAlias, "types", "Type aliases"},
    {Kind::Function, "functions", "Functions"},
    {Kind::Operator, "operators", "Operators"},
    {Kind::GlobalVariable, "constants", "Constants and variables"},
    {Kind::NamespaceAlias, "aliases", "Namespace aliases"},
    // Members whose type is not part of the index.
    {Kind::Constructor, "constructors", "Constructors"},
    {Kind::Destructor, "destructors", "Destructors"},
    {Kind::Method, "methods", "Methods"},
    {Kind::Field, "fields", "Fields"},
    {Kind::Enumerator, "enumerators", "Enumerators"},
}};

std::string_view cssClass(Kind kind) {
  switch (kind) {
  case Kind::Function:
  case Kind::Macro:
  case Kind::Method:
  case Kind::Operator:
  case Kind::Constructor:
  case Kind::Destructor:
    return "func";
  case Kind::GlobalVariable:
  case Kind::Enumerator:
  case Kind::Field:
    return "const";
  case Kind::Namespace:
  case Kind::NamespaceAlias:
    return "space";
  case Kind::Concept:
  case Kind::TypeAlias:
  case Kind::Class:
  case Kind::Struct:
  case Kind::Interface:
  case Kind::Union:
  case Kind::Enum:
    break;
  }
  return "type";
}

std::string capitalized(std::string_view word) {
  std::string result(word);
  if (!result.empty())
    result[0] =
        static_cast<char>(std::toupper(static_cast<unsigned char>(result[0])));
  return result;
}

std::string lowered(std::string_view value) {
  std::string result(value);
  for (char &c : result)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return result;
}

std::string counted(std::size_t count, std::string_view one,
                    std::string_view many) {
  return std::to_string(count) + " " + std::string(count == 1 ? one : many);
}

std::string jsonString(std::string_view value) {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string result = "\"";
  for (const char c : value) {
    const auto byte = static_cast<unsigned char>(c);
    if (c == '"' || c == '\\') {
      result += '\\';
      result += c;
    } else if (byte < 0x20U) {
      result += "\\u00";
      result += digits[byte >> 4U];
      result += digits[byte & 0xfU];
    } else {
      result += c;
    }
  }
  return result + '"';
}

std::string limited(std::string_view value, std::size_t bytes) {
  if (value.size() <= bytes)
    return std::string(value);
  while (bytes != 0 &&
         (static_cast<unsigned char>(value[bytes]) & 0xc0U) == 0x80U)
    --bytes;
  return std::string(value.substr(0, bytes)) + "\xE2\x80\xA6";
}

bool isWordCharacter(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' ||
         static_cast<unsigned char>(c) >= 0x80U;
}

// The text shown for a declaration. Without package facts this is the
// canonical signature with the declared name shortened, and without links.
DocumentationText presentation(const Declaration &declaration) {
  if (declaration.package && !declaration.package->presentation.text.empty())
    return declaration.package->presentation;
  std::string text = declaration.signature.value_or(
      std::string(documentationKindName(declaration.kind)) + " " +
      declaration.qualifiedName);
  const std::string &qualified = declaration.qualifiedName;
  if (qualified != declaration.name) {
    const auto at = text.find(qualified);
    if (at != std::string::npos && qualified.ends_with(declaration.name))
      text.replace(at, qualified.size(), declaration.name);
  }
  return {std::move(text), {}};
}

// Where the declared name stands in its presentation.
std::size_t declaredName(const DocumentationText &shown,
                         std::string_view name) {
  if (name.empty())
    return std::string::npos;
  std::size_t fallback = std::string::npos;
  for (std::size_t at = shown.text.find(name); at != std::string::npos;
       at = shown.text.find(name, at + 1)) {
    const std::size_t end = at + name.size();
    if ((at != 0 &&
         (isWordCharacter(shown.text[at - 1]) || shown.text[at - 1] == ':') &&
         isWordCharacter(name.front())) ||
        (end < shown.text.size() && isWordCharacter(shown.text[end]) &&
         isWordCharacter(name.back())) ||
        std::any_of(shown.references.begin(), shown.references.end(),
                    [&](const DocumentationReference &reference) {
                      return at < reference.offset + reference.length &&
                             reference.offset < end;
                    }))
      continue;
    if (end < shown.text.size() &&
        (shown.text[end] == '(' || shown.text[end] == '<'))
      return at;
    if (fallback == std::string::npos)
      fallback = at;
  }
  return fallback;
}

// Breaks an overlong signature before each parameter and its requirements.
DocumentationText wrapped(DocumentationText shown, std::string_view name) {
  const std::string &text = shown.text;
  if (text.size() <= wrapColumn || text.find('\n') != std::string::npos)
    return shown;
  struct Break {
    std::size_t at; // the blank or parenthesis position
    std::size_t skipped;
    std::string_view inserted;
  };
  std::vector<Break> breaks;
  const std::size_t start = declaredName(shown, name);
  std::size_t open = std::string::npos;
  if (start != std::string::npos) {
    int angle = 0;
    for (std::size_t i = start + name.size(); i < text.size(); ++i) {
      if (text[i] == '<')
        ++angle;
      else if (text[i] == '>')
        --angle;
      else if (text[i] == '(' && angle == 0) {
        open = i;
        break;
      }
    }
  }
  std::size_t tail = open == std::string::npos ? 0 : open;
  if (open != std::string::npos) {
    std::vector<Break> commas;
    int depth = 0;
    char quote = 0;
    for (std::size_t i = open; i < text.size(); ++i) {
      const char c = text[i];
      if (quote != 0) {
        if (c == '\\')
          ++i;
        else if (c == quote)
          quote = 0;
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '(' || c == '[' || c == '{' || c == '<') {
        ++depth;
      } else if (c == ')' || c == ']' || c == '}' ||
                 (c == '>' && text[i - 1] != '-')) {
        if (--depth == 0 && c == ')') {
          tail = i;
          break;
        }
      } else if (c == ',' && depth == 1 && i + 1 < text.size() &&
                 text[i + 1] == ' ') {
        commas.push_back({i + 1, 1, "\n    "});
      }
    }
    if (!commas.empty() && tail > open) {
      breaks.push_back({open + 1, 0, "\n    "});
      breaks.insert(breaks.end(), commas.begin(), commas.end());
      breaks.push_back({tail, 0, "\n"});
    }
  }
  if (const auto at = text.find(" requires ", tail); at != std::string::npos) {
    breaks.push_back({at, 1, "\n    "});
    for (auto next = text.find(" && ", at); next != std::string::npos;
         next = text.find(" && ", next + 1))
      breaks.push_back({next, 1, "\n    "});
  }
  std::sort(breaks.begin(), breaks.end(),
            [](const Break &a, const Break &b) { return a.at < b.at; });
  std::string result;
  std::size_t copied = 0;
  for (const Break &position : breaks) {
    if (position.at < copied)
      continue;
    result += std::string_view(text).substr(copied, position.at - copied);
    result += position.inserted;
    copied = position.at + position.skipped;
  }
  result += std::string_view(text).substr(copied);
  for (DocumentationReference &reference : shown.references) {
    std::size_t moved = reference.offset;
    for (const Break &position : breaks)
      if (position.at + position.skipped <= reference.offset)
        moved += position.inserted.size() - position.skipped;
    reference.offset = moved;
  }
  shown.text = std::move(result);
  return shown;
}

struct SidebarLink {
  std::string html;
  bool current = false;
};

class SiteRenderer {
public:
  explicit SiteRenderer(const DocumentationIndex &index) : model(index) {
    const auto rank = [&](std::size_t id) {
      return std::find_if(pageSections.begin(), pageSections.end(),
                          [&](const Section &section) {
                            return section.kind == model.items[id].kind;
                          });
    };
    for (DocModule &module : model.modules) {
      std::stable_sort(
          module.items.begin(), module.items.end(),
          [&](std::size_t a, std::size_t b) { return rank(a) < rank(b); });
      for (std::size_t i = 0; i < module.items.size(); ++i)
        model.items[module.items[i]].position = i;
    }
  }

  DocumentationSite render() {
    for (std::size_t id = 0; id < model.packages.size(); ++id) {
      packagePage(id);
      allItemsPage(id);
      for (const std::size_t space : model.packages[id].namespaces)
        namespacePage(space);
      for (const std::size_t program : model.packages[id].executables)
        for (const std::size_t space : model.modules[program].namespaces)
          namespacePage(space);
    }
    for (std::size_t id = 0; id < model.modules.size(); ++id)
      modulePage(id);
    for (std::size_t id = 0; id < model.items.size(); ++id)
      itemPage(id);
    for (const DocSourcePage &source : model.sources)
      sourcePage(source);
    searchIndex();
    add("static/docs.css", std::string(docSiteStyle));
    add("static/docs.js", std::string(docSiteScript));
    add("static/theme.js", std::string(docSiteThemeScript));
    std::sort(site.files.begin(), site.files.end(),
              [](const auto &a, const auto &b) { return a.path < b.path; });
    std::stable_sort(site.warnings.begin(), site.warnings.end(),
                     [](const auto &a, const auto &b) {
                       return std::tie(a.unit, a.line, a.message) <
                              std::tie(b.unit, b.line, b.message);
                     });
    return std::move(site);
  }

private:
  struct Page {
    std::string_view path;
    std::size_t package = 0;
    std::string sidebar;
    std::string body;
  };

  void add(std::string_view path, std::string contents) {
    site.files.push_back({std::string(path), std::move(contents)});
  }

  // --- Links

  std::string href(const Page &page, SitePaths::Id to,
                   std::string_view anchor = {}) const {
    return escapeHtml(relativeHref(page.path, model.paths.path(to), anchor));
  }
  std::string link(const Page &page, SitePaths::Id to, std::string_view html,
                   std::string_view anchor = {}) const {
    return "<a href=\"" + href(page, to, anchor) + "\">" + std::string(html) +
           "</a>";
  }
  static std::string anchorLink(std::string_view id, std::string_view label) {
    return "<a class=\"anchor\" href=\"#" + escapeHtml(percentEncodePath(id)) +
           "\" aria-label=\"Link to " + escapeHtml(label) + "\">\xC2\xA7</a>";
  }
  static std::string heading(std::string_view id, std::string_view title,
                             std::size_t count = 0) {
    std::string result =
        "<h2 id=\"" + std::string(id) + "\">" + escapeHtml(title);
    if (count != 0)
      result += " <span class=\"n\">" + std::to_string(count) + "</span>";
    return result + anchorLink(id, title) + "</h2>\n";
  }
  std::string sourceLink(const Page &page,
                         const DocumentationSource &source) const {
    const DocSourcePage *target = model.source(source.unit);
    if (target == nullptr || source.line == 0 || source.line > target->lines)
      return {};
    return link(page, target->page, "Source",
                "L" + std::to_string(source.line));
  }

  // --- Code

  std::vector<CodeLink> codeLinks(const Page &page,
                                  const DocumentationText &shown,
                                  std::string_view self) const {
    std::vector<CodeLink> links;
    for (const DocumentationReference &reference : shown.references) {
      const DocTarget *target = model.target(reference.targetKey);
      if (target != nullptr && reference.targetKey != self)
        links.push_back({reference.offset, reference.length,
                         relativeHref(page.path, model.paths.path(target->page),
                                      target->anchor)});
    }
    return links;
  }

  std::string code(const Page &page, const DocumentationText &shown,
                   std::string_view self = {},
                   std::string_view name = {}) const {
    const std::vector<CodeLink> links = codeLinks(page, shown, self);
    const std::size_t at = declaredName(shown, name);
    if (at == std::string::npos)
      return highlightGti(shown.text, links);
    // The declared name is no token class of its own; highlight around it.
    const std::string_view text = shown.text;
    const std::size_t end = at + name.size();
    std::vector<CodeLink> before, after;
    for (CodeLink found : links) {
      if (found.offset + found.length <= at) {
        before.push_back(std::move(found));
      } else if (found.offset >= end) {
        found.offset -= end;
        after.push_back(std::move(found));
      }
    }
    return highlightGti(text.substr(0, at), before) + "<span class=\"name\">" +
           escapeHtml(name) + "</span>" + highlightGti(text.substr(end), after);
  }

  std::string declarationCode(const Page &page,
                              const Declaration &declaration) const {
    return code(page, wrapped(presentation(declaration), declaration.name),
                declaration.key, declaration.name);
  }

  // --- Documentation text

  DocLinkResolver resolver(const Page &page, const DocScope &scope) const {
    return [this, &page, scope](const DocLinkRequest &request) {
      const DocResolution found = model.resolve(request, scope);
      DocLinkResult result;
      result.status = found.status;
      result.candidates = found.candidates;
      if (found.status == DocLinkResult::Status::Resolved)
        result.target = {relativeHref(page.path,
                                      model.paths.path(found.target.page),
                                      found.target.anchor),
                         found.title};
      return result;
    };
  }

  DocScope scopeOf(const DocItem &item) const {
    const bool type = isDocType(item.kind) || item.kind == Kind::Concept;
    return {.name =
                type ? std::string_view(item.qualifiedName)
                : item.owner == noDocEntry
                    ? std::string_view(
                          model.namespaces[item.nameSpace].qualifiedName)
                    : std::string_view(model.items[item.owner].qualifiedName),
            .selfType = type ? std::string_view(item.qualifiedName)
                             : std::string_view(),
            .package = item.package,
            .module = item.module};
  }

  std::string documentation(const Page &page, std::string_view markdown,
                            const DocScope &scope, unsigned offset,
                            std::string_view prefix,
                            const DocumentationSource *source,
                            std::vector<DocHeading> *headings = nullptr) {
    DocMarkdownOptions options;
    options.resolve = resolver(page, scope);
    options.headingOffset = offset;
    options.idPrefix = prefix;
    if (source != nullptr && source->unit.ends_with("/README.md"))
      options.resolveFile = [&](std::string_view destination) {
        return sourceFileHref(page, destination);
      };
    DocMarkdownResult result = renderDocMarkdown(markdown, options);
    // Only the selected package's authors can act on a broken link.
    if (source != nullptr && model.packages[scope.package].selected)
      for (const DocLinkProblem &problem : result.problems)
        warn(*source, markdown, problem);
    if (headings != nullptr)
      *headings = std::move(result.headings);
    return std::move(result.html);
  }

  std::string summary(const Page &page, std::string_view markdown,
                      const DocScope &scope) const {
    DocMarkdownOptions options;
    options.resolve = resolver(page, scope);
    return docSummaryHtml(markdown, options);
  }

  void warn(const DocumentationSource &source, std::string_view markdown,
            const DocLinkProblem &problem) {
    std::string message =
        problem.status == DocLinkResult::Status::Ambiguous
            ? "Ambiguous documentation link '" + problem.path + "'"
            : "Unresolved documentation link '" + problem.path + "'";
    for (std::size_t i = 0; i < problem.candidates.size(); ++i)
      message += (i == 0 ? "; use " : " or ") + problem.candidates[i];
    message += '.';
    site.warnings.push_back({source.unit,
                             commentLine(source, markdown, problem.line),
                             std::move(message)});
  }

  // The source line of one line of a documentation comment, or the
  // declaration itself when the comment is not found directly above it.
  std::size_t commentLine(const DocumentationSource &source,
                          std::string_view markdown, std::size_t line) const {
    if (source.unit.ends_with("/README.md"))
      return source.line + line - 1;
    const DocSourcePage *page = model.source(source.unit);
    if (page == nullptr || source.line > page->lines)
      return source.line;
    std::vector<std::string_view> lines;
    std::string_view rest = page->file->text;
    while (lines.size() < source.line) {
      const auto end = rest.find('\n');
      std::string_view text = rest.substr(0, end);
      const auto first = text.find_first_not_of(" \t");
      lines.push_back(first == std::string_view::npos ? std::string_view()
                                                      : text.substr(first));
      if (end == std::string_view::npos)
        break;
      rest.remove_prefix(end + 1);
    }
    std::size_t last = lines.size();
    while (last != 0 && lines.size() - last < 8 &&
           !lines[last - 1].starts_with("///"))
      --last;
    std::size_t first = last;
    while (first != 0 && lines[first - 1].starts_with("///"))
      --first;
    const std::size_t height = 1 + static_cast<std::size_t>(std::count(
                                       markdown.begin(), markdown.end(), '\n'));
    return first != last && last - first == height && line <= height
               ? first + line
               : source.line;
  }

  // --- Page frame

  static std::string list(const std::vector<SidebarLink> &links) {
    std::string result = "<ul>";
    for (const SidebarLink &entry : links)
      result += "<li>" + entry.html + "</li>";
    return result + "</ul>\n";
  }

  static SidebarLink sidebarLink(std::string_view href, std::string_view name,
                                 bool current = false,
                                 std::string_view kind = {},
                                 bool nested = false) {
    std::string html = nested ? "<a class=\"sub\" href=\"" : "<a href=\"";
    html += std::string(href) + "\"";
    if (current)
      html += " aria-current=\"page\"";
    html += ">";
    if (!kind.empty())
      html += "<span class=\"k\">" + escapeHtml(kind) + "</span>";
    return {html + escapeHtml(name) + "</a>", current};
  }

  // The entries around the current one, with a link to the full list. Only
  // these are built, or every page would cost as much as the whole list.
  template <typename Entry>
  static std::string window(std::size_t count, std::size_t current,
                            std::string_view allHref, Entry &&entry) {
    std::size_t first = 0;
    if (count > sidebarWindow && current != noDocEntry &&
        current > sidebarWindow / 2)
      first = std::min(current - sidebarWindow / 2, count - sidebarWindow);
    std::vector<SidebarLink> links;
    for (std::size_t i = first; i < std::min(count, first + sidebarWindow); ++i)
      links.push_back(entry(i, i == current));
    if (count > sidebarWindow)
      links.push_back(
          sidebarLink(allHref, "All " + std::to_string(count) + "â¦"));
    return list(links);
  }

  static std::size_t positionIn(const std::vector<std::size_t> &list,
                                std::size_t id) {
    const auto found = std::find(list.begin(), list.end(), id);
    return found == list.end() ? noDocEntry
                               : static_cast<std::size_t>(found - list.begin());
  }

  std::string placeList(std::string_view name, std::size_t current,
                        const std::vector<std::size_t> &modules,
                        const Page &page, std::string_view allHref) const {
    if (modules.empty())
      return {};
    return "<h2>" + std::string(name) + "</h2>" +
           window(modules.size(), positionIn(modules, current), allHref,
                  [&](std::size_t i, bool isCurrent) {
                    const DocModule &module = model.modules[modules[i]];
                    return sidebarLink(href(page, module.page), module.name,
                                       isCurrent);
                  });
  }

  // Modules and executables of the package.
  std::string moduleList(const Page &page, std::size_t current) const {
    const DocPackage &package = model.packages[page.package];
    return placeList("Modules", current, package.modules, page,
                     href(page, package.page, "modules")) +
           placeList("Executables", current, package.executables, page,
                     href(page, package.page, "executables"));
  }

  // Namespaces of the library, or of one executable.
  std::string namespaceList(const Page &page, std::size_t current,
                            std::size_t program = noDocEntry) const {
    const DocPackage &package = model.packages[page.package];
    const std::vector<std::size_t> &spaces =
        program == noDocEntry ? package.namespaces
                              : model.modules[program].namespaces;
    if (spaces.empty())
      return {};
    return "<h2>Namespaces</h2>" +
           window(spaces.size(), positionIn(spaces, current),
                  program == noDocEntry
                      ? href(page, package.page, "namespaces")
                      : href(page, model.modules[program].page, "namespaces"),
                  [&](std::size_t i, bool isCurrent) {
                    const DocNamespace &space = model.namespaces[spaces[i]];
                    return sidebarLink(href(page, space.page),
                                       space.qualifiedName, isCurrent);
                  });
  }

  void finish(const Page &page, std::string_view title) {
    const DocPackage &package = model.packages[page.package];
    const std::string root = [&] {
      std::string result;
      for (const char c : page.path)
        if (c == '/')
          result += "../";
      return result;
    }();
    const std::string home = relativeHref(page.path, "index.html");
    std::string html =
        "<!doctype html>\n<html lang=\"en\" data-root=\"" + root +
        "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" "
        "content=\"width=device-width,initial-scale=1\">\n<title>" +
        escapeHtml(title) + "</title>\n<link rel=\"stylesheet\" href=\"" +
        root + "static/docs.css\"><script src=\"" + root +
        "static/theme.js\"></script><script defer src=\"" + root +
        "static/docs.js\"></script></head>\n"
        "<body><a class=\"skip\" href=\"#content\">Skip to content</a>"
        "<a class=\"contents\" href=\"#side\">Contents</a>\n"
        "<header class=\"bar\"><button class=\"menu\" type=\"button\" "
        "aria-expanded=\"false\" aria-controls=\"side\">Menu</button>"
        "<form id=\"search\" role=\"search\"><input class=\"needs-js\" "
        "id=\"q\" type=\"search\" autocomplete=\"off\" spellcheck=\"false\" "
        "aria-label=\"Search the documentation\" placeholder=\"Search\">"
        "</form><button id=\"theme\" class=\"needs-js\" type=\"button\">Theme"
        "</button><button class=\"help needs-js\" type=\"button\" "
        "aria-label=\"Keyboard shortcuts\">?</button></header>\n"
        "<main id=\"content\" tabindex=\"-1\"><div id=\"status\" "
        "class=\"hidden-status\" role=\"status\"></div>"
        "<div id=\"results\" hidden></div>\n<div id=\"page\">\n";
    html += page.body;
    html += "</div></main>\n<nav class=\"side\" id=\"side\" "
            "aria-label=\"Documentation\"><a class=\"pkg\" href=\"" +
            href(page, package.page) + "\">" + escapeHtml(package.name) +
            "</a>";
    if (!package.version.empty())
      html += "<p class=\"ver\">" + escapeHtml(package.version) + "</p>";
    std::vector<SidebarLink> top{
        sidebarLink(href(page, package.allItems), "All items",
                    page.path == model.paths.path(package.allItems))};
    if (!package.selected)
      top.push_back(
          sidebarLink(home, "Back to " + model.packages.front().name));
    html += list(top) + page.sidebar + "</nav>\n</body></html>\n";
    add(page.path, std::move(html));
  }

  std::string breadcrumbs(const Page &page, const DocNamespace *space) const {
    const DocPackage &package = model.packages[page.package];
    std::string result =
        "<nav class=\"crumbs\" aria-label=\"Breadcrumb\"><ol><li "
        "class=\"pk\">" +
        link(page, package.page, escapeHtml(package.name)) + "</li>";
    if (space != nullptr) {
      if (space->program != noDocEntry)
        result += "<li class=\"pk\">" +
                  link(page, model.modules[space->program].page,
                       escapeHtml(model.modules[space->program].name)) +
                  "</li>";
      std::vector<std::string> trail;
      for (; !space->qualifiedName.empty();
           space = &model.namespaces[space->parent])
        trail.push_back(
            "<li>" + link(page, space->page, escapeHtml(lastSegment(*space))) +
            "</li>");
      for (auto entry = trail.rbegin(); entry != trail.rend(); ++entry)
        result += *entry;
    }
    return result + "</ol></nav>\n";
  }

  static std::string_view lastSegment(const DocNamespace &space) {
    const std::string_view name = space.qualifiedName;
    const auto separator = name.rfind("::");
    return separator == std::string_view::npos ? name
                                               : name.substr(separator + 2);
  }

  static std::string title(std::string_view kind, std::string_view name) {
    return "<h1><span class=\"k\">" + escapeHtml(kind) + "</span> " +
           escapeHtml(name) + "</h1>\n";
  }

  // --- Item tables

  static std::string row(std::string_view cssClass, std::string_view name,
                         std::string_view description,
                         std::string_view descriptionClass = {}) {
    return "<div><dt class=\"" + std::string(cssClass) + "\">" +
           std::string(name) + "</dt><dd" +
           (descriptionClass.empty()
                ? std::string()
                : " class=\"" + std::string(descriptionClass) + "\"") +
           ">" + std::string(description) + "</dd></div>\n";
  }

  static std::string badge(const Declaration &declaration) {
    if (!declaration.package)
      return {};
    const DocumentationPackageFacts &facts = *declaration.package;
    const std::string_view label =
        !facts.access.empty() && facts.access != "public"
            ? std::string_view(facts.access)
        // A member is as visible as its type.
        : !facts.exported && facts.ownerKey.empty() ? "not exported"
                                                    : std::string_view();
    return label.empty()
               ? std::string()
               : "<span class=\"badge\">" + escapeHtml(label) + "</span>";
  }

  std::string itemRow(const Page &page, const DocItem &item,
                      bool qualified) const {
    const Declaration *described = item.declarations.front();
    for (const Declaration *declaration : item.declarations)
      if (declaration->documentationMarkdown) {
        described = declaration;
        break;
      }
    std::string name =
        badge(*item.declarations.front()) +
        link(page, item.page,
             escapeHtml(qualified ? item.qualifiedName : item.localName));
    if (item.declarations.size() > 1)
      name += " <span class=\"n\">" + std::to_string(item.declarations.size()) +
              " overloads</span>";
    std::string text;
    if (described->documentationMarkdown)
      text = summary(page, *described->documentationMarkdown, scopeOf(item));
    if (!text.empty() || isDocType(item.kind))
      return row(cssClass(item.kind), name, text);
    return row(cssClass(item.kind), name,
               escapeHtml(limited(presentation(*described).text, summaryBytes)),
               "sig");
  }

  std::vector<std::size_t> sorted(const std::vector<std::size_t> &items) const {
    std::vector<std::pair<std::string, std::size_t>> keyed;
    keyed.reserve(items.size());
    for (const std::size_t id : items)
      keyed.emplace_back(lowered(model.items[id].localName), id);
    std::sort(keyed.begin(), keyed.end(), [&](const auto &a, const auto &b) {
      const DocItem &left = model.items[a.second];
      const DocItem &right = model.items[b.second];
      return std::tie(a.first, left.qualifiedName, a.second) <
             std::tie(b.first, right.qualifiedName, b.second);
    });
    std::vector<std::size_t> result;
    result.reserve(items.size());
    for (const auto &[name, id] : keyed)
      result.push_back(id);
    return result;
  }

  // One table per kind, with the matching sidebar entries.
  void itemTables(Page &page, const std::vector<std::size_t> &items,
                  bool qualified, std::vector<SidebarLink> &contents) const {
    const std::vector<std::size_t> ordered = sorted(items);
    for (const Section &section : pageSections) {
      std::string rows;
      std::size_t count = 0;
      for (const std::size_t id : ordered)
        if (model.items[id].kind == section.kind) {
          rows += itemRow(page, model.items[id], qualified);
          ++count;
        }
      if (count == 0)
        continue;
      page.body += heading(section.id, section.title, count) +
                   "<dl class=\"items\">\n" + rows + "</dl>\n";
      contents.push_back(sidebarLink("#" + std::string(section.id),
                                     section.title, false,
                                     std::to_string(count)));
    }
  }

  static std::string onThisPage(const std::vector<SidebarLink> &contents) {
    return contents.empty() ? std::string()
                            : "<h2>On this page</h2>" + list(contents);
  }

  static void addHeadings(const std::vector<DocHeading> &headings,
                          bool underReadme,
                          std::vector<SidebarLink> &contents) {
    for (const DocHeading &entry : headings)
      if (entry.level <= 3)
        contents.push_back(sidebarLink(
            "#" + escapeHtml(percentEncodePath(entry.id)), entry.text, false,
            {}, underReadme || entry.level == 3));
  }

  // Nested types are listed on the page of their type instead.
  std::vector<std::size_t> topLevel(const DocNamespace &space) const {
    std::vector<std::size_t> result;
    for (const std::size_t item : space.items)
      if (model.items[item].owner == noDocEntry)
        result.push_back(item);
    return result;
  }

  std::string itemCounts(const std::vector<std::size_t> &items) const {
    std::string result;
    for (const Section &section : pageSections) {
      const auto count = static_cast<std::size_t>(
          std::count_if(items.begin(), items.end(), [&](std::size_t id) {
            return model.items[id].kind == section.kind;
          }));
      if (count == 0)
        continue;
      result += result.empty() ? "" : ", ";
      result += counted(count,
                        section.kind == Kind::GlobalVariable
                            ? std::string_view("constant or variable")
                        : section.kind == Kind::TypeAlias
                            ? std::string_view("type alias")
                        : section.kind == Kind::NamespaceAlias
                            ? std::string_view("namespace alias")
                            : documentationKindName(section.kind),
                        lowered(section.title));
    }
    return result;
  }

  std::string namespaceRow(const Page &page, const DocNamespace &space,
                           std::string_view shownName) const {
    std::string text;
    for (const Declaration *declaration : space.declarations)
      if (text.empty() && declaration->documentationMarkdown)
        text = summary(page, *declaration->documentationMarkdown,
                       {.name = space.qualifiedName,
                        .selfType = {},
                        .package = space.package,
                        .module = noDocEntry});
    if (text.empty()) {
      text = itemCounts(topLevel(space));
      if (!space.children.empty())
        text += (text.empty() ? "" : ", ") +
                counted(space.children.size(), "namespace", "namespaces");
    }
    return row("space", link(page, space.page, escapeHtml(shownName)), text);
  }

  std::string moduleRow(const Page &page, const DocModule &module) const {
    std::string text;
    if (module.facts != nullptr && module.facts->documentationMarkdown)
      text = summary(page, *module.facts->documentationMarkdown,
                     {.name = {},
                      .selfType = {},
                      .package = module.package,
                      .module = noDocEntry});
    if (text.empty()) {
      constexpr std::size_t shown = 4;
      std::size_t listed = 0;
      for (const Section &section : pageSections)
        for (const std::size_t id : module.items) {
          const DocItem &item = model.items[id];
          if (item.kind != section.kind || listed == shown)
            continue;
          text += (listed++ == 0 ? "" : ", ") + std::string("<span class=\"") +
                  std::string(cssClass(item.kind)) + "\">" +
                  link(page, item.page, escapeHtml(item.listedName)) +
                  "</span>";
        }
      if (module.items.size() > shown)
        text += " <span class=\"n\">and " +
                std::to_string(module.items.size() - shown) + " more</span>";
    }
    std::string name = link(page, module.page, escapeHtml(module.name));
    return row("space", name, text);
  }

  // --- Pages

  // The page of a source file named by a path from the package root.
  std::string sourceFileHref(const Page &page,
                             std::string_view destination) const {
    const auto hash = destination.find('#');
    std::string_view path = destination.substr(0, hash);
    while (path.starts_with("./"))
      path.remove_prefix(2);
    for (const DocSourcePage &source : model.sources) {
      if (source.package != page.package || source.file->relativePath != path)
        continue;
      std::string_view line = hash == std::string_view::npos
                                  ? std::string_view()
                                  : destination.substr(hash + 1);
      std::size_t number = 0;
      if (line.starts_with('L') && line.size() < 9)
        for (const char c : line.substr(1)) {
          if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
            number = 0;
            break;
          }
          number = number * 10 + static_cast<std::size_t>(c - '0');
        }
      return relativeHref(page.path, model.paths.path(source.page),
                          number != 0 && number <= source.lines
                              ? "L" + std::to_string(number)
                              : std::string());
    }
    return {};
  }

  static std::string lettersOf(std::string_view text) {
    std::string result;
    for (const char c : lowered(text))
      if (std::isalnum(static_cast<unsigned char>(c)) != 0 ||
          static_cast<unsigned char>(c) >= 0x80U)
        result += c;
    return result;
  }

  void readme(Page &page, const DocPackage &package,
              std::vector<SidebarLink> &contents) {
    if (package.facts == nullptr || package.facts->readmeMarkdown.empty())
      return;
    std::string_view text = package.facts->readmeMarkdown;
    std::size_t removed = 0;
    while (!text.empty() && (text.front() == '\n' || text.front() == '\r')) {
      removed += text.front() == '\n' ? 1 : 0;
      text.remove_prefix(1);
    }
    // The page is already titled with the package.
    if (const auto end = text.find('\n');
        text.starts_with("# ") &&
        lettersOf(text.substr(0, end)) == lettersOf(package.name)) {
      text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
      ++removed;
    }
    const DocumentationSource source{.unit = package.identity + "/README.md",
                                     .line = removed + 1,
                                     .start = 0,
                                     .end = 0};
    std::vector<DocHeading> headings;
    page.body += heading("readme", "Readme") +
                 documentation(page, text,
                               {.name = {},
                                .selfType = {},
                                .package = page.package,
                                .module = noDocEntry},
                               1, "readme.", &source, &headings);
    contents.push_back(sidebarLink("#readme", "Readme"));
    addHeadings(headings, true, contents);
  }

  void packagePage(std::size_t id) {
    const DocPackage &package = model.packages[id];
    Page page{model.paths.path(package.page), id, {}, {}};
    page.body = title("Package", package.name);
    std::string meta;
    if (!package.version.empty())
      meta += "<li>Version " + escapeHtml(package.version) + "</li>";
    if (package.facts != nullptr && !package.facts->license.empty())
      meta += "<li>Licence " + escapeHtml(package.facts->license) + "</li>";
    if (!meta.empty())
      page.body += "<ul class=\"meta\">" + meta + "</ul>\n";
    if (package.facts != nullptr && !package.facts->description.empty())
      page.body += "<p>" + escapeHtml(package.facts->description) + "</p>\n";

    std::vector<SidebarLink> contents;
    readme(page, package, contents);
    const auto section = [&](std::string_view name, std::string_view label,
                             std::size_t count, const std::string &rows) {
      page.body += heading(name, label, count) + "<dl class=\"items\">\n" +
                   rows + "</dl>\n";
      contents.push_back(sidebarLink("#" + std::string(name), label, false,
                                     std::to_string(count)));
    };
    const auto namespaces = [&] {
      if (!package.namespaces.empty()) {
        std::string rows;
        for (const std::size_t space : package.namespaces)
          rows += namespaceRow(page, model.namespaces[space],
                               model.namespaces[space].qualifiedName);
        section("namespaces", "Namespaces", package.namespaces.size(), rows);
      }
    };
    const bool multiple = package.modules.size() > 1;
    if (!multiple)
      namespaces();
    if (!package.modules.empty()) {
      std::string rows;
      for (const std::size_t module : package.modules)
        rows += moduleRow(page, model.modules[module]);
      section("modules", "Modules", package.modules.size(), rows);
    }
    if (multiple)
      namespaces();
    itemTables(page, topLevel(model.namespaces[package.globalNamespace]), false,
               contents);
    if (!package.executables.empty()) {
      std::string rows;
      for (const std::size_t program : package.executables)
        rows += moduleRow(page, model.modules[program]);
      section("executables", "Executables", package.executables.size(), rows);
    }
    if (package.facts != nullptr && !package.facts->dependencies.empty()) {
      std::string rows;
      std::vector<std::string> dependencies = package.facts->dependencies;
      std::sort(dependencies.begin(), dependencies.end());
      for (const std::string &identity : dependencies) {
        const auto found =
            std::find_if(model.packages.begin(), model.packages.end(),
                         [&](const DocPackage &other) {
                           return other.identity == identity;
                         });
        if (found == model.packages.end()) {
          rows += row("space", escapeHtml(identity), "");
          continue;
        }
        const bool documented =
            !found->modules.empty() || !found->namespaces.empty();
        rows += row(
            "space",
            (documented ? link(page, found->page, escapeHtml(found->name))
                        : escapeHtml(found->name)) +
                " <span class=\"n\">" + escapeHtml(found->version) + "</span>",
            found->facts == nullptr ? std::string()
                                    : escapeHtml(found->facts->description));
      }
      section("dependencies", "Dependencies", dependencies.size(), rows);
    }
    page.sidebar =
        onThisPage(contents) +
        (multiple
             ? moduleList(page, noDocEntry) + namespaceList(page, noDocEntry)
             : namespaceList(page, noDocEntry) + moduleList(page, noDocEntry));
    finish(page, package.version.empty()
                     ? package.name
                     : package.name + " " + package.version);
  }

  // Everything of a package, its library first.
  static std::vector<std::size_t> allModules(const DocPackage &package) {
    std::vector<std::size_t> result = package.modules;
    result.insert(result.end(), package.executables.begin(),
                  package.executables.end());
    return result;
  }

  std::string programLabel(std::size_t module) const {
    return model.programOf(module) == noDocEntry
               ? std::string()
               : " <span class=\"n\">" +
                     escapeHtml(model.modules[module].name) + "</span>";
  }

  void allItemsPage(std::size_t id) {
    const DocPackage &package = model.packages[id];
    Page page{model.paths.path(package.allItems), id, {}, {}};
    page.body = breadcrumbs(page, nullptr) + "<h1>All items</h1>\n";
    std::vector<std::size_t> items;
    for (const std::size_t module : allModules(package))
      items.insert(items.end(), model.modules[module].items.begin(),
                   model.modules[module].items.end());
    std::sort(items.begin(), items.end(), [&](std::size_t a, std::size_t b) {
      return std::pair(lowered(model.items[a].qualifiedName), a) <
             std::pair(lowered(model.items[b].qualifiedName), b);
    });
    std::vector<SidebarLink> contents;
    for (const Section &section : pageSections) {
      std::string rows;
      std::size_t count = 0;
      for (const std::size_t item : items)
        if (model.items[item].kind == section.kind) {
          rows += "<li>" +
                  link(page, model.items[item].page,
                       escapeHtml(model.items[item].qualifiedName)) +
                  programLabel(model.items[item].module) + "</li>\n";
          ++count;
        }
      if (count == 0)
        continue;
      page.body += heading(section.id, section.title, count) +
                   "<ul class=\"all " + std::string(cssClass(section.kind)) +
                   "\">\n" + rows + "</ul>\n";
      contents.push_back(sidebarLink("#" + std::string(section.id),
                                     section.title, false,
                                     std::to_string(count)));
    }
    page.sidebar = onThisPage(contents);
    finish(page, "All items - " + package.name);
  }

  void namespacePage(std::size_t id) {
    const DocNamespace &space = model.namespaces[id];
    Page page{model.paths.path(space.page), space.package, {}, {}};
    page.body = breadcrumbs(page, &model.namespaces[space.parent]) +
                title("Namespace", lastSegment(space));
    std::vector<SidebarLink> contents;
    std::size_t part = 0;
    for (const Declaration *declaration : space.declarations) {
      if (!declaration->documentationMarkdown)
        continue;
      std::vector<DocHeading> headings;
      const std::string prefix =
          part == 0 ? "doc." : "doc-" + std::to_string(part + 1) + ".";
      ++part;
      page.body += documentation(page, *declaration->documentationMarkdown,
                                 {.name = space.qualifiedName,
                                  .selfType = {},
                                  .package = space.package,
                                  .module = noDocEntry},
                                 1, prefix, &declaration->source, &headings);
      addHeadings(headings, false, contents);
    }
    if (!space.children.empty()) {
      page.body += heading("namespaces", "Namespaces", space.children.size()) +
                   "<dl class=\"items\">\n";
      for (const std::size_t child : space.children)
        page.body +=
            namespaceRow(page, model.namespaces[child],
                         std::string_view(model.namespaces[child].qualifiedName)
                             .substr(space.qualifiedName.size() + 2));
      page.body += "</dl>\n";
      contents.push_back(sidebarLink("#namespaces", "Namespaces", false,
                                     std::to_string(space.children.size())));
    }
    itemTables(page, topLevel(space), false, contents);
    page.sidebar =
        onThisPage(contents) + namespaceList(page, id, space.program);
    finish(page,
           space.qualifiedName + " - " + model.packages[space.package].name);
  }

  std::string moduleLink(const Page &page, std::size_t package,
                         std::string_view name) const {
    const std::size_t id = model.moduleNamed(package, name);
    return id == noDocEntry
               ? escapeHtml(name)
               : link(page, model.modules[id].page, escapeHtml(name));
  }

  static std::string importCode(std::string_view name) {
    return "<code>import " + escapeHtml(name) + ";</code>";
  }

  void modulePage(std::size_t id) {
    const DocModule &module = model.modules[id];
    Page page{model.paths.path(module.page), module.package, {}, {}};
    page.body =
        breadcrumbs(page, nullptr) +
        title(module.executable ? "Executable" : "Module", module.name) +
        "<ul class=\"meta\">";
    if (!module.importName.empty())
      page.body += "<li>" + importCode(module.importName) + "</li>";
    if (module.facts != nullptr && module.facts->targets.size() > 1) {
      std::string targets;
      for (const std::string &target : module.facts->targets)
        targets += (targets.empty() ? "" : ", ") + escapeHtml(target);
      page.body += "<li>Targets " + targets + "</li>";
    }
    for (const std::string &unit : module.units) {
      const auto slash = unit.find('/');
      const std::string path = escapeHtml(
          slash == std::string::npos ? unit : unit.substr(slash + 1));
      const DocSourcePage *source = model.source(unit);
      page.body += "<li>" +
                   (source == nullptr ? path : link(page, source->page, path)) +
                   "</li>";
    }
    page.body += "</ul>\n";
    std::vector<SidebarLink> contents;
    if (module.facts != nullptr && module.facts->documentationMarkdown) {
      std::vector<DocHeading> headings;
      const DocumentationSource source{
          .unit = module.units.empty() ? std::string() : module.units.front(),
          .line = moduleLine(module),
          .start = 0,
          .end = 0};
      page.body += documentation(
          page, *module.facts->documentationMarkdown,
          {.name = {}, .selfType = {}, .package = module.package, .module = id},
          1, "doc.", &source, &headings);
      addHeadings(headings, false, contents);
    }
    if (module.facts != nullptr && !module.facts->reexports.empty()) {
      page.body +=
          heading("reexports", "Re-exports", module.facts->reexports.size()) +
          "<ul class=\"all\">\n";
      for (const std::string &name : module.facts->reexports)
        page.body +=
            "<li>" + moduleLink(page, module.package, name) + "</li>\n";
      page.body += "</ul>\n";
      contents.push_back(
          sidebarLink("#reexports", "Re-exports", false,
                      std::to_string(module.facts->reexports.size())));
    }
    if (!module.namespaces.empty()) {
      page.body +=
          heading("namespaces", "Namespaces", module.namespaces.size()) +
          "<dl class=\"items\">\n";
      for (const std::size_t space : module.namespaces)
        page.body += namespaceRow(page, model.namespaces[space],
                                  model.namespaces[space].qualifiedName);
      page.body += "</dl>\n";
      contents.push_back(sidebarLink("#namespaces", "Namespaces", false,
                                     std::to_string(module.namespaces.size())));
    }
    itemTables(page, module.items, true, contents);
    page.sidebar = onThisPage(contents) + moduleList(page, id);
    finish(page, module.name + " - " + model.packages[module.package].name);
  }

  // The line of the module header, where its documentation is attached.
  std::size_t moduleLine(const DocModule &module) const {
    if (module.units.empty())
      return 1;
    const DocSourcePage *source = model.source(module.units.front());
    if (source == nullptr)
      return 1;
    std::size_t line = 1;
    std::string_view rest = source->file->text;
    while (!rest.empty()) {
      const auto end = rest.find('\n');
      std::string_view text = rest.substr(0, end);
      text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
      if (text.starts_with("module ") || text.starts_with("export module "))
        return line;
      if (end == std::string_view::npos)
        break;
      rest.remove_prefix(end + 1);
      ++line;
    }
    return 1;
  }

  static std::string_view memberGroup(const Declaration &declaration) {
    switch (declaration.kind) {
    case Kind::Enumerator:
      return "Enumerators";
    case Kind::Field:
    case Kind::GlobalVariable:
      return declaration.staticMember ? "Static fields" : "Fields";
    case Kind::Constructor:
      return "Constructors";
    case Kind::Destructor:
      return "Destructor";
    case Kind::Operator:
      return "Operators";
    default:
      return declaration.staticMember ? "Static methods" : "Methods";
    }
  }

  std::string traits(const Declaration &declaration) const {
    // A generic type's facts depend on its arguments.
    if (!declaration.traits || !isDocType(declaration.kind) ||
        (declaration.signature &&
         declaration.signature->find(declaration.name + "<") !=
             std::string::npos))
      return {};
    const DocumentationTraits &facts = *declaration.traits;
    std::string result = facts.copyable  ? "<li>Copyable</li>"
                         : facts.movable ? "<li>Move-only</li>"
                                         : "<li>Not movable</li>";
    if (facts.containsBorrowedState)
      result += "<li>Holds a borrow</li>";
    return result;
  }

  // The declaration with its fields or enumerators.
  std::string typeDeclaration(const Page &page, const DocItem &item) const {
    const Declaration &declaration = *item.declarations.front();
    std::string lines;
    std::size_t count = 0;
    std::string_view access = "public";
    for (const DocMember &member : item.members) {
      const Declaration &shown = *member.declaration;
      if (shown.kind != Kind::Field && shown.kind != Kind::Enumerator)
        continue;
      const std::string_view memberAccess =
          shown.package && !shown.package->access.empty()
              ? std::string_view(shown.package->access)
              : std::string_view("public");
      if (memberAccess != access) {
        access = memberAccess;
        lines +=
            "<span class=\"tok-keyword\">" + escapeHtml(access) + "</span>:\n";
      }
      lines += "    " + code(page, presentation(shown), shown.key, shown.name) +
               (shown.kind == Kind::Enumerator ? "," : ";") + "\n";
      ++count;
    }
    if (declaration.package && declaration.package->hiddenMembers)
      lines += "    <span class=\"tok-comment\">// private members not "
               "shown</span>\n";
    std::string result =
        "<pre class=\"decl\"><code>" + declarationCode(page, declaration);
    if (lines.empty())
      return result + ";</code></pre>\n";
    if (count > foldedMembers)
      return result + " {<details><summary>    " +
             counted(count, "",
                     item.kind == Kind::Enum ? "enumerators" : "fields") +
             "</summary>" + lines + "</details>};</code></pre>\n";
    return result + " {\n" + lines + "};</code></pre>\n";
  }

  // The declaration's own text, or that of the member it overrides.
  std::string memberDocumentation(const Page &page, const DocItem &item,
                                  const Declaration &declaration,
                                  std::string_view anchor, unsigned offset) {
    const std::string prefix = std::string(anchor) + ".doc.";
    if (declaration.documentationMarkdown)
      return documentation(page, *declaration.documentationMarkdown,
                           scopeOf(item), offset, prefix, &declaration.source);
    const Declaration *base = model.inheritedDocumentation(declaration);
    if (base == nullptr)
      return {};
    const std::size_t owner =
        base->package ? model.itemOf(base->package->ownerKey) : noDocEntry;
    if (owner == noDocEntry)
      return {};
    const DocTarget *target = model.target(base->key);
    const std::string name =
        escapeHtml(model.items[owner].localName + "::" + base->name);
    return "<p class=\"from\">Documentation from " +
           (target == nullptr
                ? name
                : link(page, target->page, name, target->anchor)) +
           "</p>\n" +
           documentation(page, *base->documentationMarkdown,
                         scopeOf(model.items[owner]), offset, prefix, nullptr);
  }

  std::string member(const Page &page, const DocItem &item,
                     const Declaration &declaration, std::string_view anchor,
                     std::string_view label, const std::string &details = {}) {
    std::string result = "<section class=\"member\" id=\"" +
                         escapeHtml(anchor) + "\"><h3 class=\"sig\">" +
                         badge(declaration) +
                         declarationCode(page, declaration);
    if (const std::string source = sourceLink(page, declaration.source);
        !source.empty())
      result += "<span class=\"src\">" + source + "</span>";
    result += anchorLink(anchor, label) + "</h3>";
    if (const std::string text =
            memberDocumentation(page, item, declaration, anchor, 3);
        !text.empty())
      result += "<div class=\"doc\">" + text + "</div>";
    return result + details + "</section>\n";
  }

  void members(Page &page, const DocItem &item, std::string &sidebar) {
    constexpr std::array<std::pair<std::string_view, std::string_view>, 8>
        groups{{{"enumerators", "Enumerators"},
                {"fields", "Fields"},
                {"static-fields", "Static fields"},
                {"constructors", "Constructors"},
                {"destructor", "Destructor"},
                {"static-methods", "Static methods"},
                {"methods", "Methods"},
                {"operators", "Operators"}}};
    for (const auto &[id, name] : groups) {
      std::string text;
      std::vector<SidebarLink> links;
      std::set<std::string_view> listed;
      for (const DocMember &entry : item.members) {
        const Declaration &declaration = *entry.declaration;
        if (memberGroup(declaration) != name)
          continue;
        std::string payload;
        for (const DocMember &field : entry.payload) {
          const Declaration &shown = *field.declaration;
          payload += "<div class=\"payload\" id=\"" + escapeHtml(field.anchor) +
                     "\"><code>" +
                     code(page, presentation(shown), shown.key, shown.name) +
                     "</code>" +
                     memberDocumentation(page, item, shown, field.anchor, 4) +
                     "</div>";
        }
        text += member(page, item, declaration, entry.anchor, declaration.name,
                       payload);
        if (listed.insert(declaration.name).second)
          links.push_back(
              sidebarLink("#" + escapeHtml(percentEncodePath(entry.anchor)),
                          declaration.name));
      }
      if (links.empty())
        continue;
      page.body += heading(id, name) + text;
      sidebar += "<h2><a href=\"#" + std::string(id) + "\">" +
                 std::string(name) + "</a></h2>" + list(links);
    }
  }

  std::string itemTable(const Page &page, std::string_view id,
                        std::string_view name,
                        const std::vector<std::size_t> &items,
                        std::vector<SidebarLink> &contents) const {
    if (items.empty())
      return {};
    std::string result =
        heading(id, name, items.size()) + "<dl class=\"items\">\n";
    for (const std::size_t item : sorted(items))
      result += itemRow(page, model.items[item], true);
    contents.push_back(sidebarLink("#" + std::string(id), name));
    return result + "</dl>\n";
  }

  void relations(Page &page, const DocItem &item,
                 std::vector<SidebarLink> &contents) {
    const Declaration &declaration = *item.declarations.front();
    if (declaration.package && !declaration.package->bases.empty()) {
      bool interfaces = true;
      std::string rows;
      for (const DocumentationText &base : declaration.package->bases) {
        for (const DocumentationReference &reference : base.references)
          if (const Declaration *target =
                  model.declaration(reference.targetKey);
              reference.offset == base.references.front().offset &&
              target != nullptr && target->kind != Kind::Interface)
            interfaces = false;
        rows += "<li>" + code(page, base) + "</li>\n";
      }
      const std::string_view name = interfaces ? "Implements" : "Bases";
      page.body +=
          heading("bases", name) + "<ul class=\"lines\">\n" + rows + "</ul>\n";
      contents.push_back(sidebarLink("#bases", name));
    }
    page.body += itemTable(page, "derived",
                           item.kind == Kind::Interface ? "Implemented by"
                                                        : "Derived types",
                           item.derived, contents);
    if (!item.conformances.empty()) {
      const std::string_view name =
          item.kind == Kind::Concept ? "Implementors" : "Conformances";
      page.body += heading("conformances", name, item.conformances.size());
      contents.push_back(sidebarLink("#conformances", name));
      std::size_t count = 0;
      for (const DocumentationConformance *conformance : item.conformances) {
        const std::string anchor = "conformance-" + std::to_string(++count);
        page.body += "<section class=\"member\" id=\"" + anchor +
                     "\"><h3 class=\"sig\">" +
                     code(page, wrapped(conformance->presentation, {}));
        if (const std::string source = sourceLink(page, conformance->source);
            !source.empty())
          page.body += "<span class=\"src\">" + source + "</span>";
        page.body += anchorLink(anchor, "this conformance") + "</h3>";
        if (conformance->documentationMarkdown) {
          DocScope scope = scopeOf(item);
          if (const auto found = std::find_if(
                  model.packages.begin(), model.packages.end(),
                  [&](const DocPackage &package) {
                    return package.identity == conformance->packageIdentity;
                  });
              found != model.packages.end()) {
            scope.package =
                static_cast<std::size_t>(found - model.packages.begin());
            scope.module = model.moduleKeyed(conformance->moduleKey);
            if (scope.module == noDocEntry)
              scope.module =
                  model.moduleNamed(scope.package, conformance->module);
          }
          // Reported on the first page that shows the block.
          const bool first = reported.insert(conformance).second;
          page.body += "<div class=\"doc\">" +
                       documentation(page, *conformance->documentationMarkdown,
                                     scope, 3, anchor + ".",
                                     first ? &conformance->source : nullptr) +
                       "</div>";
        }
        page.body += "</section>\n";
      }
    }
  }

  void itemPage(std::size_t id) {
    const DocItem &item = model.items[id];
    const Declaration &declaration = *item.declarations.front();
    const DocNamespace &space = model.namespaces[item.nameSpace];
    Page page{model.paths.path(item.page), item.package, {}, {}};
    page.body = breadcrumbs(page, &space) +
                title(capitalized(docKindName(declaration)), item.localName);

    const DocModule &module = model.modules[item.module];
    page.body += "<ul class=\"meta\"><li>" +
                 std::string(module.executable ? "Executable " : "Module ") +
                 link(page, module.page, escapeHtml(module.name)) + "</li>";
    if (!module.importName.empty())
      page.body += "<li>" + importCode(module.importName) + "</li>";
    if (const std::string access = badge(declaration); !access.empty())
      page.body += "<li>" + access + "</li>";
    if (declaration.package && declaration.package->abstractType)
      page.body += "<li>Abstract</li>";
    page.body += traits(declaration);
    if (const std::string source = sourceLink(page, declaration.source);
        !source.empty())
      page.body += "<li>" + source + "</li>";
    page.body += "<li class=\"needs-js\"><button class=\"copy\" "
                 "type=\"button\" data-path=\"" +
                 escapeHtml(item.qualifiedName) +
                 "\">Copy path</button></li>"
                 "</ul>\n";

    std::vector<SidebarLink> contents;
    std::string memberLinks;
    if (item.declarations.size() > 1) {
      page.body += heading("overloads", "Overloads", item.declarations.size());
      for (std::size_t i = 0; i < item.declarations.size(); ++i)
        page.body += member(page, item, *item.declarations[i],
                            "overload-" + std::to_string(i + 1),
                            "overload " + std::to_string(i + 1));
    } else {
      page.body += isDocType(item.kind)
                       ? typeDeclaration(page, item)
                       : "<pre class=\"decl\"><code>" +
                             declarationCode(page, declaration) +
                             "</code></pre>\n";
      if (declaration.documentationMarkdown) {
        std::vector<DocHeading> headings;
        page.body += documentation(page, *declaration.documentationMarkdown,
                                   scopeOf(item), 1, "doc.",
                                   &declaration.source, &headings);
        addHeadings(headings, false, contents);
      } else if (item.members.empty() &&
                 (!declaration.package ||
                  (declaration.package->operations.empty() &&
                   declaration.package->associatedTypes.empty()))) {
        page.body += "<p class=\"undoc\">Not documented.</p>\n";
      }
      if (declaration.package && item.kind == Kind::Concept) {
        const auto lines = [&](std::string_view anchor, std::string_view name,
                               const std::vector<DocumentationText> &texts) {
          if (texts.empty())
            return;
          page.body += heading(anchor, name);
          std::size_t count = 0;
          for (const DocumentationText &text : texts) {
            const std::string id =
                std::string(anchor) + "." + std::to_string(++count);
            page.body += "<section class=\"member\" id=\"" + id +
                         "\"><h3 class=\"sig\">" + code(page, text) +
                         anchorLink(id, "this requirement") + "</h3>";
            if (text.documentationMarkdown)
              page.body += "<div class=\"doc\">" +
                           documentation(page, *text.documentationMarkdown,
                                         scopeOf(item), 3, id + ".doc.",
                                         &declaration.source) +
                           "</div>";
            page.body += "</section>\n";
          }
          contents.push_back(sidebarLink("#" + std::string(anchor), name));
        };
        lines("associated-types", "Associated types",
              declaration.package->associatedTypes);
        lines("operations", "Operations", declaration.package->operations);
      }
      members(page, item, memberLinks);
      page.body += itemTable(page, "nested-types", "Nested types", item.nested,
                             contents);
      relations(page, item, contents);
    }

    page.sidebar =
        onThisPage(contents) + memberLinks + "<h2>In " +
        std::string(module.executable ? "executable " : "module ") +
        link(page, module.page, escapeHtml(module.name)) + "</h2>" +
        window(module.items.size(), item.position, href(page, module.page),
               [&](std::size_t i, bool isCurrent) {
                 const DocItem &other = model.items[module.items[i]];
                 return sidebarLink(href(page, other.page), other.listedName,
                                    isCurrent,
                                    docKindName(*other.declarations.front()));
               });
    finish(page,
           item.qualifiedName + " - " + model.packages[item.package].name);
  }

  void sourcePage(const DocSourcePage &source) {
    Page page{model.paths.path(source.page), source.package, {}, {}};
    const std::string &text = source.file->text;
    std::vector<CodeLink> links;
    if (const auto *declarations = model.declarationsIn(source.file->unit))
      for (const Declaration *declaration : *declarations) {
        const auto &[unit, line, start, end] = declaration->source;
        const DocTarget *target = model.target(declaration->key);
        // Only a range that spells the name is known to be the declaration.
        if (target != nullptr && start < end && end <= text.size() &&
            std::string_view(text).substr(start, end - start) ==
                declaration->name)
          links.push_back(
              {start, end - start,
               relativeHref(page.path, model.paths.path(target->page),
                            target->anchor)});
      }
    std::sort(links.begin(), links.end(),
              [](const CodeLink &a, const CodeLink &b) {
                return std::tie(a.offset, a.href) < std::tie(b.offset, b.href);
              });
    page.body =
        breadcrumbs(page, nullptr) + title("Source", source.file->relativePath);
    if (source.module != noDocEntry)
      page.body += "<ul class=\"meta\"><li>Module " +
                   link(page, model.modules[source.module].page,
                        escapeHtml(model.modules[source.module].name)) +
                   "</li></ul>\n";
    page.body += "<pre class=\"source\"><code>";
    std::size_t number = 0;
    for (const std::string &line : highlightGtiLines(text, links)) {
      const std::string id = "L" + std::to_string(++number);
      page.body += "<span class=\"row\" id=\"" + id + "\"><a href=\"#" + id +
                   "\">" + std::to_string(number) + "</a>" + line + "</span>";
    }
    page.body += "</code></pre>\n";
    page.sidebar = moduleList(page, source.module);
    finish(page, source.file->relativePath + " source - " +
                     model.packages[source.package].name);
  }

  // --- Search

  // A script rather than JSON: pages opened from disk cannot fetch files.
  void searchIndex() {
    std::map<std::string, std::size_t> kinds;
    std::vector<std::string> kindNames;
    std::map<std::tuple<std::string, std::size_t, std::string>, std::size_t>
        parents;
    std::string parentEntries;
    std::string entries;
    std::string_view lastPage;
    const auto entry = [&](std::string_view name, std::string_view kind,
                           std::string_view parent, std::size_t package,
                           std::size_t program, SitePaths::Id page,
                           std::string_view anchor,
                           const std::optional<std::string> &markdown) {
      const auto [kindId, newKind] =
          kinds.try_emplace(std::string(kind), kinds.size());
      if (newKind)
        kindNames.emplace_back(kind);
      const std::string target =
          program == noDocEntry ? std::string() : model.modules[program].name;
      const auto [parentId, newParent] = parents.try_emplace(
          {std::string(parent), package, target}, parents.size());
      if (newParent)
        parentEntries += (parentEntries.empty() ? "[" : ",[") +
                         jsonString(parent) + ',' + std::to_string(package) +
                         ',' + jsonString(target) + ']';
      const std::string_view path = model.paths.path(page);
      entries += entries.empty() ? "\n[" : ",\n[";
      entries += jsonString(name) + ',' + std::to_string(kindId->second) + ',' +
                 std::to_string(parentId->second) + ',' +
                 jsonString(path == lastPage ? std::string()
                                             : percentEncodePath(path)) +
                 ',' + jsonString(percentEncodePath(anchor)) + ',' +
                 jsonString(markdown ? docSummaryText(*markdown, summaryBytes)
                                     : std::string()) +
                 ']';
      lastPage = path;
    };
    const auto parentOf = [](std::string_view qualified,
                             std::string_view name) -> std::string_view {
      return qualified.size() > name.size() + 2 && qualified.ends_with(name)
                 ? qualified.substr(0, qualified.size() - name.size() - 2)
                 : std::string_view();
    };
    for (std::size_t id = 0; id < model.packages.size(); ++id) {
      const DocPackage &package = model.packages[id];
      const std::vector<std::size_t> modules = allModules(package);
      std::vector<std::size_t> spaces = package.namespaces;
      for (const std::size_t program : package.executables)
        spaces.insert(spaces.end(), model.modules[program].namespaces.begin(),
                      model.modules[program].namespaces.end());
      for (const std::size_t space : spaces) {
        const std::string &name = model.namespaces[space].qualifiedName;
        const auto separator = name.rfind("::");
        std::optional<std::string> text;
        for (const Declaration *declaration :
             model.namespaces[space].declarations)
          if (!text)
            text = declaration->documentationMarkdown;
        entry(separator == std::string::npos ? name
                                             : name.substr(separator + 2),
              "namespace",
              separator == std::string::npos ? std::string()
                                             : name.substr(0, separator),
              id, model.namespaces[space].program, model.namespaces[space].page,
              {}, text);
      }
      for (const std::size_t module : modules) {
        const DocModule &shown = model.modules[module];
        entry(shown.name, shown.executable ? "executable" : "module", {}, id,
              noDocEntry, shown.page, {},
              shown.facts == nullptr ? std::nullopt
                                     : shown.facts->documentationMarkdown);
      }
      for (const std::size_t module : modules)
        for (const std::size_t itemId : model.modules[module].items) {
          const DocItem &item = model.items[itemId];
          const std::size_t program = model.programOf(module);
          const Declaration &declaration = *item.declarations.front();
          std::optional<std::string> text;
          for (const Declaration *overload : item.declarations)
            if (!text)
              text = overload->documentationMarkdown;
          entry(declaration.name, docKindName(declaration),
                parentOf(item.qualifiedName, declaration.name), id, program,
                item.page, {}, text);
          std::set<std::pair<Kind, std::string_view>> listed;
          for (const DocMember &member : item.members) {
            const Declaration &shown = *member.declaration;
            if (shown.kind != Kind::Constructor &&
                shown.kind != Kind::Destructor &&
                listed.insert({shown.kind, shown.name}).second)
              entry(shown.name, docKindName(shown), item.qualifiedName, id,
                    program, item.page, member.anchor,
                    shown.documentationMarkdown);
            for (const DocMember &field : member.payload)
              entry(field.declaration->name, "field",
                    item.qualifiedName + "::" + shown.name, id, program,
                    item.page, field.anchor,
                    field.declaration->documentationMarkdown);
          }
        }
    }
    std::string json = "{\"packages\":[";
    for (std::size_t id = 0; id < model.packages.size(); ++id)
      json += (id == 0 ? "" : ",") + jsonString(model.packages[id].name);
    json += "],\"kinds\":[";
    for (std::size_t id = 0; id < kindNames.size(); ++id)
      json += (id == 0 ? "" : ",") + jsonString(kindNames[id]);
    json += "],\"parents\":[";
    json += parentEntries;
    json += "],\"items\":[" + entries + "]}";
    add("search-index.js",
        "window.GTI_DOC_INDEX=" + escapeScriptJson(json) + ";\n");
  }

  DocSiteModel model;
  DocumentationSite site;
  std::set<const DocumentationConformance *> reported;
};

} // namespace

DocumentationSite renderDocumentationSite(const DocumentationIndex &index) {
  return SiteRenderer(index).render();
}

} // namespace lang::driver
