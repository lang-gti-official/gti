#pragma once
#include "gti/mir_procedural.h"
#include <algorithm>

namespace lang::procedural {
inline constexpr char outsideProfile[] =
    "This operation is outside the procedural constant-execution profile.";
inline constexpr char wrongRestoration[] =
    "Constant restoration requires the exact original referent type.";
inline constexpr char unavailableDestructor[] =
    "Constant destruction requires an available source body.";
// A staged signature may be reachable but not callable at compile time.
// Its arguments still execute before the call reports RuntimeOnlyCall.
inline bool runtimeOnly(const MirFunctionInstance &fn, bool macro) {
  return fn.definitionKind != MirDefinitionKind::Source ||
         (!fn.constexprFunction && !(macro && fn.proceduralFunction)) ||
         fn.linkage != LanguageLinkage::Gti;
}
// Compile-time construction needs a complete verified initialization
// schedule. The interpreter additionally records declaration-backed text
// values. Native execution checks the same schedule on entry.
template <class Publish>
bool constructorSchedule(const MirConstructorInstance *constructor,
                         const MirClassInstance *owner, Publish publish) {
  // Every field must be initialized by this verified body. Declaration-owned
  // defaults require their own selected field-initializer execution schedule.
  if (constructor->initializers.size() != owner->declaredFields.size())
    return false;
  for (const auto &field : owner->declaredFields) {
    const auto count = std::count_if(
        constructor->initializers.begin(), constructor->initializers.end(),
        [&](const MirConstructorInitializer &initializer) {
          return initializer.kind == ConstructorInitializerTargetKind::Field &&
                 initializer.field == field.symbol &&
                 !initializer.generatedDefault &&
                 initializer.storesReference ==
                     (field.type.kind == SemanticType::Reference) &&
                 !initializer.constructorTarget;
        });
    if (count != 1)
      return false;
    // The declaration inventory is not an executable initialization. Some
    // existing constructor families still use a different MIR schedule;
    // refuse this profile before executing unless its exact field write is
    // represented. Never turn an unsupported schedule into a false
    // uninitialized-constant error after partially running the constructor.
    std::size_t writes = 0;
    for (const auto &block : constructor->body.blocks) {
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != MirInstructionKind::Initialize ||
            instruction.constructorInitializer == 0 || !instruction.destination)
          continue;
        const auto *place =
            constructor->body.findPlace(*instruction.destination);
        if (place && place->root == MirPlaceRootKind::This &&
            place->projections.size() == 1 &&
            place->projections[0].kind == MirProjectionKind::Field &&
            place->projections[0].field == field.symbol)
          ++writes;
      }
    }
    if (writes == 0 && field.type.kind == SemanticType::Reference) {
      // A stored-reference field is bound by exactly one Stored loan, the
      // sealed field-publication contract native lowering also follows.
      if (std::count_if(constructor->body.loans.begin(),
                        constructor->body.loans.end(),
                        [&](const MirLoan &loan) {
                          return loan.kind == MirLoanKind::Stored &&
                                 loan.storedField == field.symbol;
                        }) != 1)
        return false;
      continue;
    }
    if (writes == 0) {
      // A text field publishes through the constructor record rather than
      // an explicit Initialize, as the backend expects. Its exact initial
      // value is still one SSA value of this body; write it at completion.
      const auto initializer = std::find_if(
          constructor->initializers.begin(), constructor->initializers.end(),
          [&](const MirConstructorInitializer &candidate) {
            return candidate.kind == ConstructorInitializerTargetKind::Field &&
                   candidate.field == field.symbol;
          });
      const bool text =
          initializer->targetType.kind == SemanticType::StringView ||
          initializer->targetType.kind == SemanticType::CString;
      const auto value =
          text && initializer->arguments.size() == 1
              ? std::find_if(constructor->body.values.begin(),
                             constructor->body.values.end(),
                             [&](const MirValue &candidate) {
                               return candidate.sourceValue ==
                                          initializer->arguments.front() &&
                                      (candidate.info.type ==
                                           initializer->targetType ||
                                       (initializer->targetType.kind ==
                                            SemanticType::CString &&
                                        candidate.info.type.kind ==
                                            SemanticType::NullPtr));
                             })
              : constructor->body.values.end();
      if (value == constructor->body.values.end())
        return false;
      publish(field.symbol, value->id, initializer->targetType);
      continue;
    }
    if (writes != 1)
      return false;
  }
  return true;
}
// A capability on a statically resolved method describes receiver use,
// including consumption. It does not by itself imply indirect dispatch.
inline bool directInvocation(const MirInstruction &op) {
  if (!op.callableInvocation)
    return true;
  const auto kind = *op.callableInvocation;
  return (kind == CallableInvocationCapability::Read ||
          kind == CallableInvocationCapability::Mutable ||
          kind == CallableInvocationCapability::Once) &&
         op.kind == MirInstructionKind::Call && op.functionTarget &&
         op.dispatch == CallDispatch::Static;
}
// Admission and lowering must agree on the exact array that an element
// address designates. A symbol root must refer to read-only storage.
inline const MirPlace *addressedArray(const MirBody &body,
                                      const MirPlace &place) {
  if (place.projections.size() != 1 ||
      place.projections.front().kind != MirProjectionKind::Index ||
      (place.root != MirPlaceRootKind::Binding &&
       !(place.root == MirPlaceRootKind::Symbol &&
         place.access == AccessMode::ReadOnly)))
    return nullptr;
  auto base = std::ranges::find_if(body.places, [&](const auto &p) {
    return p.root == place.root && p.binding == place.binding &&
           p.symbol == place.symbol && p.projections.empty() &&
           p.type.kind == SemanticType::Array && p.type.arguments.size() == 1 &&
           p.type.arguments.front() == place.type;
  });
  return base == body.places.end() ? nullptr : &*base;
}
// An array element, or a part of one: a place a move retires by its
// path, whose cleanup the evaluator charges once and skips. A field path
// without an element is tracked by the emitter's moved-field flags.
inline bool elementPart(const MirPlace &place) {
  return std::ranges::any_of(place.projections, [](const auto &part) {
    return part.kind == MirProjectionKind::Index;
  });
}
// Canonical MIR uses an unconsumed address to check an index before
// evaluating the next index or argument. It never escapes as a pointer.
inline const MirPlace *indexGuard(const MirBody &body,
                                  const MirInstruction &op) {
  if (op.kind != MirInstructionKind::Compute ||
      op.operation != MirOperation::AddressOf || !op.result ||
      !body.usesOf(*op.result).empty() || op.operands.size() != 1 ||
      op.operands.front().kind != MirOperandKind::Address)
    return nullptr;
  auto *place = body.findPlace(op.operands.front().place);
  return place && !place->projections.empty() &&
                 place->projections.back().kind == MirProjectionKind::Index
             ? place
             : nullptr;
}
// Marks a Storage::Local formed by a source address-of, whose path operand
// is the designator it was formed through.
inline constexpr std::uint64_t formedDesignator = std::uint64_t{1} << 62;
// An address operand whose own projections select an element or field of
// the object they start from (after the last dereference, if any).
inline bool designatesSubobject(const MirBody &body, const MirOperand &arg) {
  const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
  if (!place)
    return false;
  bool selected = false;
  for (const auto &part : place->projections)
    if (part.kind == MirProjectionKind::Dereference ||
        part.kind == MirProjectionKind::RawDereference)
      selected = false;
    else if (part.kind == MirProjectionKind::Field ||
             part.kind == MirProjectionKind::Index)
      selected = true;
  return selected;
}
// The only instructions that register a host storage cell (Storage::Local
// or Static). A frame containing one releases its cells on return
// (Storage::Leave), so a later frame never reuses a cell it registered.
inline bool registersStorage(const MirBody &body, const MirInstruction &op) {
  return op.operation == MirOperation::AddressOf && !indexGuard(body, op);
}
// A use through a reference, loan or dereference re-validates the
// designator it reads (Storage::CheckPath). The worker may report a stale
// designator only at an instruction for which this holds.
inline bool readsDesignator(const MirBody &body, const MirOperand &arg) {
  if (arg.kind == MirOperandKind::Loan ||
      arg.type.kind == SemanticType::Reference)
    return true;
  const auto *place = arg.place ? body.findPlace(arg.place) : nullptr;
  return place && std::ranges::any_of(place->projections, [](const auto &part) {
           return part.kind == MirProjectionKind::Dereference ||
                  part.kind == MirProjectionKind::RawDereference;
         });
}
// Forming a reference from a vacant local fails where it is formed.
inline bool checksDesignator(const MirBody &body, const MirInstruction &op) {
  auto checks = [&](const MirOperand &arg) {
    return arg.kind == MirOperandKind::BorrowRead ||
           arg.kind == MirOperandKind::BorrowWrite ||
           readsDesignator(body, arg);
  };
  return (op.receiver && checks(*op.receiver)) ||
         std::ranges::any_of(op.operands, checks);
}
struct RawSource {
  SyntaxTokens capture;
};
// std.macro handles (RFC 0018). A file handle keeps the snapshot's read
// result, so its bytes stay fixed for the whole request.
struct MacroPackageValue {
  std::shared_ptr<const MacroPackage> package;
};
struct MacroFileValue {
  std::string path;
  MacroFileRead read;
};
using SyntaxValue =
    std::variant<SyntaxTokens, SyntaxExpression, SyntaxSpan, SyntaxBinding,
                 SyntaxDecodedString, RawSource, MacroPackageValue,
                 std::shared_ptr<const MacroFileValue>>;
