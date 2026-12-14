#pragma once

#include "gti/driver/process.h"
#include "gti/driver/project_facts.h"

#define TOML_EXCEPTIONS 0
#include "toml.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>

namespace lang::driver::embedded {
namespace fs = std::filesystem;

struct Provider {
  std::string language;
  std::string formatter;
  std::set<std::string, std::less<>> breaks;
  bool operator==(const Provider &) const = default;
};
using Bindings = std::map<std::string, Provider>;

// The sidecar is inert, optional data. Never follow a package's symlink to
// another file, block on a pipe or read an unbounded file into the editor.
inline std::optional<toml::table> readTable(const fs::path &file) {
  std::error_code ec;
  constexpr std::size_t limit = 64 * 1024;
  if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec ||
      fs::file_size(file, ec) > limit || ec)
    return std::nullopt;
  std::ifstream input(file, std::ios::binary);
  std::string bytes(limit + 1, '\0');
  input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!input.eof() || input.bad() ||
      input.gcount() > static_cast<std::streamsize>(limit))
    return std::nullopt;
  bytes.resize(static_cast<std::size_t>(input.gcount()));
  auto parsed = toml::parse(bytes);
  if (!parsed)
    return std::nullopt;
  return std::move(parsed).table();
}

inline bool identifier(std::string_view text, bool hyphens = false) {
  if (text.empty() || text.size() > 128 ||
      (text.front() >= '0' && text.front() <= '9') || text.front() == '-')
    return false;
  return std::all_of(text.begin(), text.end(), [hyphens](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || (hyphens && c == '-');
  });
}

inline bool macroName(std::string_view name) {
  const auto sep = name.find("::");
  return identifier(name.substr(0, sep)) &&
         (sep == name.npos || identifier(name.substr(sep + 2)));
}

inline void addPackage(Bindings &out, const fs::path &root) {
  const auto file = readTable(root / "gti-tooling.toml");
  if (!file)
    return;
  const auto *entries = (*file)["embedded"].as_table();
  if (!entries)
    return;
  for (const auto &[key, entry] : *entries) {
    const auto *table = entry.as_table();
    if (!table || !identifier(key.str(), true))
      continue;
    Provider provider;
    provider.language = (*table)["language"].value_or(std::string{});
    if (!identifier(provider.language) || provider.language == "gti" ||
        provider.language.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") !=
            std::string::npos)
      continue;
    provider.formatter = (*table)["formatter"].value_or(std::string{});
    if (table->contains("formatter") && !identifier(provider.formatter, true))
      continue;
    if ((provider.language == "gti_markup") != (provider.formatter == "markup"))
      continue;
    if (provider.formatter == "lines") {
      const auto *words = (*table)["break-before"].as_array();
      if (!words || words->empty() || words->size() > 128)
        continue;
      for (const auto &word : *words) {
        auto value = word.value<std::string>();
        if (value && identifier(*value))
          provider.breaks.insert(*value);
      }
      if (provider.breaks.size() != words->size())
        continue;
    }
    const auto *macros = (*table)["macros"].as_array();
    if (!macros || macros->empty() || macros->size() > 128)
      continue;
    for (const auto &item : *macros) {
      const auto name = item.value<std::string>();
      if (!name || !macroName(*name))
        continue;
      // Different bindings at the same priority fail closed regardless of
      // TOML or dependency iteration order.
      const auto [it, added] = out.try_emplace(*name, provider);
      if (!added && it->second != provider)
        it->second = {};
    }
  }
}

inline Bindings discover(const fs::path &source) {
  const auto dir =
      source.has_parent_path() ? source.parent_path() : fs::path(".");
  const auto config = discoverProjectManifest(dir);
  if (!config.succeeded())
    return {};
  const auto loaded = loadProjectManifest(*config.path);
  if (!loaded.succeeded())
    return {};
  const auto &project = *loaded.manifest;
  Bindings result, own;
  addPackage(own, project.packageRoot());
  bool legacy = project.package().name == "glazier", needsGraph = false;
  for (const auto &dep : project.dependencies()) {
    if (dep.registry || dep.git) {
      needsGraph = true;
      if (dep.registry && dep.registry->registry == "official" &&
          dep.registry->package == "glazier")
        legacy = true;
      continue;
    }
    if (dep.packageRoot.empty())
      continue;
    const auto local = loadProjectManifest(dep.packageRoot / "gti.toml");
    if (!local.succeeded())
      continue;
    if (dep.alias == "glazier" && local.manifest->package().name == "glazier")
      legacy = true;
    addPackage(result, local.manifest->packageRoot());
  }
  // Only the offline resolver can attest to locked registry/Git content.
  // A missing or invalid lock never prompts acquisition or a build.
  if (needsGraph) {
    const auto resolved = resolveProjectFacts(dir);
    if (resolved.succeeded()) {
      const auto &facts = *resolved.facts;
      const auto &selected = facts.selectedPackage();
      if (selected.packageRoot == project.packageRoot()) {
        for (const auto &edge : selected.dependencies) {
          const auto *child = facts.findPackage(edge.targetIdentity);
          if (child && child->sourceIdentity)
            addPackage(result, child->packageRoot);
        }
      }
    }
  }
  for (const auto &[name, provider] : own)
    result.insert_or_assign(name, provider);
  // Compatibility for Glazier releases predating the sidecar.
  if (legacy)
    for (auto name :
         {"view", "eager_view", "glazier::view", "glazier::eager_view"})
      result.try_emplace(name, Provider{"gti_markup", "markup", {}});
  return result;
}

