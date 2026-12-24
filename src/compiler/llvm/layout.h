#pragma once

#include "session.h"

#include <llvm/IR/DerivedTypes.h>

#include <map>
#include <optional>
#include <span>
#include <unordered_map>

namespace lang::native_llvm {

// One target layout for counted text in both executable and data-only objects.
[[nodiscard]] llvm::StructType *textViewType(llvm::LLVMContext &context);

struct TypeLayout {
  llvm::Type *value = nullptr;
  llvm::Type *storage = nullptr;
  std::uint64_t size = 0;
  std::uint64_t alignment = 1;
  std::uint64_t stride = 0;
  bool addressOnly = false;
  std::vector<std::uint64_t> fieldOffsets;
};

// Storage facts shared by initialization, atomic operations and host parking.
// This private scalar representation is not a C/C++ atomic-object ABI.
struct AtomicStorageLayout {
  SemanticType element;
  TypeLayout object;
  llvm::IntegerType *lane = nullptr;
};

struct MutexStorageLayout {
  SemanticType element;
  TypeLayout object;
  unsigned nativeIndex = 0;
  unsigned payloadIndex = 1;
  unsigned payloadActiveIndex = 2;
  static constexpr unsigned shellLive = 1;
  static constexpr unsigned payloadLive = 2;
};

struct PayloadLayout {
  TypeLayout type;
  llvm::StructType *storage = nullptr;
  std::vector<llvm::StructType *> variants;
  unsigned tagIndex = 0;
  unsigned payloadIndex = 1;
  // Verified variants have consecutive indices strictly below this encoding.
  // It denotes representation-only empty/moved state, never a source case.
  static constexpr std::uint32_t inactive = UINT32_MAX;
};

// Private representation only. Allocation, atomics and typed cleanup share
// these indices; this is not an exported or persistent ABI.
struct SharedOwnerLayout {
  TypeLayout handle;
  TypeLayout block;
  unsigned handleBlock = 0;
  unsigned handleView = 1;
  unsigned blockStrong = 0;
  unsigned blockAllocation = 1;
};

// Representation only: an operations descriptor and a cached interface address
// accompany inline bytes. Relocation must recompute that address, not copy it.
struct PolymorphicStorageLayout {
  TypeLayout type;
  unsigned operationsIndex = 0;
  unsigned interfaceIndex = 1;
  unsigned payloadIndex = 2;
  std::uint64_t capacity = 0;
  std::uint64_t payloadAlignment = 1;
};

// Draft RFC 0015: one async frame is one block of storage, a heap allocation
// or a child-frame slot of its caller's frame (MIR placement). The header
// comes first; the result follows at its own alignment, then the frame's
// slots in the order the resume body's emission supplies them. Private
// representation only: frames never cross a compiled-library boundary.
struct AsyncFrameLayout {
  // {resume entry, next, waiter, state, done, flags, park, storage, wait,
  // wait token, sibling, group}. The compiler writes resume, state, done and
  // storage (1 when the frame lives in its caller's frame, 0 when it is a
  // heap allocation the take releases); every other field is std.async's,
  // read and written through the header accessors and zero at creation (64
  // bytes on 64-bit targets; storage fills what was padding).
  llvm::StructType *header = nullptr;
  static constexpr unsigned resumeIndex = 0;
  static constexpr unsigned nextIndex = 1;
  static constexpr unsigned waiterIndex = 2;
  static constexpr unsigned stateIndex = 3;
  static constexpr unsigned doneIndex = 4;
  static constexpr unsigned flagsIndex = 5;
  static constexpr unsigned parkIndex = 6;
  static constexpr unsigned storageIndex = 7;
  static constexpr unsigned waitIndex = 8;
  static constexpr unsigned waitTokenIndex = 9;
  static constexpr unsigned siblingIndex = 10;
  static constexpr unsigned groupIndex = 11;
  std::uint64_t resultOffset = 0;
  std::uint64_t size = 0;
  std::uint64_t alignment = 1;
  std::vector<std::uint64_t> slotOffsets;
};

struct AsyncFrameSlot {
  std::uint64_t size = 0;
  std::uint64_t alignment = 1;
};

struct BaseSubobjectLayout {
  SemanticType type = SemanticType::Unknown;
  std::uint64_t offset = 0;
  std::vector<unsigned> indices;
  friend bool operator==(const BaseSubobjectLayout &,
                         const BaseSubobjectLayout &) = default;
};

struct DispatchLocation {
  BaseSubobjectLayout owner;
  unsigned index = 0;
  friend bool operator==(const DispatchLocation &,
                         const DispatchLocation &) = default;
};

struct FieldSubobjectLayout {
  BaseSubobjectLayout owner;
  unsigned index = 0;
  SemanticType type = SemanticType::Unknown;
  std::uint64_t offset = 0;
};

// All layout queries, allocation sizes and ABI address-only choices share this
// session-owned map. Opaque LLVM declarations are allocated before their
// bodies.
class Layouts final {
public:
  [[nodiscard]] TypeLayout get(const SemanticType &type);
  [[nodiscard]] AtomicStorageLayout atomicStorage(const SemanticType &type);
  [[nodiscard]] MutexStorageLayout mutexStorage(const SemanticType &type);
  [[nodiscard]] const PayloadLayout &payload(const SemanticType &type);
  [[nodiscard]] llvm::PointerType *pointer() const;
  [[nodiscard]] const SharedOwnerLayout &sharedOwner();
  [[nodiscard]] PolymorphicStorageLayout
  polymorphicStorage(const SemanticType &type);
  [[nodiscard]] const MirClassInstance &
  instance(const SemanticType &type) const;
  [[nodiscard]] llvm::StructType *proceduralReference() const;
  [[nodiscard]] unsigned fieldIndex(const SemanticType &type,
                                    SymbolId field) const;
  [[nodiscard]] unsigned baseIndex(const SemanticType &type,
                                   HirClassInstanceId base) const;
  [[nodiscard]] std::optional<unsigned>
  activeIndex(const SemanticType &type) const;
  [[nodiscard]] std::optional<unsigned>
  inactivePointerIndex(const SemanticType &type) const;
  [[nodiscard]] bool hasActiveState(const SemanticType &type) const;
  [[nodiscard]] unsigned captureIndex(const SemanticType &type,
                                      std::size_t capture) const;
  [[nodiscard]] std::optional<unsigned>
  dispatchIndex(const SemanticType &type) const;
  [[nodiscard]] std::optional<DispatchLocation>
  dispatchLocation(const SemanticType &type);
  [[nodiscard]] const HirBaseInstance *
  primaryBase(const SemanticType &type) const;
  [[nodiscard]] BaseSubobjectLayout
  basePath(const SemanticType &type, std::span<const HirClassInstanceId> path);
  // `context` names the emission site, so an internal failure identifies the
  // operation that asserted the relationship rather than only the types.
  [[nodiscard]] BaseSubobjectLayout baseSubobject(const SemanticType &source,
                                                  const SemanticType &target,
                                                  const char *context = "");
  // Answers whether `target` is actually a sealed base subobject of `source`.
  // An unrelated pair is an ordinary negative answer, so a shape probe can
  // decline without an internal failure; malformed sealed input still fails
  // closed. Emission paths keep `baseSubobject`, whose absent base remains an
  // upstream producer error rather than an unsupported program.
  [[nodiscard]] std::optional<BaseSubobjectLayout>
  findBaseSubobject(const SemanticType &source, const SemanticType &target);
  [[nodiscard]] FieldSubobjectLayout fieldSubobject(const SemanticType &source,
                                                    SymbolId field);
  // The frame of an async function whose body returns `result`. The header
  // and result offset depend on `result` alone, so task operations compute
  // them without knowing which function produced the frame.
  [[nodiscard]] AsyncFrameLayout
  asyncFrame(const SemanticType &result,
             std::span<const AsyncFrameSlot> slots = {});

private:
  friend class Session;
  explicit Layouts(Session &session);
  Layouts(const Layouts &) = delete;
  Layouts &operator=(const Layouts &) = delete;
  struct Record {
    const MirClassInstance *instance = nullptr;
    llvm::StructType *storage = nullptr;
    bool building = false;
    std::optional<TypeLayout> layout;
  };
  struct LambdaRecord {
    const MirLambdaInstance *instance = nullptr;
    llvm::StructType *storage = nullptr;
    bool building = false;
    std::optional<TypeLayout> layout;
  };
  Session &session;
  llvm::StructType *textView_ = nullptr;
  std::optional<SharedOwnerLayout> sharedOwner_;
  std::map<HirClassInstanceId, Record> records;
  std::unordered_map<ClassId, std::vector<HirClassInstanceId>> classes;
  struct PayloadRecord {
    bool building = false;
    std::optional<PayloadLayout> layout;
  };
  std::map<const MirPayloadEnum *, PayloadRecord> payloads;
  std::map<HirLambdaId, LambdaRecord> lambdas;
  [[nodiscard]] TypeLayout record(const SemanticType &type);
  [[nodiscard]] TypeLayout closure(const SemanticType &type);
  [[nodiscard]] BaseSubobjectLayout findSubobject(const SemanticType &source,
                                                  HirClassInstanceId base,
                                                  SymbolId field,
                                                  const char *context = "");
  // Shared traversal. `std::nullopt` means the requested subobject is absent;
  // ambiguous or unsealed identity still throws.
  [[nodiscard]] std::optional<BaseSubobjectLayout>
  lookupSubobject(const SemanticType &source, HirClassInstanceId base,
                  SymbolId field);
  [[nodiscard]] TypeLayout describe(llvm::Type *storage,
                                    bool addressOnly = false,
                                    llvm::Type *value = nullptr) const;
};

} // namespace lang::native_llvm