static_assert(std::variant_size_v<SyntaxValue> ==
              static_cast<std::size_t>(SyntaxCategory::Count));

// The first alternatives name trusted declaration slots, never a serialized
// semantic type. Text is a borrowed argument or an owned answer, never a
// pointer transported between processes.
enum class Slot {
  Tokens,
  Expression,
  Span,
  Binding,
  DecodedString,
  Source,
  MacroPackage,
  MacroFile,
  Index,
  Boolean,
  Text,
  None
};
static_assert(static_cast<unsigned>(Slot::Index) ==
              std::variant_size_v<SyntaxValue>);
struct Signature {
  Slot result;
  std::array<Slot, 3> parameters{Slot::None, Slot::None, Slot::None};
  constexpr unsigned arity() const {
    return std::find(parameters.begin(), parameters.end(), Slot::None) -
           parameters.begin();
  }
  static SemanticType type(Slot slot,
                           const decltype(MirProceduralRequest::types) &types) {
    switch (slot) {
    case Slot::Index:
      return SemanticType::UInt64;
    case Slot::Text:
      return SemanticType::StringView;
    case Slot::Boolean:
      return SemanticType::Bool;
    case Slot::None:
      throw SyntaxError("Missing procedural type.");
    default: {
      auto &t = types.at(static_cast<unsigned>(slot));
      if (t.kind != SemanticType::Class)
        throw SyntaxError("Missing procedural declaration.");
      return t;
    }
    }
  }
};
constexpr Signature signature(IntrinsicKind kind) {
  using enum Slot;
  switch (kind) {
  case IntrinsicKind::SyntaxSize:
    return {Index, {Tokens, None, None}};
  case IntrinsicKind::SyntaxText:
    return {Text, {Tokens, None, None}};
  case IntrinsicKind::SyntaxKind:
    return {Text, {Tokens, Index, None}};
  case IntrinsicKind::SyntaxAdjacent:
    return {Boolean, {Tokens, Index, None}};
  case IntrinsicKind::SyntaxRawText:
    return {Text, {Source, None, None}};
  case IntrinsicKind::SyntaxInterpolations:
    return {Tokens, {Source, None, None}};
  case IntrinsicKind::SyntaxLex:
    return {Tokens, {Source, Index, Index}};
  case IntrinsicKind::SyntaxRawSpan:
    return {Span, {Source, Index, Index}};
  case IntrinsicKind::SyntaxSlice:
    return {Tokens, {Tokens, Index, Index}};
  case IntrinsicKind::SyntaxGroup:
    return {Tokens, {Tokens, Index, None}};
  case IntrinsicKind::SyntaxSpan:
    return {Span, {Tokens, Index, Index}};
  case IntrinsicKind::SyntaxLiteral:
  case IntrinsicKind::SyntaxStringLiteral:
  case IntrinsicKind::SyntaxPunctuation:
  case IntrinsicKind::SyntaxIdentifier:
  case IntrinsicKind::SyntaxKeyword:
    return {Tokens, {Text, Span, None}};
  case IntrinsicKind::SyntaxFresh:
    return {Binding, {Text, Span, None}};
  case IntrinsicKind::SyntaxReference:
    return {Tokens, {Binding, None, None}};
  case IntrinsicKind::SyntaxJoin:
    return {Tokens, {Tokens, Tokens, None}};
  case IntrinsicKind::SyntaxParse:
    return {Expression, {Tokens, None, None}};
  case IntrinsicKind::SyntaxSplice:
    return {Tokens, {Expression, None, None}};
  case IntrinsicKind::SyntaxFail:
    return {Expression, {Span, Text, None}};
  case IntrinsicKind::SyntaxFailRelated:
    return {Expression, {Span, Text, Span}};
  case IntrinsicKind::SyntaxReadStringLiteral:
    return {DecodedString, {Tokens, Index, None}};
  case IntrinsicKind::SyntaxStringValue:
    return {Text, {DecodedString, None, None}};
  case IntrinsicKind::SyntaxSourceSpan:
    return {Span, {DecodedString, Index, Index}};
  case IntrinsicKind::MacroCaller:
  case IntrinsicKind::MacroDefinition:
    return {MacroPackage};
  case IntrinsicKind::MacroPackageName:
    return {Text, {MacroPackage, None, None}};
  case IntrinsicKind::MacroHasDependency:
    return {Boolean, {MacroPackage, Text, None}};
  case IntrinsicKind::MacroDependency:
    return {MacroPackage, {MacroPackage, Text, None}};
  case IntrinsicKind::MacroRead:
    return {MacroFile, {MacroPackage, Text, None}};
  case IntrinsicKind::MacroFileFound:
    return {Boolean, {MacroFile, None, None}};
  case IntrinsicKind::MacroFileContents:
  case IntrinsicKind::MacroFilePath:
    return {Text, {MacroFile, None, None}};
  case IntrinsicKind::MacroFileSpan:
    return {Span, {MacroFile, Index, Index}};

  default:
    throw SyntaxError("Unknown procedural operation.");
  }
}

