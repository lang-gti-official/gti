#include "gti/driver/build_memo.h"
#include "gti/driver/project_records.h"

#include "gti/driver/artifact.h"

#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <system_error>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace lang::driver {
namespace {
constexpr std::string_view format = "gti-build-memo-1\n";

struct Memo {
  std::mutex mutex;
  std::filesystem::path file;
  std::map<std::string, std::string, std::less<>> facts;
  bool changed = false;
};

Memo &memo() {
  static Memo instance;
  return instance;
}
} // namespace

// A key, a tab, a value and a newline for each fact.
void BuildMemo::open(std::filesystem::path file) {
  auto &state = memo();
  const std::lock_guard lock(state.mutex);
  if (state.file == file)
    return;
  state.file = std::move(file);
  state.facts.clear();
  state.changed = false;
  std::error_code error;
  if (!std::filesystem::is_regular_file(
          std::filesystem::symlink_status(state.file, error)))
    return;
  std::ifstream input(state.file, std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(input), {}};
  if (text.empty())
    return;
  ProjectRecords::read(text);
  std::string_view rest = text;
  if (!rest.starts_with(format))
    return;
  rest.remove_prefix(format.size());
  while (!rest.empty()) {
    const auto tab = rest.find('\t');
    const auto end = rest.find('\n');
    if (end == std::string_view::npos || tab > end)
      return;
    state.facts.emplace(rest.substr(0, tab),
                        rest.substr(tab + 1, end - tab - 1));
    rest.remove_prefix(end + 1);
  }
}

std::optional<std::string> BuildMemo::find(std::string_view key) {
  auto &state = memo();
  const std::lock_guard lock(state.mutex);
  const auto found = state.facts.find(key);
  return found == state.facts.end() ? std::nullopt
                                    : std::optional(found->second);
}

void BuildMemo::set(std::string key, std::string value) {
  auto &state = memo();
  const std::lock_guard lock(state.mutex);
  if (state.file.empty() || key.find_first_of("\t\n") != std::string::npos ||
      value.find('\n') != std::string::npos)
    return;
  auto &current = state.facts[std::move(key)];
  if (current == value)
    return;
  current = std::move(value);
  state.changed = true;
}

void BuildMemo::save() {
  auto &state = memo();
  const std::lock_guard lock(state.mutex);
  std::error_code error;
  if (!state.changed ||
      !std::filesystem::is_directory(
          std::filesystem::symlink_status(state.file.parent_path(), error)))
    return;
  auto staged = state.file;
#if defined(_WIN32)
  staged += ".new";
#else
  staged += "." + std::to_string(::getpid());
#endif
  {
    std::ofstream output(staged, std::ios::binary | std::ios::trunc);
    output << format;
    for (const auto &[key, value] : state.facts)
      output << key << '\t' << value << '\n';
    if (!output.flush())
      error = std::make_error_code(std::errc::io_error);
  }
  if (!error)
    std::filesystem::rename(staged, state.file, error);
  if (error)
    std::filesystem::remove(staged, error);
  state.changed = false;
}

} // namespace lang::driver
