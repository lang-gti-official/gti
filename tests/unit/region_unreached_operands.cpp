// Reasons of the borrow check (RFC 0021) for no verdict that are about MIR of
// another form than lowering makes. As in region_unreached_reasons.cpp, each
// case changes one fact of a real program.
#include "region_forged.h"

#include <memory>
#include <set>
#include <utility>

namespace {
using namespace region_forged;

using Change = std::function<bool(MirBody &, MirInstruction &)>;

// Changes every instruction of `kind` where `change` finds something to change.
std::function<void(Facts &)> each(MirInstructionKind kind, Change change) {
  return [=](Facts &facts) {
    eachInstruction(facts, [&](MirBody &body, MirInstruction &one) {
      if (one.kind == kind && change(body, one))
        ++facts.changes;
    });
  };
}
std::function<void(Facts &)>
eachPlace(const std::function<bool(MirPlace &)> &change) {
  return [=](Facts &facts) {
    eachBody(facts, [&](MirBody &body) {
      for (MirPlace &place : body.places)
        if (change(place))
          ++facts.changes;
    });
  };
}
std::function<void(Facts &)>
eachEnd(const std::function<bool(MirBody &, MirTerminator &)> &change) {
  return [=](Facts &facts) {
    eachBody(facts, [&](MirBody &body) {
      for (MirBlock &block : body.blocks)
        if (block.reachable && change(body, block.terminator))
          ++facts.changes;
    });
  };
}
// Changes the scheme of each declaration of `kind`.
std::function<void(Facts &)>
eachScheme(SchemeOwner::Kind kind,
           const std::function<bool(RegionScheme &)> &change) {
  return [=](Facts &facts) {
    facts.schemes.scheme = [&facts, kind, change](const SchemeOwner &owner,
                                                  RegionScheme &scheme) {
      if (owner.kind == kind && change(scheme))
        ++facts.changes;
    };
    (void)checkRegions(facts.hir, facts.mir, facts.schemes);
  };
}

const std::string borrowed = view + R"(
int&<a> pick<lifetime a>(View<a> v) { return v.n; }
int main() {
  int k = 0;
  mut int j = 0;
  mut View<_> one{k};
  View<_> two{k};
  one = two;
  if (j == 0) { j += 1; }
  return pick(one) + j - 1;
}
)";
const std::string based = R"(
class Base { public: int n; Base(int n) : n(n) {} ~Base() {} };
class Derived : public Base { public: Derived() : Base(2) {} };
int main() { Derived one{}; return one.n - 2; }
)";
const std::string closure = R"(
int main() {
  int k = 2;
  auto two = [&k](int m) -> int { return k + m; };
  return two(0) - 2;
}
)";
const std::string pointers = "import std.functional;" + view + R"(
int read(View<_> v) { return v.n; }
int main() {
  int k = 0;
  std::function_ptr<int(View<_>)> p{read};
  std::function_ptr<int(int)> q{[](int x) -> int { return x; }};
  return p(View<_>(k)) + q(0);
}
)";
const std::string choice = view + R"(
enum Choice<lifetime a> { none, some(View<a> v) };
int read(Choice<_> c) { switch (c) { case Choice::none: return 1; case Choice::some(v): return v.n; } }
int main() { int k = 0; return read(Choice<_>::some(View<_>(k))); }
)";
const std::string written = view + R"(
int go<lifetime a>(int&<a> n) { View<a> v{n}; return v.n; }
int main() { int k = 0; return go(k); }
)";
const std::string overriding = view + R"(
interface Base { int read(View<_> v); };
class Derived : public Base { public: Derived() {} int read(View<_> v) override { return v.n; } };
int main() { int k = 0; Derived one{}; return one.read(View<_>(k)); }
)";
} // namespace