inline Signature serviceSignature(IntrinsicKind kind) {
  if (kind == IntrinsicKind::TextViewFromAddress)
    return {Slot::Text, {Slot::Index, Slot::Index, Slot::None}};
  if (kind == IntrinsicKind::TextViewNarrow)
    return {Slot::Text, {Slot::Text, Slot::Index, Slot::Index}};
  if (intrinsicTerminalFailureOutcome(kind))
    return kind == IntrinsicKind::Panic
               ? Signature{Slot::None, {Slot::Text, Slot::None, Slot::None}}
               : Signature{Slot::None};
  return signature(kind);
}

inline std::string terminalMessage(IntrinsicKind kind,
                                   std::string_view message = {}) {
  switch (kind) {
  case IntrinsicKind::Panic:
    return std::string(message);
  case IntrinsicKind::FailEmptyOwner:
    return "An empty owner was accessed.";
  case IntrinsicKind::FailInactiveValue:
    return "The value of an expected holding an error was accessed.";
  case IntrinsicKind::FailInactiveError:
    return "The error of an expected holding a value was accessed.";
  default:
    throw std::logic_error("invalid terminal intrinsic");
  }
}

// A tracked wrapper reports a terminal failure at its user's call site.
// Validate the actual call edge before considering this diagnostic remapping.
inline void throughCall(const MirProgram &program,
                        MirConstantEvaluation &result,
                        MirConstantEvaluation::CallSite caller) {
  if (result.failure == ConstantEvaluationFailure::Panicked &&
      result.calls.empty() && result.body.kind == MirBodyKind::Function) {
    const auto *callee = program.findFunctionInstance(result.body.owner);
    if (callee && callee->tracksCaller) {
      result.function =
          caller.body.kind == MirBodyKind::Function ? caller.body.owner : 0;
      result.body = caller.body;
      result.block = caller.block;
      result.instruction = caller.instruction;
      return;
    }
  }
  result.recordCaller(caller);
}
struct Argument {
  SyntaxValue handle;
  std::uint64_t index = 0;
  const std::string *text = nullptr;
};
struct Answer {
  std::variant<SyntaxValue, std::uint64_t, bool, std::string> value;
  ConstantEvaluationFailure failure = ConstantEvaluationFailure::None;
};

