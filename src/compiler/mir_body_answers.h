#pragma once

#include "mir_kept_inputs.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lang::mir_detail {

// What callers ask of a body that this program omits, beside its retaining
// stores. An application's previous build derived every answer from the body
// and wrote them into its record. Zero is the receiver or the new object, and
// each parameter is one more than its index.
struct BodyAnswers {
  using Routes = KeptInputs::Routes;
  // `mirCallerReach`.
  static constexpr std::size_t reach = static_cast<std::size_t>(-1);
  // Static storage, by the symbol that names it in this program.
  static constexpr std::size_t statics = std::size_t{1} << 62;
  // What a capture refers to, by its index.
  static constexpr std::size_t captures = std::size_t{1} << 61;
  struct Kept {
    std::size_t input = 0;
    bool lent = false;
    bool direct = false;
    Routes routes = 0;
  };

  // Where it may leave a borrow, if every store is known.
  std::optional<std::vector<std::size_t>> targets;
  // The parameters whose contents it stores nowhere outside itself.
  std::vector<std::size_t> unkept;
  // `MirRetainingStoreEffects::returnedOriginsBesideOverrides`.
  std::optional<std::vector<std::size_t>> returned;
  // `copiedReferenceParameter`.
  std::optional<std::size_t> copied;
  // The inputs whose owned contents it reads (`ownedContentEntry`).
  std::vector<std::size_t> owned;
  // The inputs it may keep in storage that no store names.
  std::vector<Kept> kept;
  // A constructor or destructor writes outside the object.
  bool outside = false;

  [[nodiscard]] bool keeps(std::size_t input, bool lent, bool direct,
                           Routes routes) const;
  [[nodiscard]] std::string text() const;
  // Nothing if the record has none, as a package's has not.
  [[nodiscard]] static std::optional<BodyAnswers> read(std::string_view record);
};

// The part of a record that starts with `name`, without it. Nothing if the
// record has no such part.
[[nodiscard]] std::optional<std::string_view>
recordPart(std::string_view record, std::string_view name);

// In the record of a function: it, or something it calls, puts text or a
// reference in storage whose layout does not show it. Without the mark, no
// body that the producer checked does.
inline constexpr std::string_view ownedTextMark = "o:";
void markOwnedText(std::string &record);

// A record names static storage by a symbol, which only one program has. This
// is the record with each such name replaced by what `rename` makes of it, or
// nothing if it makes nothing of one. `mark` precedes a name in the record.
inline constexpr char symbolMark = 's';
inline constexpr char staticsMark = '@';
[[nodiscard]] std::optional<std::string>
renameStatics(std::string_view record, char mark,
              const std::function<std::string(std::string_view)> &rename);

// The record of a body, for the callers in a program that omits it. Nothing if
// some place in it has no name there.
[[nodiscard]] std::optional<std::string>
bodyRecord(const MirProgram &program, const MirFunctionInstance &function,
           MirCarrierAnalysis &analysis, KeptInputs &kept);
[[nodiscard]] std::optional<std::string>
bodyRecord(const MirProgram &program, const MirConstructorInstance &constructor,
           MirCarrierAnalysis &analysis, KeptInputs &kept);
[[nodiscard]] std::optional<std::string>
bodyRecord(const MirProgram &program, const MirDestructorInstance &destructor,
           MirCarrierAnalysis &analysis, KeptInputs &kept);
// The same for a lambda, whose captures count as its first input.
[[nodiscard]] std::optional<std::string>
bodyRecord(const MirProgram &program, const MirLambdaInstance &lambda,
           MirCarrierAnalysis &analysis, KeptInputs &kept);

} // namespace lang::mir_detail
