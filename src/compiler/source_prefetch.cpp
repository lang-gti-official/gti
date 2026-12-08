#include "gti/source_prefetch.h"

#include "gti/build_inputs.h"
#include "gti/lexer.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

namespace lang {
namespace {

struct Row {
  std::once_flag read;
  InputStamp stamp;
  std::optional<SourcePrefetch::File> file;
};

class Reader final {
public:
  explicit Reader(std::vector<std::filesystem::path> files)
      : files_(std::move(files)) {
    for (const auto &file : files_)
      rows_.try_emplace(file.string());
    const auto threads = std::min<std::size_t>(
        {files_.size(), std::size_t{6},
         std::max(1u, std::thread::hardware_concurrency())});
    for (std::size_t i = 0; i < threads; ++i)
      threads_.emplace_back([this] {
        const BuildInputs::Unnoted unnoted;
        for (;;) {
          const auto index = next_.fetch_add(1, std::memory_order_relaxed);
          if (index >= files_.size())
            return;
          read(files_[index], rows_.find(files_[index].string())->second);
        }
      });
  }
  ~Reader() {
    next_ = files_.size();
    for (auto &thread : threads_)
      thread.join();
  }
  std::optional<SourcePrefetch::File> take(const std::filesystem::path &path) {
    const auto found = rows_.find(path.string());
    if (found == rows_.end())
      return std::nullopt;
    auto &row = found->second;
    {
      const BuildInputs::Unnoted unnoted;
      read(path, row);
    }
    auto file = std::exchange(row.file, std::nullopt);
    if (!file)
      return std::nullopt;
    BuildInputs::note(path); // Before it is known to be unchanged.
    if (row.stamp != InputStamp::of(path))
      return std::nullopt;
    return file;
  }

private:
  static void read(const std::filesystem::path &path, Row &row) {
    std::call_once(row.read, [&] {
      row.stamp = InputStamp::of(path);
      if (row.stamp == InputStamp{})
        return;
      Lexer lexer;
      auto tokens = lexer.consume(path);
      if (!lexer.hadError() && lexer.errors().empty())
        row.file.emplace(lexer.sourceText(), std::move(tokens));
    });
  }

  std::vector<std::filesystem::path> files_;
  std::unordered_map<std::string, Row> rows_;
  std::atomic<std::size_t> next_ = 0;
  std::vector<std::thread> threads_;
};

std::optional<Reader> &reader() {
  static std::optional<Reader> instance;
  return instance;
}

} // namespace

void SourcePrefetch::start(std::vector<std::filesystem::path> files) {
  if (!reader() && !files.empty())
    reader().emplace(std::move(files));
}

std::optional<SourcePrefetch::File>
SourcePrefetch::take(const std::filesystem::path &path) {
  if (!reader())
    return std::nullopt;
  return reader()->take(path);
}

} // namespace lang