// Request-local services shared by verified MIR and native execution.
// Neither the MIR dispatch loop nor LLVM knows how to construct syntax.
// Other std.macro operations only inspect a previously issued handle.
constexpr bool requiresSnapshot(IntrinsicKind kind) {
  using enum IntrinsicKind;
  return kind == MacroCaller || kind == MacroDefinition ||
         kind == MacroHasDependency || kind == MacroDependency ||
         kind == MacroRead;
}

struct Services {
  SyntaxArena &arena;
  std::function<bool(std::size_t)> charge;
  std::optional<Diagnostic> &syntaxDiagnostic;
  MacroInputAccess *inputs;
  template <class T> static T syntaxHandle(const Argument &value) {
    if (auto handle = std::get_if<T>(&value.handle))
      return *handle;
    throw SyntaxError("Foreign or mistyped procedural capability value.");
  }
  static SyntaxValue syntaxValue(SyntaxValue value) { return value; }
  // std.macro (RFC 0018): package roots and tracked file reads. Every read
  // goes through the build's snapshot and is recorded on the invocation.
  template <typename GetArgument, typename Text, typename Index>
  Answer executeMacroInput(IntrinsicKind kind, const GetArgument &argument,
                           const Text &text, const Index &index) {

    if (requiresSnapshot(kind) && (!inputs || !inputs->snapshot ||
                                   !inputs->caller || !inputs->definition))
      throw SyntaxError(
          "File input is unavailable to this procedural invocation.");
    const auto package = [&](std::size_t i) {
      auto value = syntaxHandle<MacroPackageValue>(argument(i)).package;
      if (!value)
        throw SyntaxError("Invalid std.macro package handle.");
      return value;
    };
    const auto file = [&](std::size_t i) {
      auto value =
          syntaxHandle<std::shared_ptr<const MacroFileValue>>(argument(i));
      if (!value)
        throw SyntaxError("Invalid std.macro file handle.");
      return value;
    };
    const auto present = [&](std::size_t i) {
      auto value = file(i);
      if (value->read.status != MacroFileRead::Status::Found ||
          !value->read.contents)
        throw SyntaxError("'" + value->path + "' was not found.");
      return value;
    };
    const auto ownedText = [&](std::string_view value) -> Answer {
      if (!charge(value.size()))
        throw SyntaxLimitError(&CompileLimits::constexprSteps,
                               "Procedural constexpr-steps limit exceeded.");
      return {.value = std::string(value)};
    };
    const auto resolve =
        [&](const MacroPackage &from,
            std::string_view alias) -> std::shared_ptr<const MacroPackage> {
      for (const auto &[name, identity] : from.dependencies)
        if (name == alias)
          return inputs->snapshot->package(identity);
      return nullptr;
    };
    switch (kind) {
    case IntrinsicKind::MacroCaller:
      return {.value = syntaxValue(MacroPackageValue{inputs->caller})};
    case IntrinsicKind::MacroDefinition:
      return {.value = syntaxValue(MacroPackageValue{inputs->definition})};
    case IntrinsicKind::MacroPackageName:
      return ownedText(package(0)->name);
    case IntrinsicKind::MacroHasDependency:
      return {.value = resolve(*package(0), text(1)) != nullptr};
    case IntrinsicKind::MacroDependency: {
      auto found = resolve(*package(0), text(1));
      if (!found)
        throw SyntaxError("Package '" + package(0)->name +
                          "' has no dependency named '" + text(1) + "'.");
      return {.value = syntaxValue(MacroPackageValue{std::move(found)})};
    }
    case IntrinsicKind::MacroRead: {
      const auto root = package(0);
      const auto &path = text(1);
      if (auto error = macroPathError(path); !error.empty())
        throw SyntaxError(error);
      auto read = inputs->snapshot->read(*root, path, inputs->pending);
      if (read.status == MacroFileRead::Status::Rejected)
        throw SyntaxError(read.error);
      const bool found = read.status == MacroFileRead::Status::Found;
      if (!inputs->observe({.package = root->identity,
                            .path = path,
                            .kind = found ? MacroObservation::Kind::File
                                          : MacroObservation::Kind::Absent,
                            .digest = found ? read.digest : 0}))
        throw SyntaxError("A procedural invocation may observe at most " +
                          std::to_string(MacroInputAccess::observationLimit) +
                          " files.");
      return {.value = syntaxValue(std::make_shared<const MacroFileValue>(
                  MacroFileValue{.path = path, .read = std::move(read)}))};
    }
    case IntrinsicKind::MacroFileFound:
      return {.value = file(0)->read.status == MacroFileRead::Status::Found};
    case IntrinsicKind::MacroFileContents:
      return ownedText(*present(0)->read.contents);
    case IntrinsicKind::MacroFilePath:
      return ownedText(file(0)->path);
    case IntrinsicKind::MacroFileSpan: {
      const auto value = present(0);
      const auto &bytes = *value->read.contents;
      const auto begin = index(1), end = index(2);
      if (begin > end || end > bytes.size())
        throw SyntaxError("File span range is out of bounds.");
      if (!charge(begin))
        throw SyntaxLimitError(&CompileLimits::constexprSteps,
                               "Procedural constexpr-steps limit exceeded.");
      const auto line =
          1 + static_cast<int>(std::count(
                  bytes.begin(),
                  bytes.begin() + static_cast<std::ptrdiff_t>(begin), '\n'));
      return {.value = syntaxValue(arena.fileSpan(value->read.hostPath.string(),
                                                  begin, end, line))};
    }
    default:
      throw SyntaxError("Unknown procedural operation.");
    }
  }

