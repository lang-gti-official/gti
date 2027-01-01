#pragma once

// RFC 0021, LC-3: where a compiler intrinsic moves borrows.
//
// An intrinsic has no body. The signature of most says everything about its
// borrows; this states the rest. Every kind has an answer, and one that no
// checked call should have says so as `incomplete`.
//
// An operation can also keep an input that no other place of its signature
// shows. Unit cases list every declaration with a result that no input supplies
// and every one with such an input, each with its reason.

#include "gti/region_scheme.h"
#include "gti/semantic_model.h"

#include <optional>
#include <string>
#include <vector>

namespace lang {

// One intrinsic call with its region types: the parameter types, packs
// expanded, and the result type. The front end records some reference
// parameters as the type they refer to, and that is accepted here.
struct IntrinsicUse {
  IntrinsicKind kind = IntrinsicKind::None;
  std::vector<RegionType> parameters;
  RegionType result;
};

struct IntrinsicFlow {
  enum class Basis {
    // The declaration's scheme applies like that of any other function. What
    // follows here is in addition to it.
    Signature,
    // The call has no declaration: `relations` is everything.
    Operation,
    // The front end replaces the call by a constant.
    Folded,
  };
  Basis basis = Basis::Signature;
  // For Signature: the function whose scheme applies. A checked call of an
  // intrinsic does not always name it.
  std::optional<SchemeOwner> declaration;

  // Between the use's regions. Slots that become equal appear both ways.
  //
  // Restoring an erased reference relates its one region to every slot of the
  // restored type. That protects what is read through the result. A store
  // through it would not show in the erased type, so the check of a body
  // refuses to restore a type whose borrows a store could replace.
  std::vector<SchemeOutlives> relations;

  // An object that enters a place of its own type, as by an assignment. What
  // that asks for depends on how the type uses each slot (LC-4).
  struct Move {
    RegionType from;
    RegionType to;
  };
  std::vector<Move> moves;

  // The call keeps this object in storage whose owner's type does not name the
  // object's type. Any of the owner's slots may stand for any slot of the
  // object. Without slots, the object may borrow only from `static`.
  struct Hidden {
    RegionType object;
    std::vector<SchemeRegion> slots;
  };
  std::optional<Hidden> hidden;

  // The call constructs an object of this type from the arguments that follow
  // the first `firstArgument` parameters, by the constructor the call selected
  // or, without one, by moving the one argument in.
  struct Construction {
    RegionType object;
    std::size_t firstArgument = 0;
  };
  std::optional<Construction> construction;

  // The call calls `callee`, whose borrow for that ends before this call does,
  // with the arguments from `firstArgument` on. What it returns flows into
  // `result`; without one it is dropped.
  struct Invocation {
    RegionType callee;
    std::size_t firstArgument = 0;
    std::optional<RegionType> result;
  };
  std::vector<Invocation> invocations;

  // The call converts a callable to a signature (LC-7, LC-9).
  struct Conversion {
    RegionType from;
    RegionType to;
    // Regions `to` binds that are the lifetime of a reference to an erased
    // object. A function that restores the object requires such a lifetime to
    // outlive what the object holds. Its callers must show that, but a caller
    // through `to` cannot even see it: `to` does not name the object's type.
    // So the author of the unsafe body that restores it asserts it, here and
    // nowhere else, and only for these regions: `from` may require that one of
    // them outlives a slot that `to` does not show. Any other requirement of
    // `from` that `to` does not state is an error, such as an argument stored
    // in the restored object.
    std::vector<SchemeRegion> erased;
  };
  std::optional<Conversion> conversion;

  // Slots of the result that nothing supplies, because it comes from an untyped
  // address. The checker must report them where the program is not unsafe; its
  // unsafe author is responsible for them (LC-10).
  std::vector<SchemeOutlives::Term> unverified;

  std::optional<std::string> incomplete;
};

[[nodiscard]] IntrinsicFlow describeIntrinsicFlow(RegionSchemeProvider &schemes,
                                                  const IntrinsicUse &use);

// `type` as its base class `base`, with the regions `type` gives that base.
// Nothing when `base` is not one of its bases.
[[nodiscard]] std::optional<RegionType>
regionTypeOfBase(RegionSchemeProvider &schemes, const RegionType &type,
                 const SemanticType &base);

} // namespace lang
