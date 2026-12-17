#pragma once

// The fixed-index states MIR dataflow keeps per block. They live here, apart
// from the analyses, so that tests/unit/mir_flow_array.cpp can check them
// against std::vector and std::set.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace lang::mir_flow {

// An array whose copies share storage. Flow states are copied for every block
// visit and retained for every block, while one block changes few elements: a
// copy is one pointer, and a write replaces the spine and one chunk, so a long
// body does not pay for its whole state at every block.
template <class T, std::size_t ChunkSize = 64> class SharedArray {
public:
  SharedArray() = default;
  SharedArray(std::size_t count, const T &fill) : count(count) {
    if (count == 0)
      return;
    Chunk chunk;
    chunk.fill(fill);
    shared = std::make_shared<Spine>((count + ChunkSize - 1) / ChunkSize,
                                     std::make_shared<Chunk>(chunk));
  }

  [[nodiscard]] std::size_t size() const { return count; }
  [[nodiscard]] const T &operator[](std::size_t index) const {
    return (*(*shared)[index / ChunkSize])[index % ChunkSize];
  }
  void set(std::size_t index, const T &value) {
    if ((*this)[index] != value)
      own(index / ChunkSize)[index % ChunkSize] = value;
  }

  // Lengthens the array to `larger` elements; the new ones are value-
  // initialized. Existing chunks stay shared. Only for an array filled with
  // T{} at construction, whose unused chunk tail is therefore T{} too.
  void grow(std::size_t larger) {
    if (larger <= count)
      return;
    const std::size_t chunks = (larger + ChunkSize - 1) / ChunkSize;
    if (!shared)
      shared = std::make_shared<Spine>();
    if (chunks > shared->size()) {
      auto blank = std::make_shared<Chunk>();
      blank->fill(T{});
      ownSpine().resize(chunks, blank);
    }
    count = larger;
  }

  // Joins every element of an array of the same size and reports whether any
  // changed. `combine` must be idempotent: shared chunks are left alone.
  template <class Combine>
  bool join(const SharedArray &from, const Combine &combine) {
    if (shared == from.shared)
      return false;
    bool changed = false;
    for (std::size_t index = 0; index < from.shared->size(); ++index) {
      const Chunk &left = *(*shared)[index];
      const Chunk &right = *(*from.shared)[index];
      if (&left == &right)
        continue;
      Chunk joined;
      std::transform(left.begin(), left.end(), right.begin(), joined.begin(),
                     combine);
      if (joined == left)
        continue;
      changed = true;
      // Taking the other side's chunk keeps the two arrays sharing it.
      if (joined == right)
        ownSpine()[index] = (*from.shared)[index];
      else
        ownSpine()[index] = std::make_shared<Chunk>(joined);
    }
    return changed;
  }

private:
  using Chunk = std::array<T, ChunkSize>;
  using Spine = std::vector<std::shared_ptr<Chunk>>;

  [[nodiscard]] Spine &ownSpine() {
    if (shared.use_count() > 1)
      shared = std::make_shared<Spine>(*shared);
    return *shared;
  }
  [[nodiscard]] Chunk &own(std::size_t index) {
    auto &chunk = ownSpine()[index];
    if (chunk.use_count() > 1)
      chunk = std::make_shared<Chunk>(*chunk);
    return *chunk;
  }

  std::size_t count = 0;
  std::shared_ptr<Spine> shared;
};

// A set of one-based IDs up to a limit fixed at construction, with copies that
// share storage.
template <class Id> class SharedIdSet {
public:
  SharedIdSet() = default;
  explicit SharedIdSet(std::size_t limit) : words(limit / 64 + 1, 0) {}

  [[nodiscard]] bool contains(Id id) const {
    return id / 64 < words.size() && ((words[id / 64] >> (id % 64)) & 1) != 0;
  }
  void insert(Id id) {
    if (id / 64 < words.size())
      words.set(id / 64, words[id / 64] | (std::uint64_t{1} << (id % 64)));
  }
  void erase(Id id) {
    if (id / 64 < words.size())
      words.set(id / 64, words[id / 64] & ~(std::uint64_t{1} << (id % 64)));
  }
  // Raises the limit to what SharedIdSet(limit) would have, adding no IDs.
  void grow(std::size_t limit) { words.grow(limit / 64 + 1); }
  // Both sets must have the same limit.
  bool unionWith(const SharedIdSet &other) {
    return words.join(other.words, [](std::uint64_t left, std::uint64_t right) {
      return left | right;
    });
  }

private:
  SharedArray<std::uint64_t, 16> words;
};

} // namespace lang::mir_flow