  Answer invoke(IntrinsicKind kind, std::span<const Argument> args) {
    const auto argument = [&](std::size_t i) -> const Argument & {
      if (i >= args.size())
        throw SyntaxError("Missing syntax argument.");
      return args[i];
    };
    const auto tokens = [&](std::size_t i) {
      return syntaxHandle<SyntaxTokens>(argument(i));
    };
    const auto span = [&](std::size_t i) {
      return syntaxHandle<SyntaxSpan>(argument(i));
    };
    const auto decodedString = [&](std::size_t i) {
      return syntaxHandle<SyntaxDecodedString>(argument(i));
    };
    const auto text = [&](std::size_t i) -> const std::string & {
      const auto *value = argument(i).text;
      if (!value)
        throw SyntaxError("Syntax spelling requires compile-time text.");
      if (!charge(value->size()))
        throw SyntaxLimitError(&CompileLimits::constexprSteps,
                               "Procedural constexpr-steps limit exceeded.");
      return *value;
    };

    const auto index = [&](std::size_t i) { return argument(i).index; };
    const auto integer = [](std::uint64_t i) -> Answer { return {.value = i}; };
    switch (kind) {
    case IntrinsicKind::SyntaxSize:
      return integer(arena.size(tokens(0)));
    case IntrinsicKind::SyntaxText: {
      auto value = arena.text(tokens(0));
      if (!charge(value.size()))
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      return {.value = std::move(value)};
    }
    case IntrinsicKind::SyntaxKind:
      return {.value = std::string(
                  to_string(arena.token(tokens(0), index(1)).kind))};
    case IntrinsicKind::SyntaxAdjacent:
      return {.value = arena.adjacent(tokens(0), index(1))};
    case IntrinsicKind::SyntaxRawText: {
      auto raw = arena.text(syntaxHandle<RawSource>(argument(0)).capture);
      if (raw.size() < 2 || raw.front() != '{' || raw.back() != '}')
        throw SyntaxError("Invalid source capture.");
      if (!charge(raw.size()))
        throw SyntaxLimitError(&CompileLimits::constexprSteps,
                               "Procedural constexpr-steps limit exceeded.");
      return {.value = raw.substr(1, raw.size() - 2)};
    }
    case IntrinsicKind::SyntaxInterpolations: {
      const auto all = syntaxHandle<RawSource>(argument(0)).capture;
      return {.value = syntaxValue(arena.slice(all, 1, arena.size(all) - 1))};
    }
    case IntrinsicKind::SyntaxLex:
      return {.value = syntaxValue(
                  arena.lex(syntaxHandle<RawSource>(argument(0)).capture,
                            index(1), index(2)))};
    case IntrinsicKind::SyntaxRawSpan:
      return {.value = syntaxValue(
                  arena.rawSpan(syntaxHandle<RawSource>(argument(0)).capture,
                                index(1), index(2)))};
    case IntrinsicKind::SyntaxSlice:
      return {.value = syntaxValue(arena.slice(tokens(0), index(1), index(2)))};
    case IntrinsicKind::SyntaxGroup:
      return {.value = syntaxValue(arena.group(tokens(0), index(1)))};
    case IntrinsicKind::SyntaxSpan:
      return {.value = syntaxValue(arena.span(tokens(0), index(1), index(2)))};
    case IntrinsicKind::SyntaxLiteral:
      return {.value = syntaxValue(arena.literal(text(0), span(1)))};
    case IntrinsicKind::SyntaxStringLiteral:
      return {.value = syntaxValue(arena.stringLiteral(text(0), span(1)))};
    case IntrinsicKind::SyntaxPunctuation:
      return {.value = syntaxValue(arena.punctuation(text(0), span(1)))};
    case IntrinsicKind::SyntaxKeyword:
      return {.value = syntaxValue(arena.keyword(text(0), span(1)))};
    case IntrinsicKind::SyntaxIdentifier:
      return {.value = syntaxValue(arena.identifier(text(0), span(1)))};
    case IntrinsicKind::SyntaxFresh:
      return {.value = syntaxValue(arena.freshBinding(text(0), span(1)))};
    case IntrinsicKind::SyntaxReference:
      return {.value = syntaxValue(
                  arena.reference(syntaxHandle<SyntaxBinding>(argument(0))))};
    case IntrinsicKind::SyntaxJoin: {
      const std::array<SyntaxTokens, 2> parts{tokens(0), tokens(1)};
      return {.value = syntaxValue(arena.join(parts))};
    }
    case IntrinsicKind::SyntaxParse:
      return {.value = syntaxValue(arena.parse(tokens(0)))};
    case IntrinsicKind::SyntaxSplice:
      return {.value = syntaxValue(
                  arena.splice(syntaxHandle<SyntaxExpression>(argument(0))))};
    case IntrinsicKind::SyntaxReadStringLiteral:
      return {.value =
                  syntaxValue(arena.readStringLiteral(tokens(0), index(1)))};
    case IntrinsicKind::SyntaxStringValue: {
      auto value = arena.stringValue(decodedString(0));
      if (!charge(value.size()))
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      return {.value = std::string(value)};
    }
    case IntrinsicKind::SyntaxSourceSpan:
      return {.value = syntaxValue(
                  arena.sourceSpan(decodedString(0), index(1), index(2)))};
    case IntrinsicKind::MacroCaller:
    case IntrinsicKind::MacroDefinition:
    case IntrinsicKind::MacroPackageName:
    case IntrinsicKind::MacroHasDependency:
    case IntrinsicKind::MacroDependency:
    case IntrinsicKind::MacroRead:
    case IntrinsicKind::MacroFileFound:
    case IntrinsicKind::MacroFileContents:
    case IntrinsicKind::MacroFilePath:
    case IntrinsicKind::MacroFileSpan:
      return executeMacroInput(kind, argument, text, index);
    case IntrinsicKind::SyntaxFail:
      syntaxDiagnostic = arena.failure(span(0), text(1));
      throw SyntaxError(syntaxDiagnostic->message);
    case IntrinsicKind::SyntaxFailRelated: {
      const std::array<SyntaxSpan, 1> related{span(2)};
      syntaxDiagnostic = arena.failure(span(0), text(1), related);
      throw SyntaxError(syntaxDiagnostic->message);
    }
    default:
      return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
    }
  }
};
} // namespace lang::procedural
