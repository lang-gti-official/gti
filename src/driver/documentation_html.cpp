#include "gti/driver/documentation_html.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <vector>

namespace lang::driver {
namespace {

std::string escape(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  for (char character : value) {
    switch (character) {
    case '&':
      result += "&amp;";
      break;
    case '<':
      result += "&lt;";
      break;
    case '>':
      result += "&gt;";
      break;
    case '"':
      result += "&quot;";
      break;
    case '\'':
      result += "&#39;";
      break;
    default:
      result += character;
    }
  }
  return result;
}

std::string trim(std::string_view value) {
  const auto first = value.find_first_not_of(" \t\r");
  if (first == std::string_view::npos)
    return {};
  return std::string(
      value.substr(first, value.find_last_not_of(" \t\r") + 1 - first));
}

bool safeUrl(std::string_view url) {
  if (url.starts_with("#") && url.size() > 1)
    return std::all_of(url.begin() + 1, url.end(), [](unsigned char c) {
      return std::isalnum(c) || c == '-' || c == '_';
    });
  if (url.starts_with("https://") || url.starts_with("http://") ||
      url.starts_with("mailto:"))
    return std::none_of(url.begin(), url.end(), [](unsigned char c) {
      return c < 0x20 || c == 0x7f || c == '"' || c == '<' || c == '>';
    });
  return false;
}

using Links = std::map<std::string, std::string>;

std::string linkedText(std::string_view value, const Links &links) {
  auto found = links.find(std::string(value));
  if (found == links.end())
    return escape(value);
  return "<a href=\"#" + escape(found->second) + "\">" + escape(value) + "</a>";
}

std::string inlineMarkdown(std::string_view value, const Links &links,
                           unsigned depth = 0) {
  if (depth >= 16)
    return escape(value);
  std::string result;
  for (std::size_t i = 0; i < value.size();) {
    if (value[i] == '`') {
      const auto end = value.find('`', i + 1);
      if (end != std::string_view::npos) {
        result += "<code>" +
                  linkedText(value.substr(i + 1, end - i - 1), links) +
                  "</code>";
        i = end + 1;
        continue;
      }
    }
    if (value[i] == '[') {
      const auto end = value.find(']', i + 1);
      if (end != std::string_view::npos) {
        const auto label = value.substr(i + 1, end - i - 1);
        if (end + 1 < value.size() && value[end + 1] == '(') {
          const auto close = value.find(')', end + 2);
          if (close != std::string_view::npos) {
            const auto url = value.substr(end + 2, close - end - 2);
            result += safeUrl(url) ? "<a href=\"" + escape(url) + "\">" +
                                         escape(label) + "</a>"
                                   : escape(label);
            i = close + 1;
            continue;
          }
        } else {
          result += linkedText(label, links);
          i = end + 1;
          continue;
        }
      }
    }
    if (value[i] == '*' || value[i] == '_') {
      const char marker = value[i];
      const bool strong = i + 1 < value.size() && value[i + 1] == marker;
      const std::size_t width = strong ? 2 : 1;
      const std::string delimiter(width, marker);
      const auto end = value.find(delimiter, i + width);
      if (end != std::string_view::npos && end > i + width) {
        const char *tag = strong ? "strong" : "em";
        result += std::string("<") + tag + ">" +
                  inlineMarkdown(value.substr(i + width, end - i - width),
                                 links, depth + 1) +
                  "</" + tag + ">";
        i = end + width;
        continue;
      }
    }
    result += escape(value.substr(i, 1));
    ++i;
  }
  return result;
}

bool listItem(std::string_view line, std::size_t &prefix, bool &ordered) {
  if (line.size() > 2 && (line[0] == '-' || line[0] == '*' || line[0] == '+') &&
      line[1] == ' ') {
    prefix = 2;
    ordered = false;
    return true;
  }
  std::size_t i = 0;
  while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])))
    ++i;
  if (i && i + 1 < line.size() && line[i] == '.' && line[i + 1] == ' ') {
    prefix = i + 2;
    ordered = true;
    return true;
  }
  return false;
}

