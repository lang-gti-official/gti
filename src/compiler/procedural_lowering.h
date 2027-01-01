#pragma once
#include "gti/compile_limits.h"
#include "gti/mir.h"
#include "gti/object_layout.h"
#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

namespace llvm {
class Module;
}
namespace lang {
class VerifiedMacroUnit;

// Compiler-private scalar entry, independent of the selected application ABI.
// All words are host uint64_t. No pointers or compiler-owned objects cross it.
namespace macro_abi {
inline constexpr std::uint64_t version = 1;
inline constexpr std::uint64_t syntaxVersion = 17;
// Low 32 bits of a typed view. Scalars use SemanticType::Kind, records
// use their verified instance number and the cleanup requirement.
inline constexpr uint64_t recordTag = uint64_t{1} << 30;
// With recordTag: a cleanup-free value of another admitted kind (floating
// point, plain enum, string_view, raw pointer), stored as object bytes like
// a record. The low bits index the unit's byte-value types.
inline constexpr uint64_t byteValueTag = uint64_t{1} << 29;
inline constexpr uint64_t liveCleanup = uint64_t{1} << 31;
// Without recordTag: a region element of a type constant execution never
// holds (storageType), opaqueTag | an index into the unit's opaque types,
// never with liveCleanup. A region typed with one tracks its slots and their
// lifetimes, but no slot of it is ever filled (the host refuses a fill), so
// nothing reads, writes or cleans up its contents. Record ids and byte-value
// indexes stay below it.
inline constexpr uint64_t opaqueTag = uint64_t{1} << 28;
inline constexpr bool opaqueElement(uint64_t key) {
  return (key & opaqueTag) && !(key & recordTag);
}
// Service site zero is private to the worker, never a syntax edge.
enum class Storage : uint64_t {
  Local = 1,
  Resolve,
  Retire,
  Leave,
  Compare,
  Allocate,
  Release,
  Type,
  Advance,
  Construct,
  Destroy,
  Read,
  Relocate,
  Project,
  Rebuild,
  ResolveWrite,
  Static,
  ConstructObject,
  BorrowObject,
  AllocateOwner,
  CommitOwner,
  FindOwner,
  UpdateOwner,
  CheckOwner,
  DestroyOwner,
  ArrayElement,
  Difference,
  Erase,
  Restore,
  ErasedNodes,
  Take,
  ConstructDefault,
  CheckValue,
  ResetValue,
  CheckPath,
  // Record the current generation of a frame local on a fresh path node,
  // so a reference formed from it is re-validated when it is used. The
  // size word's top bit marks a reference, which a vacant local refuses.
  Capture,
  // A registered local's place was moved out (type word: its byte size,
  // with vacatedPart set for a field). The whole local ends its lifetime;
  // a part is recorded as moved.
  Vacate,
  // A named write into a registered local (type word: its byte size): the
  // local must hold a value outside any moved enclosing part; the write
  // restores the moved parts it covers.
  CheckWrite,
  // A member read through a record designator (aux): the member's address
  // and byte size (type word) must not overlap a moved part of the root.
  // With movedWrite, a member write (see movedWrite).
  CheckMoved,
  // A destructor's receiver inside a registered local (aux: its byte size):
  // as in the evaluator, a receiver whose lifetime ended has no source body
  // to run.
  CheckReceiver,
  // A whole object moved out through its rvalue receiver (type word: its
  // byte size). The evaluator retires the receiver's whole designator, so
  // its later cleanup is charged once and visits none of its parts.
  RetireWhole,
  // Whether the object a cleanup reaches (type word: its byte size) is
  // recorded as retired whole: answers 1 once. The cleanup skips its parts
  // only if the object's own state agrees; otherwise the record was of an
  // earlier object, and the cleanup asks again with text size 1, which ends
  // every record that shares the live object's storage.
  CheckWhole,
  // The object an active cleanup replaces through a pointer: resolves as
  // Resolve, but leaves the object's lifetime to the cleanup that reads it
  // (CheckTag), after the cleanup's own step.
  ResolveCleanup,
  // A payload enum's cleanup reads its tag (token: its registered root; no
  // token: the root holding the address). As in the evaluator, a tag whose
  // lifetime ended is an invalid operand.
  CheckTag,
  // A reference formed to an array element records the array's shape
  // (value: the array's cell; text size: count | element width << 32), as
  // ArrayElement does, so addresses formed through it are elements.
  ArrayShape,
  // A stored reference field's carrier still held unpublishedPath when it
  // was read: its constructor never published the referent's path. The
  // host fails with UnpublishedPath and the compiler reports an internal
  // error instead of charging the word.
  Unpublished,
  // The address of a part of a pointer's referent (value: its native
  // address; type word: as Local's; text size: its path, below the
  // referent's designator, which a forming Resolve recorded). As in the
  // evaluator, the address names the referent's root with the generation
  // the pointer designated, and forming it checks no lifetime: only a later
  // access does.
  Derive = 47,
  // ConstantConstructText (value: the first destination character; type:
  // the first source code unit, whose interval the caller checked; text
  // size: the count). Charges the count before any slot is touched, then
  // constructs each character in a vacant slot, in order.
  ConstructText = 48,
  // ConstantDestroyChars (value: the first character; type: the count).
  // Charges the count first, then ends each live character's lifetime from
  // the last to the first.
  DestroyChars = 49,
  // The request's own copy of a constant whose value holds addresses
  // (value: the constant's image; type: its read table, holderTable
  // below). The host allocates the copy, copies the image into it, keeps it
  // until the request ends and answers its address; native code fills the
  // addresses in (ProceduralWork::fillAddresses).
  HolderCopy = 50,
  // A read of a value at a native address (value) with a type (type: its
  // ProceduralLowering::costKey). Inside a constant's copy it charges what
  // the evaluator's import charges for that part of the constant's value
  // (transferConstant): its nodes, each address's path, and the first use
  // of each constant an address names that the request has not used yet.
  // Anywhere else it charges nothing.
  ChargeRead = 51,
  // The first use of a constant in a request (the evaluator's
  // storageLocation): one step, an allocation, a step for each of its
  // value's nodes (type), then its heap units (value).
  ConstantUse = 52
};
// A holder's read table, in words: its byte size and alignment, the entry
// and target counts, then the entries sorted by (offset, key), each
// {offset, key, cost, first target, end of targets}, then the targets, each
// {storage slot, value nodes, heap units}.
inline constexpr size_t holderHeader = 4, holderEntry = 5, holderTarget = 3;
// An array shape word (ArrayElement, ArrayShape): the length in the low 32
// bits, the element width in the next 31, and for ArrayElement whether the
// index is signed in the top bit.
inline constexpr uint64_t maxElementWidth = (uint64_t(1) << 31) - 1;
inline constexpr uint64_t arrayShape(uint64_t length, uint64_t width,
                                     bool signedIndex = false) {
  return length | width << 32 | uint64_t(signedIndex) << 63;
}
inline constexpr uint64_t shapeWidth(uint64_t shape) {
  return (shape >> 32) & maxElementWidth;
}
static_assert(static_cast<uint64_t>(Storage::Unpublished) + 1 ==
              static_cast<uint64_t>(Storage::Derive));
// Written into every stored reference carrier's path word as its
// constructor begins, before the field is published.
inline constexpr std::uint64_t unpublishedPath = ~std::uint64_t{0};
inline constexpr std::uint64_t captureReference = std::uint64_t{1} << 63;
// Marks Storage::Vacate's size word when the vacated place is a field.
inline constexpr std::uint64_t vacatedPart = std::uint64_t{1} << 63;
// ConstructObject's size word: the caller runs a constructor first, so a
// stale local designator answers 0 instead of failing (see the host).
inline constexpr std::uint64_t deferStale = std::uint64_t{1} << 63;
// CheckValue's size word for a read whose index is past its array: the
// address and size are the array's, and only a moved part that encloses
// the whole array fails, as a moved path prefix does in the evaluator.
inline constexpr std::uint64_t enclosingArray = std::uint64_t{1} << 63;
// CheckMoved's size word for a write below a pointer's referent: only a
// moved part strictly enclosing the written place fails (with
// enclosingArray: one enclosing or equal to the array whose index is past
// its end), and the write restores the moved parts it covers.
inline constexpr std::uint64_t movedWrite = std::uint64_t{1} << 62;
// With enclosingArray as well, also a borrow or loan of a part of a
// pointer's referent: the part fails only inside a moved part or as one,
// as a passed reference's referent does in the evaluator.
// CheckMoved's size word for a member read below a pointer's referent
// whose resolve deferred the referent's own path (resolveDeferPath): once
// the member is found outside every moved part, charge that path, as the
// evaluator finds a retired part before it projects the value.
inline constexpr std::uint64_t movedChargesPath = std::uint64_t{1} << 61;
// With movedChargesPath, CheckMoved's size word for the retire of a member
// moved out below a pointer's referent: bits 52..59 carry a count (the
// members below the referent, plus one). The host charges the referent's
// own path (none for a heap object's or a region slot's) together with
// that count as ONE charge, as retirePlace charges the moved part's whole
// path: a budget short of it stops before any of it (PathBudget).
inline constexpr std::uint64_t movedRetire = std::uint64_t{1} << 60;
inline constexpr unsigned movedRetireShift = 52;
inline constexpr std::uint64_t movedRetireCountMask = 0xff;
// Resolve's access word for a borrow of a pointer's referent: check the
// referent as an access does, charge nothing, and answer (TextSize) the
// designator of the object the pointer names, as a reference's.
inline constexpr std::uint64_t resolveDesignator = std::uint64_t{1} << 31;
// Resolve's aux >> 32 has one meaning for every caller: the number of
// members the access selects below the pointer's referent. Encoders set it
// to that count and never OR a second count into it. With resolveCharges the
// host charges it once the pointer resolves; without, the caller charged it
// already and the host refunds it where the evaluator fails before selecting
// (a null pointer, a released allocation, a destroyed owned object, an
// index past the array).
// Resolve's access word for a part of a pointer's referent: the members
// (aux >> 32) are not yet charged. The host charges them once the pointer
// resolves (a released allocation, a destroyed owned object or an index past
// the array fails first), before the checks the evaluator makes only after
// the whole locate.
inline constexpr std::uint64_t resolveCharges = std::uint64_t{1} << 30;
// Resolve's access word (with bit 0) while an address of a part of the
// referent is formed: the evaluator resolves the pointer (a null pointer, a
// released allocation, a destroyed owned object or an index past the array
// fails) but checks no lifetime, which only an access through the address
// does (Storage::Derive). It leaves the access size 0.
inline constexpr std::uint64_t resolveForming = std::uint64_t{1} << 29;
// With resolveForming only (forming carries no size): the address formed is
// the referent itself (&*p, &p[i]). The evaluator's AddressOf then projects
// an element pointer's array from its root again, as for any element's
// address (Storage::ArrayElement), and the host answers the designator the
// address is: the element, or a plain address where that projection runs
// out.
inline constexpr std::uint64_t resolveFormingWhole = 2;
// Advance's mode bit with the same meaning for an indexed referent's parts.
inline constexpr std::uint64_t advanceCharges = 8;
// Advance's mode bit (with mode 4 or 6) while an address of a part of the
// indexed referent is formed: as resolveForming, an object whose lifetime
// ended still answers its element.
inline constexpr std::uint64_t advanceForming = 16;
// Resolve's access word and Advance's mode bit: a signed index below the
// pointer's referent is negative. The evaluator fails there with invalid
// operands after locating the referent in a live frame, before it checks
// the object's lifetime, so an ended referent fails the same way.
inline constexpr std::uint64_t resolveNegative = std::uint64_t{1} << 28;
inline constexpr std::uint64_t advanceNegative = 32;
// Resolve's access word for a member read below the referent (with
// resolveCharges): the referent's own path is not charged here but by the
// Storage::CheckMoved that follows (movedChargesPath), after its check.
inline constexpr std::uint64_t resolveDeferPath = std::uint64_t{1} << 27;
// Resolve's access word carries the accessed byte size shifted left by one,
// below its lowest flag bit (resolveNegative); a larger access is not
// lowered (every emitter that sends a size checks resolveSizeFits), never
// truncated.
inline constexpr std::uint64_t resolveSizeLimit = resolveDeferPath >> 1;
inline constexpr bool resolveSizeFits(std::uint64_t size) {
  return size < resolveSizeLimit;
}
// Storage::CheckValue's aux without a root token: an owner's value inside
// the object a replacement through a pointer cleans up, which fails if that
// object had ended (Storage::ResolveCleanup).
inline constexpr std::uint64_t replacedObject = std::uint64_t{1} << 61;
inline constexpr std::uint64_t rootSymbol = std::uint64_t{1} << 62;
// On an address's root token: the root binding is a reference, whose own
// storage is not the object the address names. The object's root is the
// capture on the address's path; without one the host refuses the address
// where it is formed rather than give it the reference's root.
inline constexpr std::uint64_t rootBorrowed = std::uint64_t{1} << 63;
// The whole root token of an address formed from a method's receiver
// (`&this.f`) whose object carries no capture origin: the one ordinary
// address the host may still root by frame and address. No other address
// gets an anonymous root; the second publish designates the receiver.
inline constexpr std::uint64_t rootReceiver = rootBorrowed | rootSymbol;
inline constexpr unsigned maxFrames = 64;
// Entry scratch of at most this many words is a stack array of the entry.
// Larger scratch is request-owned host memory: the request names its size,
// and the worker passes a zeroed block of that many words, preceded by its
// word count, in the Scratch word. It charges nothing and is freed when the
// request ends.
inline constexpr std::size_t stackScratchWords = 1024;
inline constexpr std::size_t maxScratchWords = std::size_t(1) << 24;
// The Version word an entry with host scratch compares, so a host that does
// not supply the block is refused (Invalid). Entries with stack scratch keep
// syntaxVersion and are unchanged.
inline constexpr std::uint64_t hostedScratchVersion = syntaxVersion + 1;
inline constexpr std::uint64_t entryVersion(bool hostedScratch) {
  return hostedScratch ? hostedScratchVersion : syntaxVersion;
}
// Native limits of the engine's own, fixed on every host (backend.md, "Native
// limits"). The interpreter has none of them.
// One value, local or owned object is smaller than this many bytes: as with
// a Rust procedural macro, whose locals share an 8 MiB stack. Checked before
// a unit is emitted (checkProceduralSizes).
inline constexpr std::uint64_t objectLimit = std::uint64_t{8} << 20;
// The frames of the calls in progress together take at most this many bytes.
// A frame counts what its body was emitted with, an upper bound of the
// machine frame (boundProceduralFrames). Every body adds its own count to
// StackBytes before it uses its frame, so a request never reaches the end of
// the stack the host gives it.
inline constexpr std::uint64_t stackLimit = std::uint64_t{1} << 30;
// In StackBytes after a body refused to run: its frame would pass stackLimit.
// The bits below hold the bytes needed.
inline constexpr std::uint64_t stackExhausted = std::uint64_t{1} << 63;
// The live objects of a request (owned objects, the elements of constant
// allocations, a constant's copies) take at most this many bytes.
inline constexpr std::uint64_t memoryLimit = std::uint64_t{1} << 30;
enum Word : unsigned {
  Version,
  Input,
  StepLimit,
  DepthLimit,
  Steps,
  Depth,
  Result,
  Failure,
  Owner,
  Block,
  Instruction,
  Site,
  Detail,
  Trace,
  Words = Trace + 3 * maxFrames
};
// A syntax entry extends the scalar packet. The function address is
// supplied only by the worker, never serialized or controlled by GTI.
enum SyntaxWord : unsigned {
  RequestIdentity = Trace,
  Generation,
  Callback,
  Invocations,
  ServiceSite,
  First,
  Second,
  Third,
  Answer,
  // Text addresses and lengths are private to the worker process. Only
  // references to derived values are returned to the compiler.
  TextSize,
  // Entry-local storage for logical paths. Never serialized.
  Scratch,
  // One-based checked target layout index, zero if none was observed.
  NativeLayout,
  // The registered root object a local storage service names, zero if the
  // place is not rooted at a local or static: its binding or symbol in the
  // low 32 bits, its byte size above, and rootSymbol for a static. Roots
  // are identified by registration, never by address: a record and its
  // first field share one, and empty objects may share one.
  RootToken,
  // The root object's native base address.
  RootBase,
  // The bytes of the frames in progress (stackLimit), with stackExhausted
  // once they would pass it.
  StackBytes,
  SyntaxWords
};
// Append exactly one triple per permitted caller. The fixed scalar
// demonstration keeps its original packet layout and admission policy.
inline size_t maxSyntaxDepth() {
  return compileLimitInfo(&CompileLimits::constexprDepth).maximum;
}
inline size_t syntaxWords(size_t depth) { return SyntaxWords + 3 * depth; }
using Service = std::uint32_t (*)(std::uint64_t *, std::uint64_t) noexcept;
enum Limit : std::uint64_t {
  ArgumentBudget = 1,
  DispatchBudget,
  DepthBudget,
  ReceiverBudget,
  ValueBudget,
  FieldBudget,
  PathBudget,
  AddressBudget,
  HeapBudget,
  RebuildBudget,
  RegionBudget,
  RangeBudget,
  VacantSlot,
  OccupiedSlot,
  PayloadSelectBudget,
  // Retired (were SwapLocateBudget and SwapPathBudget): a swap's operand
  // locate fails as any other path does, since the evaluator reports a
  // limit reached while locating as the limit. Kept so later details keep
  // their values.
  RetiredDetail16,
  RetiredDetail17,
  CleanupDepthBudget,
  IndexedLifetime,
  // Retired (was DestroyedReceiver): a destructor receiver that ended now
  // fails as NonConstantReference. Kept so later details keep their values.
  RetiredDetail20,
  // Storage::Unpublished: a carrier's path word the host never issued.
  UnpublishedPath,
  // An address with no registered root, capture origin or owner that the
  // emitter did not mark as receiver-rooted.
  UnrootedAddress,
  // A cleanup could not reach its destructor's receiver: the path to it is
  // longer than the steps left. Site carries the cleanup level.
  CleanupPathBudget,
  // Storage::CheckPath: a path through a payload node checked with no
  // referent address, so its variants cannot be (fails closed).
  UncheckedVariant
};
enum Status : std::uint32_t { Invalid, Success, Failed };
using Entry = std::uint32_t (*)(std::uint64_t *, std::uint64_t);
} // namespace macro_abi

class ProceduralLowering final {
public:
  // Admission owns its proof. As with VerifiedLoweredProgram, copies cannot
  // leave an empty moved-from seal.
  ProceduralLowering(std::shared_ptr<const VerifiedMacroUnit>,
                     HirFunctionInstanceId);
  static ProceduralLowering macro(std::shared_ptr<const VerifiedMacroUnit>);
  struct ServiceSite {
    MirInstructionId id;
    IntrinsicKind kind;
    unsigned arity;
    HirFunctionInstanceId owner;
    MirBlockId block;
    MirInstructionId instruction;
    bool operator==(const ServiceSite &) const = default;
  };
  std::span<const ServiceSite> services() const { return services_; }
  const ServiceSite &serviceSite(HirFunctionInstanceId, MirInstructionId) const;
  const auto &literals() const { return literals_; }
  bool isMacro() const { return macro_; }
  bool isHandle(const SemanticType &) const;
  bool erasedObject(const SemanticType &) const;
  size_t referentTag(const MirInstruction &) const;
  const MirDropType *cleanup(MirBodyAddress, const MirInstruction &) const;
  size_t fieldCount(SymbolId) const;
  size_t fieldPosition(SymbolId) const;
  bool referenceField(SymbolId symbol) const {
    return referenceFields_.contains(symbol);
  }
  bool canRebuild(size_t remaining) const {
    return maxRebuildWidth > remaining;
  }
  uint64_t elementKey(const SemanticType &) const;
  // A cleanup-free value that is neither an integer, bool nor char nor a
  // record, kept as object bytes (macro_abi::byteValueTag).
  bool byteValue(const SemanticType &) const;
  // Whether objects of the type are stored as bytes the caller writes
  // (records and byte values), not as host scalars.
  bool objectBytes(const SemanticType &type) const {
    return elementKey(type) & macro_abi::recordTag;
  }
  bool storageCall(const MirInstruction &) const;
  static bool localAccess(const MirInstruction &);
  bool refusesCall(const MirInstruction &) const;
  // Refused when reached: the failure the evaluator gives at this
  // instruction every time it reaches it, decided by the instruction's
  // shape alone, after the same charges and before any effect. The unit is
  // admitted; only the failing edge is emitted. Never an operation the
  // evaluator can complete.
  std::optional<ConstantEvaluationFailure>
  refusal(const MirInstruction &) const;
  // An array aggregate the evaluator builds from constants (arrayValue)
  // fails right after charging its length when a given element is a
  // request-local pointer, owner or syntax handle: its constant conversion
  // (convertConstantToType) takes only a nullptr_t value into a read-only
  // pointer. refusal() reports it (UnsupportedType).
  bool refusesAggregate(const MirInstruction &) const;
  // Whether the evaluator refuses the instruction by its own type
  // (storageType), right after its step: UnsupportedType.
  bool refusesType(const MirInstruction &) const;
  // refusesType, or an instruction never reached because only a refused
  // one could produce the value or fill the local it uses. Emitted as the
  // same failing edge; its callees are not part of the unit.
  bool unstorable(const MirInstruction &) const;
  // The failure the evaluator meets at a block's terminator, right after
  // its step, as it reads a place it cannot hold: UnsupportedType, before
  // any charge.
  std::optional<ConstantEvaluationFailure>
  refusesTerminator(const MirBody &, const MirBlock &) const;
  // The element a raw pointer's region is typed and resolved with: the
  // pointee's element key, or for a type constant execution cannot hold,
  // an opaque one (macro_abi::opaqueTag). 0 when neither applies.
  uint64_t regionKey(const SemanticType &) const;
  bool refusesConstruction(MirBodyAddress) const;
  // Whether the body binds a parameter pack with a reference element. The
  // evaluator keeps no storage for one: entering the body fails at its
  // entry, after the arguments are checked and before the pack is bound.
  bool refusesPackBinding(MirBodyAddress) const;
  // The detail the evaluator fails with (UnsupportedType) as it enters the
  // body, after the depth check and before any argument: a cleanup
  // obligation of a type it cannot hold, then a loan of a place it cannot
  // hold or one bound to a carrier's cleanup. Null when it enters.
  const char *refusesEntry(MirBodyAddress) const;
  bool hasOwners() const { return owners_; }
  // Whether a reference into a payload enum's variant can outlive that
  // variant: the unit borrows a variant's field and accesses memory through
  // a pointer, the only way to replace an enum a reference still borrows,
  // or forms an address through a pointer, which may outlive the borrow.
  // Each access through a reference then checks the variants on its path.
  bool checksVariants() const { return payloadBorrows_ && rawAccess_; }
  // Whether the unit forms a payload node (a borrow of a variant's field),
  // the only source of a variant check's failure.
  bool borrowsPayloads() const { return payloadBorrows_; }
  // Whether a value of this type can contain an object whose address is
  // taken somewhere in the unit, so take, construct or destroy can change
  // its generation. References formed from such a local are captured.
  bool mayHoldCell(const SemanticType &) const;
  // Locals of a body whose generation can change: those addressed in it,
  // and those borrowed in it whose type may hold an addressed cell (a
  // callee can take, construct or destroy them through the reference).
  std::set<HirBindingId> trackedLocals(const MirBody &) const;
  // Whether a body of the unit moves a whole object of this class type out
  // through an rvalue receiver (Storage::RetireWhole).
  bool movedWhole(const SemanticType &type) const {
    return std::ranges::find(movedWhole_, type) != movedWhole_.end();
  }
  // Whether a body of the unit moves an array element of this type out
  // (Storage::RetireWhole): the evaluator retires the element's path.
  bool movedElement(const SemanticType &type) const {
    return std::ranges::find(movedElements_, type) != movedElements_.end();
  }
  // Whether a body of the unit moves a field of this type out of its
  // receiver (Storage::RetireWhole): the evaluator retires the field's path
  // in the frame that owns the receiver, so a cleanup in any later frame is
  // charged once and skipped.
  bool movedField(const SemanticType &type) const {
    return std::ranges::find(movedFields_, type) != movedFields_.end();
  }
  // Whether the end of an object of this type runs a cleanup. Only that
  // cleanup consumes a Storage::RetireWhole record, so an object without one
  // must not leave it for whatever its storage holds next.
  bool endsWithCleanup(const SemanticType &) const;
  // Whether any part is moved out of an object in this request.
  bool movesFields() const { return !movedFields_.empty(); }
  struct LayoutFact {
    ObjectLayout object;
    size_t observation;
  };
  LayoutFact layout(const SemanticType &) const;
  // Private packet IDs share a namespace across callable body kinds.
  uint32_t frame(MirBodyAddress) const;
  MirBodyAddress address(uint64_t frame) const;
  struct Work {
    bool value = false, path = false;
    size_t bulk = 0;
  };
  Work work(MirBodyAddress, MirBlockId, const MirInstruction *) const;
  size_t scratchSize() const {
    return 2 + arguments_ + storage_.size() + 2 * fills_.size();
  }
  // The slot that records that a constant's addresses were filled in. It is
  // separate from the constant's first-use charge (storageSlot).
  size_t fillSlot(SymbolId symbol) const {
    return 2 + arguments_ + storage_.size() + 2 * fills_.at(symbol);
  }
  // The slot holding the address of the request's own copy of a constant
  // whose value holds addresses (the entry allocates it).
  size_t copySlot(SymbolId symbol) const { return fillSlot(symbol) + 1; }
  const std::map<SymbolId, size_t> &addressHoldingConstants() const {
    return fills_;
  }
  size_t storageSlot(SymbolId symbol) const {
    return 2 + arguments_ + storage_.at(symbol);
  }

