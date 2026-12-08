#include "gti/background_release.h"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace lang {
namespace {

class Releaser final {
public:
  Releaser() : thread_([this] { run(); }) {}
  // What is still waiting ends with the process.
  ~Releaser() {
    {
      const std::lock_guard lock(mutex_);
      ended_ = true;
    }
    ready_.notify_one();
    thread_.join();
    new std::vector(std::move(waiting_));
  }
  void add(std::shared_ptr<void> value) {
    {
      const std::lock_guard lock(mutex_);
      waiting_.push_back(std::move(value));
    }
    ready_.notify_one();
  }

private:
  void run() {
    std::unique_lock lock(mutex_);
    for (;;) {
      ready_.wait(lock, [this] { return ended_ || !waiting_.empty(); });
      if (ended_)
        return;
      auto value = std::move(waiting_.back());
      waiting_.pop_back();
      lock.unlock();
      value.reset();
      lock.lock();
    }
  }

  std::mutex mutex_;
  std::condition_variable ready_;
  std::vector<std::shared_ptr<void>> waiting_;
  bool ended_ = false;
  std::thread thread_;
};

std::optional<Releaser> &releaser() {
  static std::optional<Releaser> instance;
  return instance;
}

} // namespace

void BackgroundRelease::start() {
  if (!releaser())
    releaser().emplace();
}

void BackgroundRelease::release(std::shared_ptr<void> value) {
  if (value && releaser())
    releaser()->add(std::move(value));
}

} // namespace lang