std::string markdown(std::string_view source, const Links &links) {
  std::istringstream input{std::string(source)};
  std::string result, line, paragraph, listTag;
  bool fenced = false;
  auto closeParagraph = [&] {
    if (!paragraph.empty()) {
      result += "<p>" + inlineMarkdown(paragraph, links) + "</p>\n";
      paragraph.clear();
    }
  };
  auto closeList = [&] {
    if (!listTag.empty()) {
      result += "</" + listTag + ">\n";
      listTag.clear();
    }
  };
  while (std::getline(input, line)) {
    const std::string_view view = line;
    if (view.starts_with("```")) {
      closeParagraph();
      closeList();
      if (fenced) {
        result += "</code></pre>\n";
      } else {
        result += "<pre><code>";
      }
      fenced = !fenced;
      continue;
    }
    if (fenced) {
      result += escape(view) + "\n";
      continue;
    }
    const std::string content = trim(view);
    if (content.empty()) {
      closeParagraph();
      closeList();
      continue;
    }
    std::size_t level = 0;
    while (level < content.size() && content[level] == '#' && level < 6)
      ++level;
    if (level && level < content.size() && content[level] == ' ') {
      closeParagraph();
      closeList();
      result +=
          "<h" + std::to_string(level + 2) + ">" +
          inlineMarkdown(std::string_view(content).substr(level + 1), links) +
          "</h" + std::to_string(level + 2) + ">\n";
      continue;
    }
    std::size_t prefix = 0;
    bool ordered = false;
    if (listItem(content, prefix, ordered)) {
      closeParagraph();
      const std::string tag = ordered ? "ol" : "ul";
      if (listTag != tag) {
        closeList();
        result += "<" + tag + ">\n";
        listTag = tag;
      }
      result +=
          "<li>" +
          inlineMarkdown(std::string_view(content).substr(prefix), links) +
          "</li>\n";
      continue;
    }
    closeList();
    if (content.starts_with("> ")) {
      closeParagraph();
      result += "<blockquote><p>" +
                inlineMarkdown(std::string_view(content).substr(2), links) +
                "</p></blockquote>\n";
      continue;
    }
    if (!paragraph.empty())
      paragraph += ' ';
    paragraph += content;
  }
  closeParagraph();
  closeList();
  if (fenced)
    result += "</code></pre>\n";
  return result;
}

bool symbolCharacter(unsigned char character) {
  return std::isalnum(character) || character == '_' || character == ':';
}

std::string linkedSignature(std::string_view signature, const Links &links) {
  std::string result;
  for (std::size_t i = 0; i < signature.size();) {
    if (!symbolCharacter(static_cast<unsigned char>(signature[i]))) {
      result += escape(signature.substr(i++, 1));
      continue;
    }
    std::size_t end = i + 1;
    while (end < signature.size() &&
           symbolCharacter(static_cast<unsigned char>(signature[end])))
      ++end;
    result += linkedText(signature.substr(i, end - i), links);
    i = end;
  }
  return result;
}

} // namespace

