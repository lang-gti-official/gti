#include "gti/diagnostic.h"

#include "diagnostic_registry.h"
#include "source_text.h"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace lang {

std::size_t errorDiagnosticCount(std::span<const Diagnostic> diagnostics) {
  return std::ranges::count_if(diagnostics, [](const Diagnostic &diagnostic) {
    return diagnostic.severity == DiagnosticSeverity::Error;
  });
}

bool errorLimitReached(std::span<const Diagnostic> diagnostics,
                       std::size_t limit) {
  return limit != 0 && errorDiagnosticCount(diagnostics) >= limit;
}

bool applyErrorLimit(std::vector<Diagnostic> &diagnostics, std::size_t limit) {
  if (!errorLimitReached(diagnostics, limit))
    return false;
  std::size_t errors = 0;
  auto end = diagnostics.begin();
  for (; end != diagnostics.end(); ++end) {
    if (end->severity == DiagnosticSeverity::Error && ++errors == limit) {
      ++end;
      break;
    }
  }
  diagnostics.erase(end, diagnostics.end());
  Diagnostic terminal =
      makeDiagnostic(DiagnosticId::AnalysisErrorLimit,
                     diagnostics.back().primary, {std::to_string(limit)});
  terminal.hints.emplace_back("Use --error-limit <n> to change the limit, or "
                              "--error-limit 0 for unlimited errors.");
  diagnostics.push_back(std::move(terminal));
  return true;
}

WarningPolicy::WarningPolicy(std::vector<std::string> disabledGroups)
    : disabledWarningGroups(std::move(disabledGroups)) {
  std::ranges::sort(disabledWarningGroups);
  const auto duplicate = std::ranges::unique(disabledWarningGroups).begin();
  disabledWarningGroups.erase(duplicate, disabledWarningGroups.end());
}

const std::vector<std::string> &WarningPolicy::disabledGroups() const {
  return disabledWarningGroups;
}

bool WarningPolicy::suppresses(const Diagnostic &diagnostic) const {
  return diagnostic.severity == DiagnosticSeverity::Warning &&
         !diagnostic.group.empty() &&
         std::ranges::binary_search(disabledWarningGroups, diagnostic.group);
}

bool isKnownWarningGroup(std::string_view group) {
  return std::ranges::any_of(
      diagnosticDescriptors, [group](const DiagnosticDescriptor &descriptor) {
        return descriptor.severity == DiagnosticSeverity::Warning &&
               descriptor.group == group;
      });
}

SourceSpan tokenSpan(const Token &token) {
  const std::size_t length = token.sourceLength ? token.sourceLength
                             : token.generated  ? 1
                                                : token.lexeme.size();
  return {token.source.text(), token.position, token.position + length,
          token.line};
}

Diagnostic makeDiagnostic(std::string code, DiagnosticPhase phase,
                          SourceSpan primary, std::string message) {
  return {.code = std::move(code),
          .phase = phase,
          .primary = std::move(primary),
          .message = std::move(message)};
}

namespace {

std::string
formatDiagnosticMessage(const DiagnosticDescriptor &descriptor,
                        std::initializer_list<std::string_view> arguments) {
  if (arguments.size() != descriptor.argumentCount) {
    throw std::invalid_argument("diagnostic format argument count mismatch");
  }
  std::string result(descriptor.messageFormat);
  std::size_t index = 0;
  for (const std::string_view argument : arguments) {
    const std::string placeholder = "{" + std::to_string(index++) + "}";
    for (std::size_t position = result.find(placeholder);
         position != std::string::npos;
         position = result.find(placeholder, position + argument.size())) {
      result.replace(position, placeholder.size(), argument);
    }
  }
  return result;
}

} // namespace

Diagnostic makeDiagnostic(DiagnosticId id, SourceSpan primary,
                          std::initializer_list<std::string_view> arguments) {
  const DiagnosticDescriptor &descriptor = diagnosticDescriptor(id);
  Diagnostic diagnostic = makeDiagnostic(
      std::string(descriptor.code), descriptor.phase, std::move(primary),
      formatDiagnosticMessage(descriptor, arguments));
  diagnostic.severity = descriptor.severity;
  diagnostic.group = descriptor.group;
  return diagnostic;
}

Diagnostic makeDiagnostic(DiagnosticId id, const Token &token,
                          std::initializer_list<std::string_view> arguments) {
  return makeDiagnostic(id, tokenSpan(token), arguments);
}

Diagnostic makeDiagnostic(std::string code, DiagnosticPhase phase,
                          const Token &token, std::string message) {
  return makeDiagnostic(std::move(code), phase, tokenSpan(token),
                        std::move(message));
}

void SourceManager::clear() { sources.clear(); }

void SourceManager::set(std::string name, std::string source) {
  Entry entry{std::move(source), {}};
  entry.lineStarts.push_back(0);
  for (std::size_t index = 0; index < entry.text.size(); ++index) {
    if (entry.text[index] == '\n') {
      entry.lineStarts.push_back(index + 1);
    }
  }
  sources.insert_or_assign(std::move(name), std::move(entry));
}

const std::string *SourceManager::find(std::string_view name) const {
  const Entry *entry = findEntry(name);
  return entry == nullptr ? nullptr : &entry->text;
}

std::vector<std::string> SourceManager::names() const {
  std::vector<std::string> result;
  result.reserve(sources.size());
  for (const auto &[name, _] : sources) {
    result.push_back(name);
  }
  return result;
}

SourceLocation SourceManager::locate(const SourceSpan &span) const {
  const Entry *entry = findEntry(span.source);
  if (entry == nullptr) {
    return {.line = static_cast<std::size_t>(std::max(span.line, 1))};
  }

  const std::string &source = entry->text;
  const std::size_t offset = std::min(span.start, source.size());
  const auto next = std::upper_bound(entry->lineStarts.begin(),
                                     entry->lineStarts.end(), offset);
  const std::size_t lineIndex =
      static_cast<std::size_t>(std::distance(entry->lineStarts.begin(), next)) -
      1;

  SourceLocation location;
  location.line = lineIndex + 1;
  location.lineStart = entry->lineStarts[lineIndex];
  location.lineEnd = lineIndex + 1 < entry->lineStarts.size()
                         ? entry->lineStarts[lineIndex + 1] - 1
                         : source.size();
  if (location.lineEnd > location.lineStart &&
      source[location.lineEnd - 1] == '\r') {
    --location.lineEnd;
  }

  location.column = 1;
  for (std::size_t index = location.lineStart; index < offset;) {
    const source_text::Utf8Scalar scalar =
        source_text::decodeUtf8(source, index);
    const std::size_t length = scalar.valid ? scalar.length : 1;
    index += std::min(length, offset - index);
    ++location.column;
  }
  return location;
}

std::string_view SourceManager::line(const SourceSpan &span) const {
  const Entry *entry = findEntry(span.source);
  if (entry == nullptr) {
    return {};
  }
  const SourceLocation location = locate(span);
  return std::string_view(entry->text)
      .substr(location.lineStart, location.lineEnd - location.lineStart);
}

const SourceManager::Entry *
SourceManager::findEntry(std::string_view name) const {
  const auto found = sources.find(name);
  return found == sources.end() ? nullptr : &found->second;
}

} // namespace lang