  const VerifiedMacroUnit &unit() const { return *unit_; }
  // The source name of one of the unit's functions, for messages.
  [[nodiscard]] std::string_view functionName(HirFunctionInstanceId id) const;
  ProceduralLowering(const ProceduralLowering &) = default;
  ProceduralLowering &operator=(const ProceduralLowering &) = delete;
  // A copy that holds no unit, kept by a cache of prepared plans so that the
  // cache never keeps a unit alive. Only attached() and retainedBytes()
  // may be called on it.
  [[nodiscard]] ProceduralLowering detached() const {
    ProceduralLowering copy(*this);
    copy.unit_.reset();
    return copy;
  }
  // Estimate the detached plan's own tables, without retaining the MIR.
  [[nodiscard]] size_t retainedBytes() const;
  // A copy for the unit this plan was made from, or a new verified unit with
  // the same planIdentity(). The producer digest alone deliberately allows
  // different symbol numbers. The saved plan must still be pristine.
  [[nodiscard]] ProceduralLowering
  attached(std::shared_ptr<const VerifiedMacroUnit> unit) const {
    ProceduralLowering copy(*this);
    copy.unit_ = std::move(unit);
    return copy;
  }
  const MirProgram &mir() const;
  const TargetInfo &host() const;
  HirFunctionInstanceId root() const { return root_; }
  std::span<const MirBodyAddress> bodies() const { return bodies_; }
  std::string symbol() const;
  // The constants whose values hold addresses that a constant's value
  // addresses, transitively, with the constant itself last if it holds any;
  // each comes after every constant it addresses. Empty for a constant that
  // holds no address. Native code fills their addresses in on first use.
  const std::vector<SymbolId> &addressHolders(SymbolId symbol) const {
    static const std::vector<SymbolId> none;
    auto found = addressHolders_.find(symbol);
    return found == addressHolders_.end() ? none : found->second;
  }
  // Every constant native storage holds: those the bodies name and those
  // their values address.
  const std::map<SymbolId, size_t> &constantStorage() const { return storage_; }
  // A type's key in the read tables of the constants whose values hold
  // addresses, zero for a type no read of such a constant charges
  // (Storage::ChargeRead).
  uint64_t costKey(const SemanticType &type) const {
    auto found = std::ranges::find(costTypes_, type);
    return found == costTypes_.end() ? 0
                                     : uint64_t(found - costTypes_.begin()) + 1;
  }

