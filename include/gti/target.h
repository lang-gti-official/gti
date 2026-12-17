#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace lang {

enum class ExecutionProfile {
  SingleThreaded,
  Concurrent,
};

[[nodiscard]] std::string_view executionProfileName(ExecutionProfile profile);

[[nodiscard]] std::optional<ExecutionProfile>
parseExecutionProfile(std::string_view text);

enum class TargetProperty {
  Os,
  Vendor,
  Arch,
};

[[nodiscard]] std::string_view targetPropertyName(TargetProperty property);

[[nodiscard]] std::optional<TargetProperty>
parseTargetProperty(std::string_view text);

enum class TargetEndianness : std::uint8_t {
  Little,
  Big,
};

[[nodiscard]] std::string_view
targetEndiannessName(TargetEndianness endianness);

// These are the scalar representation domains whose layout is a current GTI
// language fact. Source types that are not represented here do not yet have a
// public layout contract.
enum class TargetScalarKind : std::uint8_t {
  Bool,
  Char,
  Int8,
  Int16,
  Int32,
  Int64,
  UInt8,
  UInt16,
  UInt32,
  UInt64,
  Float32,
  Float64,
  Pointer,
  Count,
};

inline constexpr std::size_t targetScalarKindCount =
    static_cast<std::size_t>(TargetScalarKind::Count);

// Native C declaration identity is independent of GTI's numeric value domain:
// long and long long can have the same width without being the same C type.
// Size/pointer typedefs retain their public spelling here; the target query
// supplies the underlying declaration identity rather than guessing from width.
enum class NativeCScalarKind : std::uint8_t {
  None,
  Bool,
  Char,
  SignedChar,
  UnsignedChar,
  Short,
  UnsignedShort,
  Int,
  UnsignedInt,
  Long,
  UnsignedLong,
  LongLong,
  UnsignedLongLong,
  Float,
  Double,
  Size,
  Ptrdiff,
  Intptr,
  Uintptr,
  Count,
};

[[nodiscard]] std::string_view nativeCScalarKindName(NativeCScalarKind kind);
[[nodiscard]] std::string_view
nativeCScalarDeclarationName(NativeCScalarKind kind);
[[nodiscard]] std::optional<NativeCScalarKind>
parseNativeCScalarKind(std::string_view name);

[[nodiscard]] std::string_view targetScalarKindName(TargetScalarKind kind);

struct TargetTypeLayout {
  std::uint32_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;
  std::uint32_t preferredAlignmentBytes = 0;

  friend bool operator==(const TargetTypeLayout &,
                         const TargetTypeLayout &) = default;
};

struct TargetCScalarInfo {
  NativeCScalarKind declarationKind = NativeCScalarKind::None;
  TargetScalarKind valueKind = TargetScalarKind::Count;
  TargetTypeLayout layout{};

  friend bool operator==(const TargetCScalarInfo &,
                         const TargetCScalarInfo &) = default;
};

// A backend-neutral, immutable description of the representation facts GTI
// currently supports. The default is the canonical 64-bit little-endian
// scalar layout used by every accepted target triple. An unsupported value is
// explicit and must be rejected before semantic analysis or code generation.
class TargetDataLayout final {
public:
  constexpr TargetDataLayout()
      : scalarLayouts({TargetTypeLayout{1, 1, 1}, TargetTypeLayout{1, 1, 1},
                       TargetTypeLayout{1, 1, 1}, TargetTypeLayout{2, 2, 2},
                       TargetTypeLayout{4, 4, 4}, TargetTypeLayout{8, 8, 8},
                       TargetTypeLayout{1, 1, 1}, TargetTypeLayout{2, 2, 2},
                       TargetTypeLayout{4, 4, 4}, TargetTypeLayout{8, 8, 8},
                       TargetTypeLayout{4, 4, 4}, TargetTypeLayout{8, 8, 8},
                       TargetTypeLayout{8, 8, 8}}) {}

  [[nodiscard]] static constexpr TargetDataLayout canonical64LittleEndian() {
    return TargetDataLayout{};
  }

