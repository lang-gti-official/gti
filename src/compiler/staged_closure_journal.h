#pragma once

#include <cstddef>
#include <memory>
#include <utility>

namespace lang {

// Body attempts may copy, discard or commit a deferred cache write. All
// copies share one reservation, including the only journal-owned reference to
// its verified implementation. Only a successful attempt calls take().
template <typename Value> class StagedClosureJournal {
  struct Usage {
    std::size_t count = 0;
    std::size_t bytes = 0;
  };

public:
  class Reservation {
  public:
    Reservation(std::shared_ptr<Usage> usage,
                std::shared_ptr<const Value> value, std::size_t bytes)
        : usage(std::move(usage)), value(std::move(value)), bytes(bytes) {
      ++this->usage->count;
      this->usage->bytes += bytes;
    }
    Reservation(const Reservation &) = delete;
    Reservation &operator=(const Reservation &) = delete;
    ~Reservation() { take(); }

    std::shared_ptr<const Value> take() {
      if (value) {
        --usage->count;
        usage->bytes -= bytes;
      }
      return std::move(value);
    }

  private:
    std::shared_ptr<Usage> usage;
    std::shared_ptr<const Value> value;
    std::size_t bytes;
  };

  StagedClosureJournal(std::size_t countLimit, std::size_t byteLimit)
      : countLimit(countLimit), byteLimit(byteLimit) {}

  std::shared_ptr<Reservation> reserve(std::shared_ptr<const Value> value,
                                       std::size_t bytes) {
    if (!value || usage->count >= countLimit ||
        bytes > byteLimit - usage->bytes)
      return nullptr;
    return std::make_shared<Reservation>(usage, std::move(value), bytes);
  }

  std::size_t remainingCount() const { return countLimit - usage->count; }
  std::size_t remainingBytes() const { return byteLimit - usage->bytes; }

  // Pending reservations always fit the original budget. When two large
  // implementations alternate, let one published cache hit account for up
  // to half a budget outside it. Recheck after every eviction so this
  // allowance disappears with the reused implementation. Never add credits.
  template <typename HasReused>
  bool fitsPublished(std::size_t count, std::size_t bytes,
                     HasReused hasReused) const {
    if (count > remainingCount())
      return false;
    if (bytes <= remainingBytes())
      return true;
    const auto excess = bytes - remainingBytes();
    return excess <= byteLimit / 2 && hasReused(excess);
  }

private:
  std::shared_ptr<Usage> usage = std::make_shared<Usage>();
  std::size_t countLimit;
  std::size_t byteLimit;
};
} // namespace lang