std::string renderDocumentationHtml(const DocumentationIndex &index) {
  Links links;
  std::map<std::string, std::string> linkedGroups;
  std::set<std::string> ambiguous;
  const auto registerLink = [&](const std::string &spelling,
                                const std::string &group,
                                const std::string &id) {
    if (spelling.empty() || ambiguous.contains(spelling))
      return;
    const auto [entry, inserted] = linkedGroups.try_emplace(spelling, group);
    if (!inserted && entry->second != group) {
      links.erase(spelling);
      ambiguous.insert(spelling);
    } else {
      links.try_emplace(spelling, id);
    }
  };
  for (std::size_t i = 0; i < index.declarations.size(); ++i) {
    const auto &declaration = index.declarations[i];
    const std::string id = "decl-" + std::to_string(i + 1);
    const std::string group = declaration.groupKey.empty()
                                  ? declaration.qualifiedName
                                  : declaration.groupKey;
    registerLink(declaration.qualifiedName, group, id);
    registerLink(declaration.name, group, id);
  }
  const std::string title = index.packageName.empty()
                                ? "GTI API reference"
                                : index.packageName + " API reference";
  std::string result =
      "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">"
      "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
      "<title>" +
      escape(title) + "</title>\n";
  result += R"HTML(<style>
:root{color-scheme:light dark;font-family:system-ui,sans-serif}
body{max-width:75rem;margin:auto;padding:1.5rem;line-height:1.55}
header{position:sticky;top:0;background:Canvas;padding:.6rem 0;border-bottom:1px solid GrayText}
input{width:min(100%,32rem);padding:.6rem;font:inherit}
nav{display:flex;flex-wrap:wrap;gap:.8rem;margin:1rem 0}
article{border-top:1px solid GrayText;padding:1rem 0}
article[hidden]{display:none}
pre{overflow:auto;padding:1rem;background:color-mix(in srgb,CanvasText 8%,Canvas);border-radius:.4rem}
code{font-family:ui-monospace,monospace}
a{color:LinkText} blockquote{border-left:.2rem solid GrayText;margin-left:0;padding-left:1rem}
.meta{color:GrayText;font-size:.9rem}
</style></head><body>)HTML";
  result += "<header><h1>" + escape(title) + "</h1>";
  if (!index.packageVersion.empty())
    result +=
        "<p class=\"meta\">Version " + escape(index.packageVersion) + "</p>";
  result +=
      "<label for=\"search\">Search declarations</label> "
      "<input id=\"search\" type=\"search\" autocomplete=\"off\" "
      "placeholder=\"Name, kind, signature, or documentation\"></header>\n"
      "<nav aria-label=\"Declarations\">";
  for (std::size_t i = 0; i < index.declarations.size(); ++i) {
    const auto &declaration = index.declarations[i];
    result += "<a href=\"#decl-" + std::to_string(i + 1) + "\">" +
              escape(declaration.qualifiedName) + "</a>";
  }
  result += "</nav><main>\n";
  for (std::size_t i = 0; i < index.declarations.size(); ++i) {
    const auto &declaration = index.declarations[i];
    const std::string searchable =
        declaration.qualifiedName + " " +
        std::string(documentationKindName(declaration.kind)) + " " +
        declaration.signature.value_or("") + " " +
        declaration.documentationMarkdown.value_or("");
    result += "<article id=\"decl-" + std::to_string(i + 1) +
              "\" data-search=\"" + escape(searchable) + "\"><h2>" +
              escape(declaration.qualifiedName) + "</h2><p class=\"meta\">" +
              escape(documentationKindName(declaration.kind)) + "</p>";
    if (declaration.signature)
      result += "<pre><code>" + linkedSignature(*declaration.signature, links) +
                "</code></pre>";
    if (declaration.documentationMarkdown)
      result += markdown(*declaration.documentationMarkdown, links);
    result += "</article>\n";
  }
  result += R"HTML(</main><script>
const search=document.getElementById("search");
const articles=[...document.querySelectorAll("article[data-search]")];
search.addEventListener("input",()=>{
  const words=search.value.toLocaleLowerCase().trim().split(/\s+/).filter(Boolean);
  for(const article of articles){
    const text=article.dataset.search.toLocaleLowerCase();
    article.hidden=!words.every(word=>text.includes(word));
  }
});
</script></body></html>
)HTML";
  return result;
}

} // namespace lang::driver

namespace lang::driver {
// Temporary: replaced by the site renderer when that lane is merged.
DocumentationSite renderDocumentationSite(const DocumentationIndex &index) {
  return {.files = {{"index.html", renderDocumentationHtml(index)}}};
}
} // namespace lang::driver