  [[nodiscard]] static constexpr TargetDataLayout unsupported() {
    TargetDataLayout result;
    result.supported_ = false;
    result.pointerWidthBits_ = 0;
    return result;
  }

  [[nodiscard]] constexpr bool supported() const { return supported_; }

  [[nodiscard]] constexpr TargetEndianness endianness() const {
    return endianness_;
  }

  [[nodiscard]] constexpr bool littleEndian() const {
    return endianness_ == TargetEndianness::Little;
  }

  [[nodiscard]] constexpr std::uint32_t pointerWidthBits() const {
    return pointerWidthBits_;
  }

  [[nodiscard]] constexpr std::optional<TargetTypeLayout>
  scalarLayout(TargetScalarKind kind) const {
    const std::size_t index = static_cast<std::size_t>(kind);
    if (!supported_ || index >= scalarLayouts.size()) {
      return std::nullopt;
    }
    return scalarLayouts[index];
  }

  friend bool operator==(const TargetDataLayout &,
                         const TargetDataLayout &) = default;

private:
  bool supported_ = true;
  TargetEndianness endianness_ = TargetEndianness::Little;
  std::uint32_t pointerWidthBits_ = 64;
  std::array<TargetTypeLayout, targetScalarKindCount> scalarLayouts;
};

// Immutable source selection inputs. The profile is the consumer's choice,
// independent of target ABI, optimizer level and debug symbols.
struct BuildFacts {
  std::string profile = "direct";
  unsigned optimization = 0;
  bool debugInfo = false;
  bool test = false;
  bool operator==(const BuildFacts &) const = default;

  [[nodiscard]] std::optional<bool> boolean(std::string_view name) const;
  [[nodiscard]] std::string key() const;
};

struct TargetInfo {
  std::string os;
  std::string vendor;
  std::string arch;
  TargetDataLayout dataLayout{};
  ExecutionProfile executionProfile = ExecutionProfile::SingleThreaded;
  struct RuntimeCapabilities {
    bool threads = false;

    friend bool operator==(const RuntimeCapabilities &,
                           const RuntimeCapabilities &) = default;
  } runtimeCapabilities;
  BuildFacts build{};

  friend bool operator==(const TargetInfo &, const TargetInfo &) = default;

  [[nodiscard]] std::string_view value(TargetProperty property) const;

  [[nodiscard]] bool supported() const;

  // C ABI facts for accepted targets only. This is not a query of the host
  // compiler's sizeof/typedefs and must remain usable during cross analysis.
  [[nodiscard]] std::optional<TargetCScalarInfo>
  nativeCScalar(NativeCScalarKind kind) const;

  // Native identity of the existing fixed-width C ABI scalar vocabulary.
  // In particular, int64_t is long on Linux and long long on macOS/Windows.
  // This permits canonical source aliases without collapsing distinct native
  // families or inventing two source types with the same native identity.
  [[nodiscard]] std::optional<NativeCScalarKind>
  fixedCScalarIdentity(TargetScalarKind kind) const;

  [[nodiscard]] static TargetInfo host();
};

enum class TargetTripleError : std::uint8_t {
  None,
  Malformed,
  UnsupportedArchitecture,
  UnsupportedEndianness,
  UnsupportedOperatingSystem,
};

[[nodiscard]] std::string_view
targetTripleErrorMessage(TargetTripleError error);

struct TargetTripleParseResult {
  std::optional<TargetInfo> target;
  TargetTripleError error = TargetTripleError::None;

  [[nodiscard]] bool succeeded() const { return target.has_value(); }
};

// Parses and normalizes an explicit target triple such as "arm64-apple-macos"
// into GTI's target vocabulary (aarch64 -> arm64, darwin/macosx -> macos).
// The detailed form preserves why a triple was rejected; the optional wrapper
// remains for callers that only need success or failure.
[[nodiscard]] TargetTripleParseResult
parseTargetTripleResult(std::string_view text);

[[nodiscard]] std::optional<TargetInfo>
parseTargetTriple(std::string_view text);

// True when parseTargetTriple can parse triples. Retained as a capability API
// for callers even though LLVM support is mandatory.
[[nodiscard]] bool targetTripleParsingAvailable();

} // namespace lang
