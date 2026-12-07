#include "compiler_heap.h"

#if defined(__APPLE__) && defined(__aarch64__)
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer)
#define GTI_COMPILER_HEAP
#endif
#endif

#ifdef GTI_COMPILER_HEAP
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <os/lock.h>
#include <pthread.h>
#include <sys/mman.h>

namespace lang::cli {
namespace {

// Only addresses in this region are the heap's.
constexpr std::uintptr_t regionBase = 0x100000000000;
constexpr std::size_t regionBytes = std::size_t{64} << 30;
constexpr std::size_t spanBytes = 64 << 10;
constexpr std::size_t spanCount = regionBytes / spanBytes;
constexpr std::size_t largestBlock = spanBytes / 2;
constexpr std::size_t classes = 85;
// Blocks of one class a thread keeps before it shares them.
constexpr std::size_t sharedBatchBytes = 256 << 10;

constexpr std::size_t blockClass(std::size_t size) {
  if (size <= 1024)
    return size <= 16 ? 1 : (size + 15) / 16;
  // Four classes for each doubling.
  const unsigned power = std::bit_width(size - 1) - 1;
  return 65 + (power - 10) * 4 + (((size - 1) >> (power - 2)) & 3);
}

constexpr std::size_t classBytes(std::size_t index) {
  if (index <= 64)
    return index * 16;
  const std::size_t step = index - 65;
  return (std::size_t{1} << (step / 4 + 8)) * (step % 4 + 5);
}
static_assert(classBytes(blockClass(1025)) == 1280);
static_assert(classBytes(blockClass(2048)) == 2048);
static_assert(classBytes(blockClass(2049)) == 2560);
static_assert(blockClass(largestBlock) == classes - 1);

struct Block {
  Block *next;
  Block *batch;
};

struct Cache {
  Block *free[classes];
  std::size_t count[classes];
  char *fresh[classes];
  char *end[classes];
  Cache *next;
};

struct Span {
  Span *next;
  std::size_t count;
};

constinit bool started = false;
constinit std::atomic<std::uintptr_t> nextSpan = regionBase;
// Zero: not the start of a block. Below `classes`: a span of small blocks.
// Otherwise a large block of (value - classes) spans.
constinit std::uint32_t *spans = nullptr;

constinit os_unfair_lock heapLock = OS_UNFAIR_LOCK_INIT;
constinit Block *batches[classes] = {};
constinit Span *freeSpans[256] = {};
constinit Span *freeBigSpans = nullptr;
constinit Cache *idleCaches = nullptr;

constinit thread_local Cache *threadCache = nullptr;
pthread_key_t cacheKey;

std::size_t spanOf(std::uintptr_t address) {
  return (address - regionBase) / spanBytes;
}

void *freshSpans(std::size_t count) {
  const auto result = nextSpan.fetch_add(count * spanBytes);
  if (result + count * spanBytes > regionBase + regionBytes)
    return nullptr;
  return reinterpret_cast<void *>(result);
}

void releaseCache(void *cache) {
  threadCache = nullptr;
  os_unfair_lock_lock(&heapLock);
  static_cast<Cache *>(cache)->next = idleCaches;
  idleCaches = static_cast<Cache *>(cache);
  os_unfair_lock_unlock(&heapLock);
}

[[gnu::noinline]] Cache *acquireCache() {
  os_unfair_lock_lock(&heapLock);
  Cache *cache = idleCaches;
  if (cache)
    idleCaches = cache->next;
  os_unfair_lock_unlock(&heapLock);
  if (!cache)
    cache = static_cast<Cache *>(std::calloc(1, sizeof(Cache)));
  threadCache = cache;
  pthread_setspecific(cacheKey, cache);
  return cache;
}

[[gnu::noinline]] void *refill(Cache &cache, std::size_t index) {
  os_unfair_lock_lock(&heapLock);
  Block *batch = batches[index];
  if (batch)
    batches[index] = batch->batch;
  os_unfair_lock_unlock(&heapLock);
  if (batch) {
    cache.free[index] = batch->next;
    cache.count[index] = 0;
    return batch;
  }
  auto *span = static_cast<char *>(freshSpans(1));
  if (!span)
    return nullptr;
  spans[spanOf(reinterpret_cast<std::uintptr_t>(span))] =
      static_cast<std::uint32_t>(index);
  const std::size_t bytes = classBytes(index);
  cache.fresh[index] = span + bytes;
  cache.end[index] = span + spanBytes / bytes * bytes;
  return span;
}

void *allocateSmall(std::size_t index) {
  Cache *cache = threadCache;
  if (!cache) [[unlikely]]
    cache = acquireCache();
  if (Block *block = cache->free[index]) [[likely]] {
    cache->free[index] = block->next;
    if (cache->count[index])
      --cache->count[index];
    return block;
  }
  char *fresh = cache->fresh[index];
  if (fresh != cache->end[index]) [[likely]] {
    cache->fresh[index] = fresh + classBytes(index);
    return fresh;
  }
  return refill(*cache, index);
}

[[gnu::noinline]] void *allocateLarge(std::size_t size) {
  const std::size_t count = (size + spanBytes - 1) / spanBytes;
  Span *found = nullptr;
  os_unfair_lock_lock(&heapLock);
  for (std::size_t have = count; have < 256 && !found; ++have)
    if ((found = freeSpans[have]))
      freeSpans[have] = found->next;
  if (!found)
    for (Span **link = &freeBigSpans; *link; link = &(*link)->next)
      if ((*link)->count >= count) {
        found = *link;
        *link = found->next;
        break;
      }
  if (found && found->count > count) {
    auto *rest = reinterpret_cast<Span *>(reinterpret_cast<char *>(found) +
                                          count * spanBytes);
    rest->count = found->count - count;
    Span *&list = rest->count < 256 ? freeSpans[rest->count] : freeBigSpans;
    rest->next = list;
    list = rest;
  }
  os_unfair_lock_unlock(&heapLock);
  void *result = found ? found : freshSpans(count);
  if (result)
    spans[spanOf(reinterpret_cast<std::uintptr_t>(result))] =
        static_cast<std::uint32_t>(classes + count);
  return result;
}

void *allocate(std::size_t size) {
  if (!started) [[unlikely]]
    return std::malloc(size ? size : 1);
  return size <= largestBlock ? allocateSmall(blockClass(size))
                              : allocateLarge(size);
}

void *allocateAligned(std::size_t size, std::size_t alignment) {
  if (!started || alignment > spanBytes) {
    void *result = nullptr;
    return posix_memalign(&result, alignment < 16 ? 16 : alignment, size) == 0
               ? result
               : nullptr;
  }
  if (alignment <= 16)
    return allocate(size);
  // Blocks of a power of two lie at multiples of their size.
  const std::size_t rounded =
      std::bit_ceil(size < alignment ? alignment : size);
  return rounded <= largestBlock ? allocateSmall(blockClass(rounded))
                                 : allocateLarge(size);
}

[[gnu::noinline]] void shareBlocks(Cache &cache, std::size_t index) {
  Block *block = cache.free[index];
  cache.free[index] = nullptr;
  cache.count[index] = 0;
  os_unfair_lock_lock(&heapLock);
  block->batch = batches[index];
  batches[index] = block;
  os_unfair_lock_unlock(&heapLock);
}

void release(void *pointer) {
  const auto address = reinterpret_cast<std::uintptr_t>(pointer);
  if (address - regionBase >= regionBytes) {
    std::free(pointer);
    return;
  }
  const std::uint32_t kind = spans[spanOf(address)];
  if (kind < classes) [[likely]] {
    Cache *cache = threadCache;
    if (!cache) [[unlikely]]
      cache = acquireCache();
    auto *block = static_cast<Block *>(pointer);
    block->next = cache->free[kind];
    cache->free[kind] = block;
    if (++cache->count[kind] * classBytes(kind) > sharedBatchBytes) [[unlikely]]
      shareBlocks(*cache, kind);
    return;
  }
  auto *span = static_cast<Span *>(pointer);
  const std::size_t count = kind - classes;
  os_unfair_lock_lock(&heapLock);
  span->count = count;
  Span *&list = count < 256 ? freeSpans[count] : freeBigSpans;
  span->next = list;
  list = span;
  os_unfair_lock_unlock(&heapLock);
}

void *required(void *result) {
  if (!result)
    throw std::bad_alloc();
  return result;
}

// The region and its span table, or nothing when something else is there.
bool reserve() {
  void *region = mmap(reinterpret_cast<void *>(regionBase), regionBytes,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (region != reinterpret_cast<void *>(regionBase)) {
    if (region != MAP_FAILED)
      munmap(region, regionBytes);
    return false;
  }
  void *table =
      mmap(nullptr, spanCount * sizeof(*spans), PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (table == MAP_FAILED || pthread_key_create(&cacheKey, releaseCache) != 0)
    return false;
  spans = static_cast<std::uint32_t *>(table);
  pthread_atfork([] { os_unfair_lock_lock(&heapLock); },
                 [] { os_unfair_lock_unlock(&heapLock); },
                 [] { heapLock = OS_UNFAIR_LOCK_INIT; });
  return true;
}

} // namespace

void startCompilerHeap() { started = started || reserve(); }

} // namespace lang::cli

using lang::cli::allocate;
using lang::cli::allocateAligned;
using lang::cli::release;
using lang::cli::required;

void *operator new(std::size_t size) { return required(allocate(size)); }
void *operator new[](std::size_t size) { return required(allocate(size)); }
void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
  return allocate(size);
}
void *operator new[](std::size_t size, const std::nothrow_t &) noexcept {
  return allocate(size);
}
void *operator new(std::size_t size, std::align_val_t alignment) {
  return required(allocateAligned(size, static_cast<std::size_t>(alignment)));
}
void *operator new[](std::size_t size, std::align_val_t alignment) {
  return required(allocateAligned(size, static_cast<std::size_t>(alignment)));
}
void *operator new(std::size_t size, std::align_val_t alignment,
                   const std::nothrow_t &) noexcept {
  return allocateAligned(size, static_cast<std::size_t>(alignment));
}
void *operator new[](std::size_t size, std::align_val_t alignment,
                     const std::nothrow_t &) noexcept {
  return allocateAligned(size, static_cast<std::size_t>(alignment));
}
void operator delete(void *pointer) noexcept { release(pointer); }
void operator delete[](void *pointer) noexcept { release(pointer); }
void operator delete(void *pointer, const std::nothrow_t &) noexcept {
  release(pointer);
}
void operator delete[](void *pointer, const std::nothrow_t &) noexcept {
  release(pointer);
}
void operator delete(void *pointer, std::size_t) noexcept { release(pointer); }
void operator delete[](void *pointer, std::size_t) noexcept {
  release(pointer);
}
void operator delete(void *pointer, std::align_val_t) noexcept {
  release(pointer);
}
void operator delete[](void *pointer, std::align_val_t) noexcept {
  release(pointer);
}
void operator delete(void *pointer, std::size_t, std::align_val_t) noexcept {
  release(pointer);
}
void operator delete[](void *pointer, std::size_t, std::align_val_t) noexcept {
  release(pointer);
}
void operator delete(void *pointer, std::align_val_t,
                     const std::nothrow_t &) noexcept {
  release(pointer);
}
void operator delete[](void *pointer, std::align_val_t,
                       const std::nothrow_t &) noexcept {
  release(pointer);
}

#else

namespace lang::cli {
void startCompilerHeap() {}
} // namespace lang::cli

#endif
