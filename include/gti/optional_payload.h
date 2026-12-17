#pragma once

#include <concepts>
#include <memory>
#include <optional>
#include <utility>

namespace lang {
// Large, infrequent payloads live out of line and copy by value.
template <typename T> class OptionalPayload {
public:
  OptionalPayload() = default;
  template <typename U>
    requires std::constructible_from<T, U &&>
  OptionalPayload(U &&value)
      : payload(std::make_unique<T>(std::forward<U>(value))) {}
  OptionalPayload(std::optional<T> value)
      : payload(value ? std::make_unique<T>(std::move(*value)) : nullptr) {}
  OptionalPayload(const OptionalPayload &other)
      : payload(other ? std::make_unique<T>(*other) : nullptr) {}
  OptionalPayload(OptionalPayload &&) noexcept = default;
  OptionalPayload &operator=(OptionalPayload other) noexcept {
    payload = std::move(other.payload);
    return *this;
  }

  [[nodiscard]] bool has_value() const { return bool(payload); }
  explicit operator bool() const { return has_value(); }
  T &operator*() { return *payload; }
  const T &operator*() const { return *payload; }
  T *operator->() { return payload.get(); }
  const T *operator->() const { return payload.get(); }
  void reset() { payload.reset(); }

  friend bool operator==(const OptionalPayload &lhs, const T &rhs) {
    return lhs && *lhs == rhs;
  }
  friend bool operator==(const OptionalPayload &lhs,
                         const OptionalPayload &rhs) {
    return lhs && rhs ? *lhs == *rhs : bool(lhs) == bool(rhs);
  }
  friend bool operator==(const OptionalPayload &lhs,
                         const std::optional<T> &rhs) {
    return lhs && rhs ? *lhs == *rhs : bool(lhs) == rhs.has_value();
  }

private:
  std::unique_ptr<T> payload;
};

} // namespace lang