// Declarative layout for simple whitespace-separated languages. Preserve
// spelling, literal contents and horizontal spacing. Leave comments,
// escapes and GTI interpolations to a language-specific adapter.
inline std::optional<std::string> lines(std::string_view body,
                                        const Provider &provider,
                                        const FormatOptions &opts,
                                        std::size_t columns) {
  if (body.find_first_of("{}\\$#") != body.npos ||
      body.find("--") != body.npos || body.find("/*") != body.npos ||
      body.find("//") != body.npos)
    return std::nullopt;
  const auto indent = [&](std::size_t width) {
    return opts.insertSpaces
               ? std::string(width, ' ')
               : std::string(width / std::max<std::size_t>(1, opts.indentWidth),
                             '\t');
  };
  if (columns > CompileLimits{}.syntaxBytes ||
      opts.indentWidth > CompileLimits{}.syntaxBytes - columns)
    return std::nullopt;
  const auto prefix = "\n" + indent(columns + opts.indentWidth);
  constexpr std::string_view space = " \r\n\t";
  std::string output;
  for (std::size_t pos = 0; pos < body.size();) {
    const auto start = body.find_first_not_of(space, pos);
    if (start == body.npos)
      break;
    std::size_t end = start;
    while (end < body.size() && space.find(body[end]) == space.npos) {
      if (body[end] == '\'' || body[end] == '"') {
        const auto closing = body.find(body[end], end + 1);
        if (closing == body.npos)
          return std::nullopt;
        end = closing + 1;
      } else
        ++end;
    }
    auto word = body.substr(start, end - start);
    auto gap = body.substr(pos, start - pos);
    if (output.empty() || provider.breaks.contains(word) ||
        gap.find('\n') != gap.npos)
      output += prefix;
    else
      output += gap;
    output += word;
    if (output.size() > CompileLimits{}.syntaxBytes)
      return std::nullopt;
    pos = end;
  }
  if (output.empty())
    return std::nullopt;
  return output + "\n" + indent(columns);
}

// Only an explicit machine-local mapping grants permission to launch an
// adapter. A package can name an installed service, never a path or arguments.
inline std::optional<toml::table> trustedFormatters() {
  const auto *name = std::getenv("GTI_TRUSTED_FORMATTERS");
  if (!name || !fs::path(name).is_absolute())
    return std::nullopt;
  return readTable(name);
}

inline void configure(FormatOptions &options, const Bindings &bindings,
                      bool autoMarkup) {
  std::optional<toml::table> trusted;
  bool loaded = false;
  for (const auto &[name, provider] : bindings) {
    if (provider.formatter.empty())
      continue;
    if (provider.formatter == "markup") {
      if (autoMarkup)
        options.markupMacros.push_back(name);
      continue;
    }
    if (!autoMarkup &&
        std::find(options.markupMacros.begin(), options.markupMacros.end(),
                  name) != options.markupMacros.end())
      continue;
    if (provider.formatter == "lines") {
      options.embeddedMacros.emplace(
          name, [provider](auto body, const auto &opts, auto columns) {
            return lines(body, provider, opts, columns);
          });
      continue;
    }
    if (!loaded) {
      trusted = trustedFormatters();
      loaded = true;
    }
    if (!trusted)
      continue;
    const auto path =
        (*trusted)["formatters"][provider.formatter].value<std::string>();
    if (!path || path->find('\0') != std::string::npos ||
        !fs::path(*path).is_absolute())
      continue;
    options.embeddedMacros.emplace(
        name,
        [program = *path](std::string_view body, const FormatOptions &opts,
                          std::size_t columns) -> std::optional<std::string> {
          const auto response = invokeProcess(
              {program}, {.captureSuccessfulOutput = true,
                          .description = "embedded formatter",
                          .workingDirectory = fs::path(program).parent_path(),
                          .environment = {{"GTI_FORMAT_INDENT_WIDTH",
                                           std::to_string(opts.indentWidth)},
                                          {"GTI_FORMAT_BASE_COLUMNS",
                                           std::to_string(columns)},
                                          {"GTI_FORMAT_INSERT_SPACES",
                                           opts.insertSpaces ? "1" : "0"}},
                          .timeout = std::chrono::milliseconds(1000),
                          .isolateProcessGroup = true,
                          .standardInput = std::string(body),
                          .captureLimit = CompileLimits{}.syntaxBytes});
          if (!response.succeeded())
            return std::nullopt;
          return response.output;
        });
  }
}
} // namespace lang::driver::embedded
