#pragma once

#include "gti/mir.h"

#include <atomic>
#include <memory>
#include <utility>

namespace lang {

// Immutable source ownership, not verification authority. Publication is
// sticky across copies so even a weak observer cannot see a moved-out graph.
class MirSource {
public:
  MirSource() : MirSource(MirProgram{}) {}
  explicit MirSource(MirProgram program)
      : source_(std::make_shared<Source>(std::move(program))) {}
  MirSource(const MirSource &) = default;
  MirSource &operator=(const MirSource &) = default;
  MirSource(MirSource &&other) noexcept : source_(other.source_) {}
  MirSource &operator=(MirSource &&other) noexcept {
    source_ = other.source_;
    return *this;
  }

  [[nodiscard]] const MirProgram &program() const { return source_->program; }
  [[nodiscard]] std::shared_ptr<const MirProgram> share() const {
    source_->published.store(true, std::memory_order_release);
    return {source_, &source_->program};
  }
  [[nodiscard]] MirProgram take() && {
    if (source_.use_count() == 1 &&
        !source_->published.load(std::memory_order_acquire)) {
      auto source =
          std::exchange(source_, std::make_shared<Source>(MirProgram{}));
      return std::move(source->program);
    }
    return source_->program;
  }

private:
  struct Source {
    explicit Source(MirProgram value) : program(std::move(value)) {}
    MirProgram program;
    std::atomic<bool> published = false;
  };
  std::shared_ptr<Source> source_;
};

} // namespace lang