GTI_UNIT_TEST(region_unreached_base_that_is_not_listed) {
  return forged("a base its class does not list", based,
                eachPlace([](MirPlace &place) {
                  bool changed = false;
                  for (MirPlaceProjection &one : place.projections)
                    if (one.kind == MirProjectionKind::Base) {
                      one.selection += 100000;
                      changed = true;
                    }
                  return changed;
                }));
}
GTI_UNIT_TEST(region_unreached_base_without_a_member) {
  return forged("a base its class's scheme does not list", based,
                eachScheme(SchemeOwner::Kind::Class, [](RegionScheme &scheme) {
                  return std::erase_if(scheme.members, [](const auto &one) {
                           return one.kind == SchemeMember::Kind::Base;
                         }) != 0;
                }));
}
GTI_UNIT_TEST(region_unreached_base_without_its_place) {
  return forged("a base without its place", based,
                each(MirInstructionKind::InitializeBase,
                     [](MirBody &, MirInstruction &one) {
                       one.destination.reset();
                       return true;
                     }));
}
GTI_UNIT_TEST(region_unreached_step_with_a_value) {
  return forged("a block end with an operand that is not followed", borrowed,
                eachEnd([](MirBody &body, MirTerminator &end) {
                  if (end.kind != MirTerminatorKind::Goto)
                    return false;
                  for (const MirBlock &block : body.blocks)
                    if (block.terminator.value) {
                      end.elseArguments.push_back(*block.terminator.value);
                      return true;
                    }
                  return false;
                }));
}
GTI_UNIT_TEST(region_unreached_block_without_an_end) {
  return forged("a block without an end", borrowed,
                eachEnd([](MirBody &, MirTerminator &end) {
                  end.kind = MirTerminatorKind::None;
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_body_without_code) {
  return forged("a body without code to follow", borrowed, [](Facts &facts) {
    eachBody(facts, [&](MirBody &body) {
      body.blocks.clear();
      ++facts.changes;
    });
  });
}
GTI_UNIT_TEST(region_unreached_body_without_scopes) {
  return forged("a body without its variables' scopes", borrowed,
                [](Facts &facts) {
                  eachBody(facts, [&](MirBody &body) {
                    body.scopeEnds.recorded = false;
                    ++facts.changes;
                  });
                });
}
GTI_UNIT_TEST(region_unreached_borrow_without_its_place) {
  return forged(
      "a borrow without its place", borrowed,
      each(MirInstructionKind::Borrow, [](MirBody &, MirInstruction &one) {
        one.operands.clear();
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_borrowed_input_of_a_number) {
  return forged(
      "a borrowed call input that is not a reference", borrowed,
      each(MirInstructionKind::CallInput, [](MirBody &, MirInstruction &one) {
        if (one.operands.size() != 1 ||
            one.operands[0].kind == MirOperandKind::Value)
          return false;
        one.callInputKind = HirCallInputKind::ReadBorrow;
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_borrowed_input_in_a_temporary) {
  return forged("a borrowed call input with a destination", borrowed,
                each(MirInstructionKind::CallInput,
                     [](MirBody &body, MirInstruction &one) {
                       one.callInputKind = HirCallInputKind::ReadBorrow;
                       one.destination = body.places.front().id;
                       return true;
                     }));
}
GTI_UNIT_TEST(region_unreached_input_without_its_operand) {
  return forged(
      "a call input without its operand", borrowed,
      each(MirInstructionKind::CallInput, [](MirBody &, MirInstruction &one) {
        one.operands.clear();
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_call_of_an_unknown_closure) {
  return forged(
      "a call of a closure without its definition", closure,
      each(MirInstructionKind::Call, [](MirBody &, MirInstruction &one) {
        if (!one.lambdaTarget)
          return false;
        *one.lambdaTarget += 100000;
        return true;
      }));
}
// Only a call on a place behind a reference is looked up.
GTI_UNIT_TEST(region_unreached_call_without_its_source) {
  return forged(
      "a call that the source does not have", R"(
class Counter { public: int n = 2; Counter() {} int plus(int m) { return this.n + m; } };
int go(Counter& c) { return c.plus(c.n) - 4; }
int main() { Counter one{}; return go(one); }
)",
      each(MirInstructionKind::Call, [](MirBody &body, MirInstruction &one) {
        if (!one.receiver || one.operands.empty())
          return false;
        for (MirPlace &place : body.places)
          if (place.type.kind == SemanticType::Reference ||
              !place.projections.empty()) {
            place.projections.insert(place.projections.begin(),
                                     {.kind = MirProjectionKind::Dereference});
            one.receiver->kind = MirOperandKind::BorrowRead;
            one.receiver->place = place.id;
            one.hirValue += 100000;
            return true;
          }
        return false;
      }));
}
GTI_UNIT_TEST(region_unreached_temporary_without_a_type) {
  return forged("a temporary without a type", borrowed, [](Facts &facts) {
    eachBody(facts, [&](MirBody &body) {
      for (MirPlace &place : body.places)
        if (place.root == MirPlaceRootKind::Temporary) {
          if (place.projections.empty())
            place.projections.push_back({});
          place.temporary += 100000;
          ++facts.changes;
        }
    });
  });
}
GTI_UNIT_TEST(region_unreached_call_with_another_argument) {
  return forged(
      "a call with a different number of arguments", borrowed,
      each(MirInstructionKind::Call, [](MirBody &, MirInstruction &one) {
        if (!one.functionTarget || one.operands.empty())
          return false;
        one.operands.push_back(one.operands.front());
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_capture_that_is_not_listed) {
  return forged("a captured variable that its closure does not list", closure,
                [](Facts &facts) {
                  for (const auto &one : facts.mir.lambdaInstances())
                    for (MirPlace &place :
                         const_cast<MirBody &>(one.body).places)
                      if (place.capture != 0) {
                        place.capture += 100;
                        ++facts.changes;
                      }
                });
}
GTI_UNIT_TEST(region_unreached_class_with_another_lifetime) {
  return forged("a class lifetime that its own type does not list", borrowed,
                eachScheme(SchemeOwner::Kind::Class, [](RegionScheme &scheme) {
                  if (scheme.regions.size() < 2)
                    return false;
                  scheme.regions.push_back(scheme.regions.back());
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_class_with_another_type) {
  return forged("a class scheme that does not describe its application",
                borrowed,
                eachScheme(SchemeOwner::Kind::Class, [](RegionScheme &scheme) {
                  if (scheme.members.empty() || !scheme.receiver)
                    return false;
                  scheme.receiver = scheme.members.front().type;
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_class_without_its_type) {
  return forged("a class scheme without its own type", borrowed,
                eachScheme(SchemeOwner::Kind::Class, [](RegionScheme &scheme) {
                  if (scheme.members.empty())
                    return false;
                  scheme.receiver.reset();
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_closure_without_an_operand) {
  return forged(
      "a closure whose captures do not match its operands", closure,
      each(MirInstructionKind::Compute, [](MirBody &, MirInstruction &one) {
        if (one.operation != MirOperation::Closure || one.operands.empty())
          return false;
        one.operands.pop_back();
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_construction_without_a_constructor) {
  return forged(
      "a construction without a declared constructor", borrowed,
      each(MirInstructionKind::Construct, [](MirBody &, MirInstruction &one) {
        one.constructorTarget.reset();
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_constructor_without_its_class) {
  return forged("a constructor without its class", borrowed, [](Facts &facts) {
    for (const auto &one : facts.mir.constructorInstances()) {
      const_cast<MirConstructorInstance &>(one).owner += 100000;
      ++facts.changes;
    }
  });
}
GTI_UNIT_TEST(region_unreached_constructor_without_its_object) {
  return forged(
      "a constructor without its object", borrowed,
      eachScheme(SchemeOwner::Kind::Constructor, [](RegionScheme &scheme) {
        scheme.receiver.reset();
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_pointer_without_its_closure) {
  return forged("a conversion without its closure", pointers, [](Facts &facts) {
    eachInstruction(facts, [&](MirBody &, MirInstruction &one) {
      if (!one.functionPointerLambdaTarget)
        return;
      *one.functionPointerLambdaTarget += 100000;
      ++facts.changes;
    });
  });
}
GTI_UNIT_TEST(region_unreached_pointer_without_its_function) {
  return forged("a conversion without its function", pointers,
                [](Facts &facts) {
                  eachInstruction(facts, [&](MirBody &, MirInstruction &one) {
                    if (!one.functionPointerFunctionTarget)
                      return;
                    one.functionPointerFunctionTarget.reset();
                    ++facts.changes;
                  });
                });
}
GTI_UNIT_TEST(region_unreached_drop_without_its_place) {
  return forged(
      "a drop without its place", based,
      each(MirInstructionKind::Drop, [](MirBody &, MirInstruction &one) {
        one.destination.reset();
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_join_with_another_value) {
  return forged("a join that does not match its values", borrowed,
                eachEnd([](MirBody &body, MirTerminator &end) {
                  if (end.kind != MirTerminatorKind::Goto)
                    return false;
                  for (const MirBlock &block : body.blocks)
                    if (block.terminator.value) {
                      end.targetArguments.push_back(*block.terminator.value);
                      return true;
                    }
                  return false;
                }));
}
GTI_UNIT_TEST(region_unreached_loan_without_its_borrow) {
  return forged("a loan without the instruction that makes it", borrowed,
                [](Facts &facts) {
                  eachBody(facts, [&](MirBody &body) {
                    for (MirPlace &place : body.places)
                      if (place.root == MirPlaceRootKind::Loan) {
                        place.loan += 100000;
                        ++facts.changes;
                      }
                  });
                });
}
GTI_UNIT_TEST(region_unreached_local_with_another_type) {
  return forged("a local of another type than its declaration writes", written,
                [](Facts &facts) {
                  facts.schemes.written = [&](WrittenLocal &local) {
                    if (!local.type)
                      return;
                    local.type = RegionType{.erased = SemanticType::Int32};
                    ++facts.changes;
                  };
                  (void)checkRegions(facts.hir, facts.mir, facts.schemes);
                });
}

namespace {
void withoutLifetimes(Facts &facts) {
  facts.schemes.substituted = [&](RegionTypes &types) {
    types.incomplete = "forged";
    ++facts.changes;
  };
  (void)checkRegions(facts.hir, facts.mir, facts.schemes);
}
} // namespace

GTI_UNIT_TEST(region_unreached_member_without_lifetimes) {
  return forged("a member without lifetimes", borrowed, withoutLifetimes);
}
GTI_UNIT_TEST(region_unreached_written_type_without_lifetimes) {
  return forged("a written type without lifetimes", R"(
class Two<lifetime a, lifetime b> { public: int&<a> m; int&<b> n; Two(int&<a> m, int&<b> n) : m(m), n(n) {} };
int go<lifetime a>(int&<a> n) { Two<a, _> v{n, n}; return v.n; }
int main() { int k = 0; return go(k); }
)",
                [](Facts &facts) {
                  // The type of the local is asked for just before, with
                  // numbers away from those of the body.
                  const auto next = std::make_shared<bool>(false);
                  facts.schemes.instance = [next](const SemanticType &,
                                                  RegionTypes &types) {
                    *next = types.types.size() == 1 &&
                            std::ranges::any_of(types.types.front().regions,
                                                [](SchemeRegion region) {
                                                  return region > 1u << 30;
                                                });
                  };
                  facts.schemes.substituted = [&facts,
                                               next](RegionTypes &types) {
                    if (!std::exchange(*next, false))
                      return;
                    types.incomplete = "forged";
                    ++facts.changes;
                  };
                  (void)checkRegions(facts.hir, facts.mir, facts.schemes);
                });
}
GTI_UNIT_TEST(region_unreached_pack_element_without_its_position) {
  return forged("a pack element without its position", R"(
int two(int x, int y) { return x + y; }
int all<Ts...>(Ts... xs) { return two(xs...); }
int main() { return all(1, 2) - 3; }
)",
                eachPlace([](MirPlace &place) {
                  bool changed = false;
                  for (MirPlaceProjection &one : place.projections)
                    if (one.kind == MirProjectionKind::PackElement) {
                      one.constantIndex.reset();
                      changed = true;
                    }
                  return changed;
                }));
}
GTI_UNIT_TEST(region_unreached_parameter_that_is_not_described) {
  return forged(
      "a parameter its scheme does not describe", borrowed, [](Facts &facts) {
        for (const auto &one : facts.mir.functionInstances())
          if (!one.parameterBindings.empty()) {
            auto &bindings =
                const_cast<MirFunctionInstance &>(one).parameterBindings;
            bindings.push_back(bindings.back());
            ++facts.changes;
          }
      });
}
GTI_UNIT_TEST(region_unreached_extraction_without_its_payload) {
  return forged("a payload extraction without its payload", choice,
                [](Facts &facts) {
                  eachInstruction(facts, [&](MirBody &, MirInstruction &one) {
                    if (!one.payloadExtractionKind)
                      return;
                    one.payloadIndex.reset();
                    ++facts.changes;
                  });
                });
}
GTI_UNIT_TEST(region_unreached_payload_that_is_not_listed) {
  return forged("a payload its enum's scheme does not list", choice,
                eachScheme(SchemeOwner::Kind::Enum, [](RegionScheme &scheme) {
                  scheme.members.clear();
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_reference_to_a_copy) {
  return forged(
      "a reference to a value without storage", R"(
int same(int& n) { return n; }
int main() { int k = 0; return same(k); }
)",
      each(MirInstructionKind::Call, [](MirBody &body, MirInstruction &one) {
        for (const MirPlace &place : body.places)
          if (place.type.kind == SemanticType::Int32 && !one.operands.empty()) {
            one.operands.front() = {.kind = MirOperandKind::Copy,
                                    .place = place.id,
                                    .type = place.type};
            return true;
          }
        return false;
      }));
}
GTI_UNIT_TEST(region_unreached_relation_with_a_bound_lifetime) {
  return forged(
      "a relation between a lifetime that a signature binds and one "
      "from outside",
      borrowed,
      eachScheme(SchemeOwner::Kind::Function, [](RegionScheme &scheme) {
        if (scheme.regions.size() < 2)
          return false;
        scheme.regions.push_back(scheme.regions.back());
        scheme.regions.back().kind = SchemeRegionKind::Bound;
        scheme.declared.push_back(
            {SchemeRegion{1},
             static_cast<SchemeRegion>(scheme.regions.size() - 1)});
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_result_that_is_not_described) {
  return forged(
      "a result its scheme does not describe", borrowed,
      eachScheme(SchemeOwner::Kind::Function, [](RegionScheme &scheme) {
        if (!scheme.result || scheme.result->regions.empty())
          return false;
        scheme.result.reset();
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_return_without_its_value) {
  return forged("a return without its borrowed value", borrowed,
                eachEnd([](MirBody &, MirTerminator &end) {
                  if (end.kind != MirTerminatorKind::Return)
                    return false;
                  end.value.reset();
                  end.returnLoan.reset();
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_scheme_with_another_parameter) {
  return forged(
      "a scheme with a different number of parameters", borrowed,
      eachScheme(SchemeOwner::Kind::Function, [](RegionScheme &scheme) {
        if (scheme.parameters.empty())
          return false;
        scheme.parameters.push_back(scheme.parameters.back());
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_step_to_an_unknown_block) {
  return forged("a step to a block that is not reachable", borrowed,
                [](Facts &facts) {
                  eachBody(facts, [&](MirBody &body) {
                    for (MirBlock &block : body.blocks)
                      if (block.reachable && block.id != body.entry) {
                        block.reachable = false;
                        ++facts.changes;
                        return;
                      }
                  });
                });
}
GTI_UNIT_TEST(region_unreached_variable_without_a_type) {
  return forged("a variable without a type", borrowed,
                eachPlace([](MirPlace &place) {
                  if (place.root != MirPlaceRootKind::Binding ||
                      place.projections.empty())
                    return false;
                  place.binding += 100000;
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_activation_without_its_borrow) {
  return forged(
      "an activation without its borrow", R"(
import std.vector;
int main() {
  mut std::vector<int> v{};
  v.push_back(2);
  v[0u64] = v[0u64] + 1;
  return v[0u64] - 3;
}
)",
      each(MirInstructionKind::Borrow, [](MirBody &, MirInstruction &one) {
        one.kind = MirInstructionKind::ActivateBorrow;
        one.loan = 100000;
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_aggregate_of_a_class) {
  return forged("an aggregate ", view + R"(
int main() { int k = 0; View<_>[1] all = {View<_>(k)}; return all[0u64].n; }
)",
                [](Facts &facts) {
                  const MirClassInstance *one = classOf(facts, "View");
                  if (!one)
                    return;
                  eachInstruction(
                      facts, [&](MirBody &body, MirInstruction &made) {
                        if (made.operation != MirOperation::Aggregate)
                          return;
                        retype(body, made, one->type);
                        ++facts.changes;
                      });
                });
}
GTI_UNIT_TEST(region_unreached_enum_without_its_variant) {
  return forged("an enum construction without its variant", choice,
                [](Facts &facts) {
                  eachInstruction(facts, [&](MirBody &, MirInstruction &one) {
                    if (!one.enumVariant || one.payloadExtractionKind)
                      return;
                    one.enumVariant.reset();
                    ++facts.changes;
                  });
                });
}
GTI_UNIT_TEST(region_unreached_index_into_a_class) {
  return forged("an index into a ", borrowed, eachPlace([](MirPlace &place) {
                  bool changed = false;
                  for (MirPlaceProjection &one : place.projections)
                    if (one.kind == MirProjectionKind::Field) {
                      one.kind = MirProjectionKind::Index;
                      one.constantIndex = 0;
                      changed = true;
                    }
                  return changed;
                }));
}
GTI_UNIT_TEST(region_unreached_unknown_instruction) {
  return forged(
      "an instruction the check does not know", borrowed,
      each(MirInstructionKind::Borrow, [](MirBody &, MirInstruction &one) {
        one.kind = MirInstructionKind::Count;
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_unknown_operation) {
  return forged(
      "an operation the check does not know", borrowed,
      each(MirInstructionKind::Compute, [](MirBody &, MirInstruction &one) {
        one.operation = MirOperation::Count;
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_object_in_a_closure) {
  return forged(
      "an object that the closure does not capture", closure, [](Facts &facts) {
        for (const auto &one : facts.mir.lambdaInstances())
          for (MirPlace &place : const_cast<MirBody &>(one.body).places) {
            place.root = MirPlaceRootKind::This;
            ++facts.changes;
          }
      });
}
GTI_UNIT_TEST(region_unreached_override_with_another_parameter) {
  return forged(
      "an override whose signature has another form", overriding,
      [](Facts &facts) {
        std::set<std::size_t> changed;
        for (const auto &one : facts.mir.functionInstances())
          if (!one.virtualRoots.empty() &&
              !std::ranges::contains(one.virtualRoots, one.declaration)) {
            const_cast<MirFunctionInstance &>(one).parameterTypes.push_back(
                SemanticType::Int32);
            changed.insert(one.declaration);
          }
        facts.schemes.scheme = [&facts, changed](const SchemeOwner &owner,
                                                 RegionScheme &scheme) {
          if (owner.kind != SchemeOwner::Kind::Function ||
              !changed.contains(owner.id))
            return;
          scheme.parameters.push_back({.erased = SemanticType::Int32});
          ++facts.changes;
        };
        (void)checkRegions(facts.hir, facts.mir, facts.schemes);
      });
}
GTI_UNIT_TEST(region_unreached_override_with_another_result) {
  return forged(
      "an override whose types are not those of its base", overriding,
      [](Facts &facts) {
        std::set<std::size_t> changed;
        for (const auto &one : facts.mir.functionInstances())
          if (!one.virtualRoots.empty() &&
              !std::ranges::contains(one.virtualRoots, one.declaration)) {
            const_cast<MirFunctionInstance &>(one).returnType =
                SemanticType::Int64;
            changed.insert(one.declaration);
          }
        facts.schemes.scheme = [&facts, changed](const SchemeOwner &owner,
                                                 RegionScheme &scheme) {
          if (owner.kind != SchemeOwner::Kind::Function ||
              !changed.contains(owner.id) || !scheme.result)
            return;
          scheme.result->erased = SemanticType::Int64;
          ++facts.changes;
        };
        (void)checkRegions(facts.hir, facts.mir, facts.schemes);
      });
}
GTI_UNIT_TEST(region_unreached_update_of_an_object) {
  return forged(
      "an update of a borrowed value", borrowed,
      each(MirInstructionKind::Assign, [](MirBody &, MirInstruction &one) {
        one.kind = MirInstructionKind::Modify;
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_consumed_object_without_a_place) {
  return forged(
      "a consumed object without a place", view + R"(
class Owner<lifetime a> {
  mut int&<a> n;
public:
  Owner(mut int&<a> n) : n(n) {}
  ~Owner() {}
  int take() && { return this.n; }
};
int main() { mut int k = 0; return Owner<_>(k).take(); }
)",
      each(MirInstructionKind::Call, [](MirBody &body, MirInstruction &one) {
        if (!one.receiver)
          return false;
        for (const MirPlace &place : body.places)
          if (place.type.kind == SemanticType::Class) {
            *one.receiver = {.kind = MirOperandKind::Copy,
                             .place = place.id,
                             .type = place.type};
            return true;
          }
        return false;
      }));
}

namespace {
const std::string pack = view + R"(
int two(View<_> x, View<_> y) { return x.n + y.n; }
int all<Ts...>(Ts... xs) { return two(xs...); }
int main() { int k = 0; return all(View<_>(k), View<_>(k)); }
)";
} // namespace

GTI_UNIT_TEST(region_unreached_pack_with_other_elements) {
  return forged("a pack parameter that differs from its elements", pack,
                eachPlace([](MirPlace &place) {
                  if (place.type.kind != SemanticType::TypePack)
                    return false;
                  place.type = SemanticType::Int32;
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_pack_without_its_types) {
  return forged("a type parameter pack without its types", pack,
                eachPlace([](MirPlace &place) {
                  if (place.type.kind != SemanticType::TypePack)
                    return false;
                  place.type.concretePack = false;
                  return true;
                }));
}
GTI_UNIT_TEST(region_unreached_element_that_is_not_there) {
  return forged("a type without the expected argument", pack,
                eachPlace([](MirPlace &place) {
                  bool changed = false;
                  for (MirPlaceProjection &one : place.projections)
                    if (one.kind == MirProjectionKind::PackElement) {
                      one.constantIndex = 100;
                      changed = true;
                    }
                  return changed;
                }));
}
GTI_UNIT_TEST(region_unreached_static_call_without_its_source) {
  return forged(
      "a static call that does not show its class", R"(
class View<lifetime a> {
public:
  int&<a> n;
  View(int&<a> n) : n(n) {}
  static int read(int&<a> n) { return n; }
};
int main() { int k = 0; return View<_>::read(k); }
)",
      each(MirInstructionKind::Call, [](MirBody &, MirInstruction &one) {
        one.hirValue += 100000;
        return true;
      }));
}
GTI_UNIT_TEST(region_unreached_index_of_a_class) {
  return forged("an index of a value", view + R"(
int main() { int k = 0; View<_>[1] all = {View<_>(k)}; return all[0u64].n; }
)",
                [](Facts &facts) {
                  eachInstruction(facts, [&](MirBody &, MirInstruction &one) {
                    if (one.operation != MirOperation::Aggregate)
                      return;
                    one.operation = MirOperation::Index;
                    ++facts.changes;
                  });
                });
}
