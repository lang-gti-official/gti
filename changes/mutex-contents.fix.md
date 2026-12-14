A std::mutex keeps the borrows of the value moved into it, so a view of a
  local can no longer outlive or watch its owner change through the mutex.
