#pragma once

#include <memory>
#include <type_traits>
#include <utility>

namespace lang {

// Destroys what a stage leaves behind on another thread, so that the next one
// need not wait for it. Values must remain valid until stop() drains the queue;
// the project driver calls stop() before process-wide state is destroyed. A
// process that has not started() the thread destroys values in place.
class BackgroundRelease final {
public:
  BackgroundRelease() = delete;
  static void start();
  static void stop();
  static void release(std::shared_ptr<void> value);
  template <typename T>
    requires(!std::is_lvalue_reference_v<T>)
  static void release(T &&value) {
    release(std::shared_ptr<void>(std::make_shared<T>(std::move(value))));
  }
};

} // namespace lang