  // The unit's class instance of this type, the first in program order, as a
  // scan of classInstances() finds it; nullptr if none or not a class.
  const MirClassInstance *classRecord(const SemanticType &) const;
  // A fact about a type that depends on the unit alone, kept once found so
  // that a type's walk is made once (procedural_lowering.cpp).
  enum class TypeFact : unsigned char { Supported, Storage };
  std::optional<bool> knownFact(const SemanticType &, TypeFact) const;
  void noteFact(const SemanticType &, TypeFact, bool) const;

private:
  ProceduralLowering(std::shared_ptr<const VerifiedMacroUnit>,
                     HirFunctionInstanceId, bool);
  struct KnownType {
    SemanticType type;
    signed char facts[2] = {-1, -1};
  };
  // Keyed by kind and class or enum id; equal types share a key.
  mutable std::map<std::pair<unsigned, std::uint64_t>, std::vector<KnownType>>
      knownTypes_;
  // classInstances() positions by class id, in program order; built on
  // first use.
  mutable std::multimap<std::uint64_t, std::size_t> classIndex_;
  mutable bool classIndexed_ = false;
  size_t arguments_ = 0;
  std::map<SymbolId, size_t> storage_;
  std::map<SymbolId, std::vector<SymbolId>> addressHolders_;
  std::map<SymbolId, size_t> fills_;
  std::vector<SemanticType> costTypes_;
  std::set<SymbolId> referenceFields_;
  bool macro_;
  bool owners_ = false;
  bool payloadBorrows_ = false;
  bool rawAccess_ = false;
  std::set<SemanticType::Kind> cellTypes_;
  std::vector<SemanticType> referents_;
  std::vector<SemanticType> movedWhole_;
  // Byte-value types in the order their keys were first formed.
  mutable std::vector<SemanticType> byteTypes_;
  mutable std::vector<SemanticType> opaqueTypes_;
  std::vector<SemanticType> movedElements_;
  std::vector<SemanticType> movedFields_;
  std::vector<ServiceSite> services_;
  std::vector<std::string> literals_;
  std::shared_ptr<const VerifiedMacroUnit> unit_;
  HirFunctionInstanceId root_;
  size_t maxRebuildWidth = 0;
  std::vector<MirBodyAddress> bodies_;
};

[[nodiscard]] ConstantEvaluationFailure
proceduralFailure(const MirInstruction &, DefinedFailureCode);

// A macro image that breaks an invariant of its own emission: a compiler
// defect, reported as an internal compiler error, never as a refusal.
struct ProceduralImageDefect : std::logic_error {
  using std::logic_error::logic_error;
};
// Throws ProceduralImageDefect if a macro image's data addresses anything
// but text. ProceduralObject::emit runs it on every macro image; it is the
// only producer of macro images, and its one caller (the worker engine)
// reports the defect as proceduralImageDefectReport, then aborts.
void checkMacroImage(const llvm::Module &);
std::string proceduralImageDefectReport(std::string_view macro,
                                        std::string_view defect);

class ProceduralObject final {
public:
  static ProceduralObject emit(const ProceduralLowering &,
                               std::string *ir = nullptr);
  const ProceduralLowering &plan() const { return plan_; }
  const std::string &bytes() const { return bytes_; }

private:
  ProceduralObject(const ProceduralLowering &plan, std::string bytes)
      : plan_(plan), bytes_(std::move(bytes)) {}
  ProceduralLowering plan_;
  std::string bytes_;
};
} // namespace lang
