#!/usr/bin/env python3
"""Break the region checker on purpose and show which test notices (RFC 0021).

    region_check_breaks.py --build build-release              # every break
    region_check_breaks.py --build build-release --only 3 17
    region_check_breaks.py --check                            # anchors only

Each break drops one flow, inverts one rule or skips one step of the checker,
its solver or its verifier. It works like region_scheme_breaks.py, which has
the breaks of the lifetime schemes: one build holds all of them, and the
original sources stay unchanged. A break that changes nothing in the checker's
answers is a finding by itself: the line it breaks may not be needed.

Two rules can hide each other: with only one of them gone the answer is the
same. `pair` names both and a case that fails without them. It only counts if
that case passes with each one alone.

Run it after changing the checker. A break is done with the first unit case
that catches it in both modes. The exit status is 1 when none does, unless the
list below says why the two cannot be told apart yet. Use --strict for switch
qualification. The options are those of region_scheme_breaks.py.
"""

import re
import sys

import region_scheme_breaks as shared

ROOT = shared.ROOT
BODY, TYPES, SOLVER, CHECK, VERIFIER, OVERRIDE, WRITTEN, SUGGESTION = (
    f"src/compiler/regions/{name}.cpp"
    for name in ("body", "types", "solver", "check", "solution_verifier", "override", "written", "suggestion"))
MESSAGES = 'src/compiler/region_check_diagnostics.cpp'
OPERATIONS = 'src/compiler/region_intrinsic_flow.cpp'
breaks = []  # (name, file, anchor, replacement)
# Without these, only bodies without a mistake lose their verdict.
COVERAGE = {'an alias in an `#if` is overlooked',
            'the type of an object ties a result to the arguments',
            'a variable that a body reads is taken for a type',
            'a defaulted object is free of a callable',
            'a C callback has to serve a result that borrows from nothing',
            'a closure that another one captures keeps its pack together'}
known = {}  # name -> why no test can catch it yet
pairs = []  # (name, name, case), see region_scheme_breaks.py


def brk(name, path, anchor, replacement, unnoticed=None):
    breaks.append((name, path, anchor, replacement))
    if unnoticed:
        known[name] = unnoticed


def pair(one, other, case):
    pairs.append((one, other, case))


# --- the flows of LC-3
FLOW = '    output.problem.flows.push_back({at, longer, shorter});\n'
for flow in ('a store', 'an argument', 'the result of a call', 'a return', 'a field initializer', 'a base',
             'a payload', 'an element', 'a conversion', 'a construction', 'an operation',
             'a relation the callee declares', 'a store in the callee', 'a parameter', 'a borrow through it',
             'a borrow', 'a read', 'a move', 'an address', 'a value', 'an element of a loop'):
    brk(f'no flow: {flow}', BODY, FLOW, f'    if (BROKEN && what == "{flow}")\n      return;\n{FLOW}')
brk('no flow: a join', BODY, FLOW, f'    if (BROKEN && what == "a join")\n      return;\n{FLOW}')

# --- what the slots of a callable leave out (LC-10)
brk('signature: a lifetime from outside is lost', TYPES, '  if (!same)\n    fail("a callable', '  if (!same && !BROKEN)\n    fail("a callable')

brk('why the types of a call through a pointer are not known is not read', BODY,
    '      if (shape.incomplete)\n        unsupported("a call through a function pointer: "',
    '      if (shape.incomplete && !BROKEN)\n        unsupported("a call through a function pointer: "')

# --- whenever a body runs that no call names, its object is what its class says
brk('an object does not show what its class says', BODY,
    '      if (from == to || from == staticRegion)\n        continue;\n      if (isCallable(from)',
    '      if (BROKEN || from == to || from == staticRegion)\n        continue;\n      if (isCallable(from)')
brk('an object that is assigned over shows nothing', BODY,
    '        meetCreationNeeds(target.typed, at);\n', '        if (!BROKEN)\n          meetCreationNeeds(target.typed, at);\n',
    unnoticed='the new value has the same class and lifetimes, so its own proof or the end that follows refuses the same programs')
brk('a destructor counts on nothing', BODY,
    '        if (from != to && from != staticRegion && from != boundRegion &&\n            to != boundRegion)',
    '        if (!BROKEN && from != to && from != staticRegion &&\n            from != boundRegion && to != boundRegion)')
brk('a part shows nothing of what its class says', TYPES,
    '  for (const auto &[member, child] : members(value))\n    findOwned(child, search, destroyed);',
    '  for (const auto &[member, child] : members(value))\n    if (!BROKEN)\n      findOwned(child, search, destroyed);')
brk('what a destructor owns through a raw pointer shows nothing', TYPES,
    '    if (destroyed && value.type.pointerAccess == AccessMode::Mutable)\n',
    '    if (!BROKEN && destroyed &&\n        value.type.pointerAccess == AccessMode::Mutable)\n')
brk('a part counts for the same under a destructor and elsewhere', TYPES,
    '  if (!(destroyed ? search.seenDestroyed : search.seen)[value.type]\n',
    '  if (!(destroyed && !BROKEN ? search.seenDestroyed : search.seen)[value.type]\n')
brk('an operation that ends an element asks for nothing', BODY,
    '    if (effects(kind).dropsValue)\n', '    if (!BROKEN && effects(kind).dropsValue)\n')
brk('the lifetimes that a callable\'s written result names are one', 'src/compiler/semantic_region_schemes.cpp',
    '        return opened.emplace_back(own());\n',
    '        return BROKEN && !opened.empty() ? opened.front() : opened.emplace_back(own());\n')
brk('the end of a task asks for nothing', BODY,
    '      meetCreationNeeds(task, at);\n', '      if (!BROKEN)\n        meetCreationNeeds(task, at);\n',
    unnoticed='no task owns a borrow: GTI-S2046 refuses the capture. If that rule goes, this has to be caught')
brk('a class without an instance shows no base', BODY,
    '    // The program can lack an instance of a class that a call only names.\n',
    '    if (BROKEN && program.findClassByType(object.type) ==\n'
    '                      program.classInstances().end())\n'
    '      return std::nullopt;\n')
brk('a class without an instance is not polymorphic', TYPES,
    '  return instance == program.classInstances().end() || instance->polymorphic ||\n',
    '  if (BROKEN && instance == program.classInstances().end())\n    return false;\n'
    '  return instance == program.classInstances().end() || instance->polymorphic ||\n')
brk('a class without an instance is no storage', TYPES,
    '    fail("the destruction of a class without its instance");\n',
    '    if (!BROKEN)\n      fail("the destruction of a class without its instance");\n')
brk('a class that does not supply the static method is not noticed', BODY,
    '      if (!type || signature.owner->size() != type->regions.size()) {\n',
    '      if (BROKEN && !type)\n        return shown;\n'
    '      if (!type || signature.owner->size() != type->regions.size()) {\n')
brk("why a static method's class has no lifetimes is not read", TYPES,
    '  if (owner && owner->receiver && !scheme.receiver) {\n'
    '    const RegionTypes self = schemes.substituteRegionTypes(\n'
    '        {*owner->receiver}, shape.substitution, {}, fresh);\n',
    '  for (bool once = true;\n'
    '       once && owner && owner->receiver && !scheme.receiver; once = false) {\n'
    '    const RegionTypes self = schemes.substituteRegionTypes(\n'
    '        {*owner->receiver}, shape.substitution, {}, fresh);\n'
    '    if (BROKEN && self.incomplete)\n      break;\n')
brk('a declaration without lifetimes is passed over', OPERATIONS,
    '    if (scheme.incomplete)\n      throw std::out_of_range("a declaration',
    '    if (BROKEN && scheme.incomplete)\n      continue;\n'
    '    if (scheme.incomplete)\n      throw std::out_of_range("a declaration')

brk("a computed type drops its input's lifetimes", 'src/compiler/semantic_region_schemes.cpp',
    '  if (isClass && isComputed(id) &&\n', '  if (isClass && isComputed(id) && !BROKEN &&\n')

brk('signature: a class member binds nothing', TYPES,
    '      substitution.regions.emplace(region, fresh());', '      substitution.regions.emplace(region, BROKEN ? staticRegion : fresh());')
brk('signature: a parameter binds nothing', TYPES,
    '      substitution.regions[region] = fresh();', '      substitution.regions[region] = BROKEN ? staticRegion : fresh();')

# --- the program-wide fixed point: who is judged again
brk('only the first body hears that a type nests too deeply', TYPES,
    '  return remember(named, namedFailures, type, [&] {\n', '  if (BROKEN && named.contains(type)) return named.at(type);\n  return remember(named, namedFailures, type, [&] {\n')
brk('who has an object is not judged again when its class needs more', CHECK,
    '        for (const Key &maker : updateCreation(key))\n          if (queued.insert(maker).second)',
    '        for (const Key &maker : updateCreation(key))\n          if (!BROKEN && queued.insert(maker).second)')

# --- the other rules about the whole program, each with a pass that rechecks it
brk('global effects reach only the direct caller', 'src/compiler/regions/globals.cpp',
    '        append(group.writes, groups[other].writes);\n',
    '        if (!BROKEN) append(group.writes, groups[other].writes);\n')
brk('a body that lends a global may be called', 'src/compiler/regions/globals.cpp',
    'body.node->direct.known && body.node->direct.outputs.empty();',
    'body.node->direct.known && (BROKEN || body.node->direct.outputs.empty());')
brk('who calls a doubted body is not doubted further', CHECK,
    '          if (seen.insert(caller).second)\n            doubted.push_back(caller);',
    '          if (seen.insert(caller).second && !BROKEN)\n            doubted.push_back(caller);')
brk('a body whose errors are withdrawn is accepted', CHECK,
    '    report.errors = std::move(certain);\n    if (!report.errors.empty())\n      return;\n    report.verdict = RegionVerdict::Unsupported;',
    '    report.errors = std::move(certain);\n    if (!report.errors.empty())\n      return;\n    report.verdict = BROKEN ? RegionVerdict::Accepted : RegionVerdict::Unsupported;\n    if (BROKEN)\n      return;')

brk('an inherited field is no part of the base', BODY,
    '    if (owner == program.classInstances().end())\n      return false;\n',
    '    if (BROKEN)\n      return true;\n    if (owner == program.classInstances().end())\n      return false;\n')
brk('a field of a class without an instance is no part of a base', BODY,
    '    if (owner == program.classInstances().end())\n      return false;\n',
    '    if (owner == program.classInstances().end())\n      return BROKEN;\n')

# --- variance (LC-4)
brk('variance: nothing flows forward into an invariant place', TYPES + '|h',
    'if (variance != RegionVariance::Contravariant)', 'if (variance == RegionVariance::Covariant || (!BROKEN && variance != RegionVariance::Contravariant))')
brk('variance: nothing flows back from an invariant place', TYPES + '|h',
    'if (variance != RegionVariance::Covariant)', 'if (!BROKEN && variance != RegionVariance::Covariant)')
brk('variance: behind a `mut` reference is covariant', TYPES,
    'type.referenceAccess == AccessMode::Mutable', 'type.referenceAccess == AccessMode::Mutable && !BROKEN')
brk('variance: behind a writable pointer is covariant', TYPES,
    'nested(type.arguments.front(), type.pointerAccess == AccessMode::Mutable',
    'nested(type.arguments.front(), type.pointerAccess == AccessMode::Mutable && !BROKEN')
brk('variance: every type argument is covariant', TYPES,
    '                             : parameter.variance;', '                             : BROKEN ? RegionVariance::Covariant : parameter.variance;')
brk('variance: the outer type does not count', TYPES,
    '  return outer == inner ? Covariant : Contravariant;', '  if (BROKEN) return inner;\n  return outer == inner ? Covariant : Contravariant;')

# --- what a restored object may hold
brk('a type with a borrow can be restored', BODY, '    if (repeats(current)) {\n', '    if (BROKEN) return;\n    if (repeats(current)) {\n')
brk('restoring overlooks shared places that allow changes', BODY,
    '              : std::ranges::any_of(variances, [](RegionVariance variance) {',
    '              : !BROKEN && std::ranges::any_of(variances, [](RegionVariance variance) {')

# --- control flow
brk('no failure edge', BODY, '  case MirTerminatorKind::Invoke:\n    return {terminator.target, terminator.elseTarget};',
    '  case MirTerminatorKind::Invoke:\n    if (BROKEN && terminator.kind == MirTerminatorKind::Invoke) return {terminator.target};\n    return {terminator.target, terminator.elseTarget};')
brk('no exit by failure', BODY, '    case MirTerminatorKind::Exit:\n      exits.push_back(at);',
    '    case MirTerminatorKind::Exit:\n      if (!BROKEN) exits.push_back(at);')

# --- what ends, is destroyed and is replaced (LC-5, LC-8)
brk('a destructor writes nothing', BODY, '{at, std::move(part), AccessKind::Exclusive, std::nullopt}',
    '{at, std::move(part), BROKEN ? AccessKind::Read : AccessKind::Exclusive, std::nullopt}')
brk('a destructor needs nothing', BODY, '        output.problem.variables[storage.variable].drops.push_back(at);',
    '        if (!BROKEN) output.problem.variables[storage.variable].drops.push_back(at);')
brk('the end of a scope is ignored', BODY, '{at, {.root = storage}, AccessKind::End, std::nullopt}',
    '{at, {.root = storage}, BROKEN ? AccessKind::Read : AccessKind::End, std::nullopt}')
brk('the end of the body is ignored', BODY, '{at, {}, AccessKind::EndBody, std::nullopt}',
    '{at, {}, BROKEN ? AccessKind::Read : AccessKind::EndBody, std::nullopt}')
brk('replacing keeps the old borrows', BODY, '        if (target.place.projections.empty()) {\n          // The old',
    '        if (!BROKEN && target.place.projections.empty()) {\n          // The old')
brk('replacing destroys nothing', BODY, '        destroyPart(target, at);\n        if (', '        if (!BROKEN) destroyPart(target, at);\n        if (')
brk('an overwrite keeps the loans', BODY, '    if (target.place.projections.empty())\n      define(target.storage, at);',
    '    if (!BROKEN && target.place.projections.empty())\n      define(target.storage, at);')
brk('a moved value keeps its destructor', BODY, '        output.problem.variables[storage.variable].moves.push_back(at);',
    '        if (!BROKEN) output.problem.variables[storage.variable].moves.push_back(at);')
brk('an owner holds exactly its type', TYPES, '      observe(argument(value, i), false, into);\n    return;\n  case Kind::Lambda',
    '      observe(argument(value, i), BROKEN, into);\n    return;\n  case Kind::Lambda')

brk('a cleanup with a destructor that the lifetimes miss goes unnoticed', TYPES,
    '  if (found->second && !destroys(dropped.type))', '  if (!BROKEN && found->second && !destroys(dropped.type))')
brk('what is owned through a raw pointer is not destroyed', TYPES, '        scheme->destructor.written && destroysUnseen(value, met, 0)) {',
    '        !BROKEN && scheme->destructor.written && destroysUnseen(value, met, 0)) {')
brk('an owner through raw pointers in another one destroys nothing', TYPES, '    return scheme->destructor.written && destroysUnseen(value, met, depth);',
    '    return !BROKEN && scheme->destructor.written && destroysUnseen(value, met, depth);')
brk('an owner through raw pointers holds exactly its type', TYPES, '    if ((!itself && open(owned.type)) ||', '    if ((!BROKEN && !itself && open(owned.type)) ||')
brk('a value in place can be of a derived class', TYPES, '  std::vector<Unseen> found;\n', '  std::vector<Unseen> found;\n  if (BROKEN) return {{argument(value, 0), false}};\n')

brk('a raw pointer of an owner leads to nothing that it destroys', TYPES, '    if (kind == Kind::RawPointer && !next.type.arguments.empty()) {',
    '    if (!BROKEN && kind == Kind::RawPointer && !next.type.arguments.empty()) {')
brk('a read-only pointer of an owner leads to what it destroys', TYPES, '      if (next.type.pointerAccess == AccessMode::Mutable)\n        found', '      if (BROKEN || next.type.pointerAccess == AccessMode::Mutable)\n        found')
brk('raw storage of an owner has nothing in it', TYPES, '        CompilerCapabilityTypeKind::UninitializedStorage)\n      for (std::size_t i = 0;',
    '        CompilerCapabilityTypeKind::UninitializedStorage)\n      if (!BROKEN) for (std::size_t i = 0;')

# --- what is seen of a loan
brk('a loan that a caller made passes for one of the body', BODY, '    if (!loan || madeLoans.contains(loan->id))\n',
    '    if (BROKEN || !loan || madeLoans.contains(loan->id))\n')
brk('a loan without an activation waits for its write too', BODY, '      if (!activatedLoans.contains(assigned.id))\n        continue;\n',
    '      if (!BROKEN && !activatedLoans.contains(assigned.id))\n        continue;\n')
brk('a field takes the borrow that another one is given', BODY, '                        (argument ? one.arguments.front() == *argument\n',
    '                        (BROKEN || argument ? BROKEN || one.arguments.front() == *argument\n')
brk('a field takes the borrow of another parameter', BODY, '                                  : names(one.arguments.front(), parameter));\n',
    '                                  : BROKEN || names(one.arguments.front(), parameter));\n')

# --- places, two-phase borrows, raw storage
brk('a store through a pointer replaces the root', BODY, 'const bool replaces = !leavesObject(place) &&', 'const bool replaces = (BROKEN || !leavesObject(place)) &&')
brk('no two-phase borrows', BODY, 'exclusive && !reserve ? AccessKind::Exclusive : AccessKind::Read',
    'exclusive && (BROKEN || !reserve) ? AccessKind::Exclusive : AccessKind::Read')
brk('no steps back to earlier relations', BODY, '.writable = layout.variance[i] != RegionVariance::Covariant',
    '.writable = !BROKEN && layout.variance[i] != RegionVariance::Covariant')
brk('slots regained from an untyped address are free', BODY, '    checkRegained();\n    checkEnded', '    if (!BROKEN) checkRegained();\n    checkEnded')
brk('a holder passed by value is not borrowed', BODY, '          values[i] =\n              borrow(prepared->at, *holder, declared.type.referenceAccess);',
    '          values[i] = BROKEN ? constant(SemanticType::referenceTo(holder->typed.type, declared.type.referenceAccess)) : borrow(prepared->at, *holder, declared.type.referenceAccess);')

# --- what is reported instead of guessed
brk('a value nothing makes is not noticed', BODY, '        unsupported("a borrowed value that nothing makes");', '        if (!BROKEN) unsupported("a borrowed value that nothing makes");')
brk('a callee without a body needs nothing', BODY, '    unsupported(std::string(missingCalleeBody));', '    if (!BROKEN) unsupported(std::string(missingCalleeBody));')
brk('a callee without a body hides every error', CHECK, '    if (lacksCallee && report.unsupported.size() == 1 &&', '    if (!BROKEN && lacksCallee && report.unsupported.size() == 1 &&')
brk('a callee without a body can undo no error', BODY, '    output.missingNeeds.insert_or_assign(key, shape.everyNeed());', '    if (!BROKEN) output.missingNeeds.insert_or_assign(key, shape.everyNeed());')
brk('an unjudged callee can undo no error', CHECK, '    const bool relations = std::ranges::any_of(', '    const bool relations = !BROKEN && std::ranges::any_of(')
brk('an unjudged callee hides every error', CHECK, '        if (about[i] && provable.contains(*about[i]))', '        if (about[i] && (BROKEN || provable.contains(*about[i])))')
brk('one static input makes every input static', CHECK, '    for (const auto &[longer, shorterOne] : inferred)\n', '    if (BROKEN)\n      for (const auto &[region, position] : generated.positionOf)\n        shorter[region].push_back(staticRegion);\n    for (const auto &[longer, shorterOne] : inferred)\n')
brk('a callee without a body stores nothing', TYPES,
    '      if (region != staticRegion && region != boundRegion)\n        shape.input[region - 1] = true;\n',
    '      if (region != staticRegion && region != boundRegion)\n        shape.input[region - 1] = !BROKEN;\n')
brk('a store in a global is an error in the body', 'src/compiler/regions/types.h', '    return unwritten[longer] && input[longer];', '    return !BROKEN && unwritten[longer] && input[longer];')
brk('a written lifetime stored in a global is left to the callers', 'src/compiler/regions/types.h', '    if (longer >= names.size())', '    if (BROKEN || longer >= names.size())')
brk('a static result is left to the callers', BODY, '            (region != staticRegion &&\n             output.positionOf.at(region) >= shape->names.size()))', '            (region == staticRegion ? BROKEN : output.positionOf.at(region) >= shape->names.size()))')
brk('a type that failed once is accepted later', TYPES, '      failures != signatureFailures.end())', '      failures != signatureFailures.end() && !BROKEN)')

# --- nothing is left out in silence
brk('an object passed by value is not borrowed', BODY, '        argument.type.kind != Kind::NullPtr) {\n      if (operand',
    '        argument.type.kind != Kind::NullPtr) {\n      if (BROKEN) return assign(at, types.referent(parameter), argument, "an argument");\n      if (operand')
brk('a reserved borrow starts in calls only', BODY, 'pending != reservations.end())\n        activate(', 'pending != reservations.end() && !BROKEN)\n        activate(')
brk('a reserved borrow that never starts is not noticed', BODY, '    if (waiting)\n', '    if (waiting && !BROKEN)\n')
brk('a slot does not decide what its reference allows', BODY, 'return slot && slot->kind == Kind::Reference ?', 'return !BROKEN && slot && slot->kind == Kind::Reference ?')
brk('a read-only reference becomes a `mut` one', BODY, '    if (strengthens(from.type, to.type))', '    if (!BROKEN && strengthens(from.type, to.type))')
brk('a slot without a relation is not noticed', BODY, '    for (const Region region : owed)\n      if (region', '    for (const Region region : owed)\n      if (!BROKEN && region')
brk('an operand that is not followed is not noticed', BODY, '        !whole)\n      unsupported(', '        !whole && !BROKEN)\n      unsupported(')
brk('a body that was not lowered completely is accepted', CHECK, 'if (incomplete.contains(&body))', 'if (incomplete.contains(&body) && !BROKEN)')
brk('callers through a base are not in doubt', CHECK, '      if (key.first == MirBodyKind::Function)\n        for (const FunctionId root', '      if (key.first == MirBodyKind::Function && !BROKEN)\n        for (const FunctionId root')

# --- signatures and inferred relations (LC-7, LC-9)
brk('every written lifetime counts as unwritten', TYPES, '    shape.unwritten.push_back(unwritten);', '    shape.unwritten.push_back(unwritten || BROKEN);')
brk('inferred relations are not published', CHECK, '    InferredRelations &known = inferred[key];\n', '    if (BROKEN) return false;\n    InferredRelations &known = inferred[key];\n')
brk('one round of inference', CHECK, '        if (queued.insert(caller).second)', '        if (!(BROKEN && reports[caller].rounds != 0) && queued.insert(caller).second)')
brk('callers of an uncovered body are accepted', CHECK, '    doubtCallers();', '    if (!BROKEN) doubtCallers();')
brk('overrides are not compared', CHECK, '    checkOverrides(listed);', '    if (!BROKEN) checkOverrides(listed);')
brk('override: only the first method counts', OVERRIDE, '              (!roots.contains(method.declaration) &&\n', '              (!roots.contains(method.declaration) && !BROKEN &&\n')
brk('override: what it takes for granted is not asked', OVERRIDE, '      flow(mine[longer], mine[shorter]);', '      if (!BROKEN) flow(mine[longer], mine[shorter]);')
brk('override: its parameters are not compared', OVERRIDE, '    for (std::size_t i = 0; i < own.parameters.size(); ++i)\n      relate', '    for (std::size_t i = 0; i < own.parameters.size() && !BROKEN; ++i)\n      relate')
brk('override: its result is not compared', OVERRIDE, '    if (own.result)\n', '    if (own.result && !BROKEN)\n')

# --- the solver
brk('solver: stops one step early', SOLVER, '    while (!work.empty()) {', '    while (work.size() > (BROKEN ? 1U : 0U)) {')
brk('solver: a value is lost where paths meet', SOLVER, '        result.dropped[v] = common(result.dropped[v], result.present[v]);',
    '        result.dropped[v] = BROKEN ? Ranges{} : common(result.dropped[v], result.present[v]);')
brk('solver: a move does not end a destructor', SOLVER, 'common(result.dropped[v], result.present[v]);',
    '(BROKEN ? result.dropped[v] : common(result.dropped[v], result.present[v]));')

# --- which two places overlap: one rule for the solver and the verifier
brk('two parts of one object overlap', SOLVER, '        (a.kind == Kind::Part || a.kind == Kind::ConstantElement))\n      return false;',
    '        ((a.kind == Kind::Part && !BROKEN) || a.kind == Kind::ConstantElement))\n      return false;')
brk('a run-time index is another element', SOLVER, '    if (a.kind == b.kind && a.id != b.id &&\n',
    '    if (BROKEN && a.kind != b.kind)\n      return false;\n    if (a.kind == b.kind && a.id != b.id &&\n')
brk('two members of a union are disjoint', SOLVER, '      common = i;\n      break;', '      if (BROKEN)\n        return false;\n      common = i;\n      break;')
brk('verifier: two members of a union are disjoint', VERIFIER, 'return other.kind == Step::UnionMember && !same ? Meeting::Mixed',
    'return other.kind == Step::UnionMember && !same ? (BROKEN ? Meeting::Apart : Meeting::Mixed)')
brk('verifier: what is owned stays when its owner goes', VERIFIER, '    // What a place owns goes where the place goes.\n    return true;',
    '    // What a place owns goes where the place goes.\n    return !BROKEN;')
brk('a union member is an ordinary field', BODY, '        if (member)\n          at.place.projections.back()',
    '        if (member && !BROKEN)\n          at.place.projections.back()')

# --- the verifier
brk('verifier: flows', VERIFIER, 'return fail("a flow is not accounted for");', 'if (!BROKEN) return fail("a flow is not accounted for");')
brk('verifier: borrows', VERIFIER, 'return fail("a borrow is not accounted for");', 'if (!BROKEN) return fail("a borrow is not accounted for");')
brk('verifier: conflicts', VERIFIER, 'return fail("a conflict is not reported");', '{ if (BROKEN) continue; return fail("a conflict is not reported"); }')
brk('verifier: missing relations', VERIFIER, 'return fail("a missing relation is not reported");', 'if (!BROKEN) return fail("a missing relation is not reported");')
brk('verifier: what is needed', VERIFIER, '    checkNeeds();', '    if (!BROKEN) checkNeeds();')
brk("verifier: a caller's lifetime is always needed", VERIFIER, '    if (info.universal)\n', '    if (info.universal && !BROKEN)\n')
brk('verifier: a value is lost by a move only', VERIFIER, 'fail("a value is lost without a move");', 'if (!BROKEN) fail("a value is lost without a move");')

# --- what lowering leaves out
brk('a place is used after its end', BODY, 'return unsupported("a place that is used after its end");', 'if (!BROKEN) return unsupported("a place that is used after its end");')
brk('a temporary has only its own name', BODY, 'result != heldResults.end())', 'result != heldResults.end() && !BROKEN)')
brk('a missing initializer is not noticed', BODY, 'if (!needsInstruction(initializer) || stagedInitializers', 'if (BROKEN || !needsInstruction(initializer) || stagedInitializers')
brk('a constructor without instructions is empty', CHECK, 'return incomplete.contains(&body) || initializes(body) ||', 'return incomplete.contains(&body) || (!BROKEN && initializes(body)) ||')

# --- destruction (LC-8)
brk('a type inside itself observes everything', TYPES, 'into.met.end())\n      return;', 'into.met.end())\n      return BROKEN ? everything() : void();')
brk('a type that nests too deeply observes nothing', TYPES, '      into.tooDeep = true;\n      everything();', '      into.tooDeep = true;\n      if (!BROKEN) everything();')
brk('a type inside itself writes nothing', TYPES, '  if (depth >= depthLimit)\n    return true;', '  if (BROKEN)\n    return false;\n  if (depth >= depthLimit)\n    return true;')
brk('a type inside itself always writes', TYPES, 'if (runsDestructor(value, met, 0))\n        found', 'if (BROKEN || runsDestructor(value, met, 0))\n        found')
brk('the class behind an owner is known when it writes', TYPES, '      if (open(owned.type)) {\n        path', '      if (open(owned.type) && !BROKEN) {\n        path')

# --- closures
brk('a captured variable is another capture', BODY, 'enterCapture(at, place.capture - 1);', 'enterCapture(at, BROKEN ? 0 : place.capture - 1);')
brk('a closure publishes nothing to its callers', CHECK, '        key.first == MirBodyKind::Lambda)\n      return true;', '        key.first == MirBodyKind::Lambda)\n      return !BROKEN;')
brk("a closure's result borrows from everything it takes", TYPES, '    if (closure && !inputs.contains', '    if (closure && !BROKEN && !inputs.contains')
brk('a closure is checked after its callers', CHECK, '          if (instruction.lambdaTarget &&\n', '          if (instruction.lambdaTarget && !BROKEN &&\n')

brk('a closure is judged apart from the body around it', CHECK, '    if (key.first == MirBodyKind::Lambda) {\n      auto made', '    if (key.first == MirBodyKind::Lambda && !BROKEN) {\n      auto made')
brk('a lifetime written in a body is overlooked', CHECK, 'missing = written(key);', 'missing = BROKEN ? std::nullopt : written(key);')
brk('an unknown spelling is harmless', WRITTEN, '    return harmful(last);', '    if (!BROKEN)\n      return harmful(last);\n    return std::nullopt;')
brk('the best declaration of a name decides', WRITTEN, 'known = std::min(known, found);', 'known = BROKEN ? std::max(known, found) : std::min(known, found);')
brk('a list goes through a base of its collection', BODY, 'made->returnType.classId == declaration(*made->owner);', '(BROKEN || made->returnType.classId == declaration(*made->owner));')
brk('what a name leads to is looked up once', WRITTEN, '      changed = true;\n      entry.brings = found;', '      changed = !BROKEN;\n      entry.brings = found;')
brk("an alias's own class is not asked about", WRITTEN, '(*known == Brings::OwnersLifetime && ownerWritten))', '(*known == Brings::OwnersLifetime && (ownerWritten || BROKEN)))')
brk('a type called by its name is not looked at', WRITTEN, 'name && !this->judged.contains(name) && !numbers.contains(name) &&\n            !values', 'name && !BROKEN && !this->judged.contains(name) && !numbers.contains(name) &&\n            !values')
brk('a class does not hide other names behind its own', WRITTEN, 'if (const auto type = own.find(scope.owner); alone && type != own.end())', 'if (const auto type = own.find(scope.owner); alone && !BROKEN && type != own.end())')
brk('an alias in an `#if` is overlooked', WRITTEN, 'if (const auto *conditional = stmtAs<ConditionalStmt>(member.get()))', 'if (const auto *conditional = stmtAs<ConditionalStmt>(member.get()); conditional && !BROKEN)')
brk('a default type argument is overlooked', WRITTEN, 'return !one.defaultType ||', 'return BROKEN || !one.defaultType ||')
# A case with changed facts catches it. No program was found that needs the line.
brk('what `constexpr for` makes for an element counts as unknown', WRITTEN,
    'last.lexeme == "__constexpr_for_element")', 'last.lexeme == "__constexpr_for_element" && !BROKEN)')
# A case with changed facts catches it. No program was found that gets there.
brk('the bytes of a file are taken for granted', WRITTEN,
    '  case TokenKind::EMBED_BYTES:\n    return false;', '  case TokenKind::EMBED_BYTES:\n    return BROKEN;')
brk('lifetimes written before a `::` are not missed', WRITTEN, 'if (this->names.withLifetimes.contains(path[i].lexeme))', 'if (!BROKEN && this->names.withLifetimes.contains(path[i].lexeme))')

# --- what a body writes (LC-3)
brk('written: a local keeps its own lifetimes', BODY, 'written = writtenSlots(id, type);', 'if (!BROKEN)\n        written = writtenSlots(id, type);')
brk('written: a local takes the caller\'s lifetime for its own', BODY, 'if (written[i] == boundRegion || written[i] <= positions.size()) {\n', 'if (written[i] == boundRegion || (!BROKEN && written[i] <= positions.size())) {\n')
brk('written: only the signature says what a type parameter is', TYPES, '  if (local) {\n    const RegionTypes numbered', '  if (!BROKEN && local) {\n    const RegionTypes numbered')
brk('written: `static` is an ordinary lifetime', BODY, '    return number == staticRegion || number == boundRegion\n               ? number\n               : positions[number - 1];\n  }', '    if (BROKEN && number == staticRegion && !positions.empty())\n      return positions[0];\n    return number == staticRegion || number == boundRegion\n               ? number\n               : positions[number - 1];\n  }')
brk('written: two slots of a local that an alias makes one', BODY, 'storage.typed.regions.push_back(first->second);', 'storage.typed.regions.push_back(BROKEN ? region : first->second);')
brk('written: two slots of a value that an alias makes one', BODY, 'own = known->second;', 'own = BROKEN ? temporaryRegion() : known->second;')
brk('written: a value can be shorter than written', BODY, 'flow(at, made[i], own[i], "a written lifetime");', 'if (!BROKEN)\n        flow(at, made[i], own[i], "a written lifetime");')
brk('written: a value can be longer than written', BODY, 'flow(at, own[i], made[i], "a written lifetime");', 'if (!BROKEN)\n        flow(at, own[i], made[i], "a written lifetime");')
brk('written: a class before a `::`', BODY, 'relateBoth(at, own(*signature.owner), type->regions);', 'if (!BROKEN)\n        relateBoth(at, own(*signature.owner), type->regions);')
brk('written: a base that supplies a static member', 'src/compiler/semantic_region_schemes.cpp', '          if (!result.inherits)\n', '          if (!result.inherits || BROKEN)\n')
brk('written: a static call that does not show its class', BODY, '          !namesOwner(instruction))', '          !namesOwner(instruction) && !BROKEN)')
brk('written: a type argument of a call', BODY, 'equate(at, own(signature.arguments[i].regions), given[i]);', 'if (!BROKEN)\n          equate(at, own(signature.arguments[i].regions), given[i]);')
brk('written: a lifetime argument of a call', BODY, 'equate(at, own(signature.lifetimes), lifetimes);', 'if (!BROKEN)\n        equate(at, own(signature.lifetimes), lifetimes);')
brk('written: the type of a value', BODY, 'equate(at, made.regions, type->regions);', 'if (!BROKEN)\n      equate(at, made.regions, type->regions);')
brk('written: what no operation shows is overlooked', BODY, 'if ((!written.inherits || !written.defaults.empty()) &&\n', 'if (!BROKEN && (!written.inherits || !written.defaults.empty()) &&\n')
brk('written: a default type argument that the call relies on', WRITTEN, '    result.emplace_back(i, std::move(*one->type));\n', '    if (!BROKEN)\n      result.emplace_back(i, std::move(*one->type));\n')
brk('written: a type that nobody describes counts as judged', WRITTEN, 'if (type.incomplete ||\n        (called', 'if ((!BROKEN && type.incomplete) ||\n        (called')
brk('written: an expression that nobody describes counts as judged', WRITTEN, 'if (written.incomplete ||\n        (called', 'if ((!BROKEN && written.incomplete) ||\n        (called')
brk('what only the lowered body shows is not looked at', WRITTEN, 'if (value.source && !seen.contains(value.source))', 'if (value.source && !seen.contains(value.source) && !BROKEN)')

# --- the two places of an error
brk('a place in another block is not looked for', CHECK, 'return sourceBeside(body, block.id, written);', 'return BROKEN ? std::nullopt : sourceBeside(body, block.id, written);')
brk('a temporary ends nowhere', BODY,
    '        if (end.expression == expression) {', '        if (!BROKEN && end.expression == expression) {')
brk('the text of the checked program is always kept', CHECK, '      return checkedMirWanted;\n', '      return checkedMirWanted || BROKEN;\n')

# --- what a suggested name must keep
brk('suggestion: a new name forgets what the result held', CHECK, '    if (renamed.empty())', '    if (BROKEN || renamed.empty())')
brk('suggestion: a longer lifetime counts too', CHECK, 'renamed.contains(*slot) && !implied)', 'renamed.contains(*slot) && (BROKEN || !implied))')
brk("suggestion: the result's own slots count", CHECK, ' || longer->kind == shorter->kind)', ' || (!BROKEN && longer->kind == shorter->kind))')

brk('an overlooked error fails the instance of a generic', 'src/compiler/hir_lowering.cpp', '      if (overlook && overlook(diagnostic))\n        continue;\n      failed |=', '      if (overlook && overlook(diagnostic)) {\n        failed |= BROKEN;\n        continue;\n      }\n      failed |=')

# --- the signature of a function that a caller's error comes from
brk('suggestion: a written promise is changed', CHECK, '           !writesLifetimes(body->function->returnType()) &&', '           (BROKEN || !writesLifetimes(body->function->returnType())) &&')
brk('suggestion: a result that the callee stores is not followed', CHECK, '        if (callee && !result)\n', '        if (callee && !result && !BROKEN)\n')
brk('suggestion: a callee that is not needed is named', CHECK, '      if (errors(callees) == least)', '      if (!BROKEN && errors(callees) == least)')
brk('suggestion: a constructor that nobody wrote hides the place', SUGGESTION, '    return body.constructor && body.constructor->name().generated;', '    return body.constructor && body.constructor->name().generated && !BROKEN;')
brk('suggestion: a signature is printed that leaves the error', CHECK, '(result.text.declarations.empty() || !helps(caller, callees, result))', '(result.text.declarations.empty() || (!BROKEN && !helps(caller, callees, result)))')
brk('suggestion: a function without a body is told what to write', CHECK, 'dispatched(key) || !body || !hasBody(*body)', 'dispatched(key) || (!BROKEN && (!body || !hasBody(*body)))')
brk('suggestion: the message shows what a caller refuses', CHECK, '        if (!judged.covered || !judged.settled || judged.errors() != 0)', '        if (!BROKEN && (!judged.covered || !judged.settled || judged.errors() != 0))')
brk('suggestion: the message shows a declaration of another package', MESSAGES, '        return foreign.contains(declaration.name.source) ||', '        return (!BROKEN && foreign.contains(declaration.name.source)) ||')
brk('suggestion: the message leaves a lifetime of a type open', SUGGESTION, 'index, name, named != type.regions.size());', 'index, name, !BROKEN && named != type.regions.size());')
brk('suggestion: the message leaves out the other declarations', MESSAGES, '  for (std::size_t i = 1; i <= others; ++i)', '  for (std::size_t i = 1; !BROKEN && i <= others; ++i)')
brk('suggestion: the message shows another name for a chosen one', MESSAGES, '(length != 0 && text->compare(', '(!BROKEN && length != 0 && text->compare(')
brk('suggestion: the message shows a constructor', MESSAGES, '  if (body.address.kind == MirBodyKind::Constructor || !body.suggestion ||', '  if ((!BROKEN && body.address.kind == MirBodyKind::Constructor) || !body.suggestion ||')
brk('suggestion: the old type of a result still proves a relation', CHECK, '      forgetResultBounds(generated, own->second);', '      if (!BROKEN)\n        forgetResultBounds(generated, own->second);')
brk('suggestion: errors are not told apart by what they borrow', CHECK, 'wrong.emplace(from ? from->line : 0, from ? from->start : loan,', 'wrong.emplace(BROKEN ? 0 : from ? from->line : 0, BROKEN ? 0 : from ? from->start : loan,')
brk('suggestion: only one signature is changed at a time', CHECK, '      if (!all.empty())\n        choices', '      if (!all.empty() && !BROKEN)\n        choices')
brk('suggestion: bodies ask for what the old result needed', CHECK, '      if (!dispatched(key))\n        trial.needs.erase(key);', '      if (!BROKEN && !dispatched(key))\n        trial.needs.erase(key);')
brk('suggestion: a result with two lifetimes gets one name', CHECK, '        completeResult(key,', '        if (!BROKEN) completeResult(key,')
brk('an ambiguous result is not called that', CHECK, '    return position != generated.positionOf.end() &&\n', '    return !BROKEN && position != generated.positionOf.end() &&\n')
brk('a result that has the lifetime of an input is called ambiguous', CHECK, '           !signature.input[position->second];', '           (BROKEN || !signature.input[position->second]);')

GUARDED = "#ifndef GTI_REGION_BREAK_SELECTED\n#define GTI_REGION_BREAK_SELECTED\n" + shared.SELECT + "#endif\n"


brk('a variable counts as a type of its name', WRITTEN,
    '      if (!variables.contains(name))', '      if (BROKEN || !variables.contains(name))')

# --- LC-5: overwritten references, and the elements of range loops
brk('a borrow outlives the reference it goes through', BODY, '    retireLoans();\n    findElementSource', '    if (!BROKEN)\n      retireLoans();\n    findElementSource')
brk('overwriting a variable ends the borrows of itself', BODY,
    '            return step.kind == Projection::Kind::MutableReference;\n          }))\n        continue;',
    '            return step.kind == Projection::Kind::MutableReference;\n          }) && !BROKEN)\n        continue;')
brk('overwriting any variable ends a borrow', BODY,
    '        for (const Point at : output.problem.variables[variable].definitions)\n          output.problem.retired.emplace_back(loan, at);',
    '        for (const Variable &other : output.problem.variables)\n          for (const Point at : other.definitions)\n            if (BROKEN || &other == &output.problem.variables[variable])\n              output.problem.retired.emplace_back(loan, at);')
brk('an element borrows the cursor in every loop', BODY,
    '            loopElements.insert(instruction.id);', '            if (!BROKEN)\n              loopElements.insert(instruction.id);')
brk('an element borrows the range outside loops too', BODY,
    '    if (!loopElements.contains(instruction.id) ||', '    if ((!BROKEN && !loopElements.contains(instruction.id)) ||')
brk('a cursor without the attribute lends the range', BODY,
    '      if (!range.disjointElements ||\n', '      if ((!range.disjointElements && !BROKEN) ||\n')
brk('a cursor lends its own parts for longer', BODY, '!lends(callee) ||', '(!lends(callee) && !BROKEN) ||')
brk('a cursor that keeps an address lends the range', BODY, '    if (!keepsMutable(cursor))', '    if (!keepsMutable(cursor) && !BROKEN)')
brk('steps over an array borrow the same element', BODY, '    if (loaned && !walked) {', '    if (loaned && (!walked || BROKEN)) {')
brk('any `mut` borrow through a reference is a step', BODY,
    'walkedArrays.contains(storage.id);', '(BROKEN || walkedArrays.contains(storage.id));')
brk('a cursor returns a written lifetime without the attribute', BODY,
    '        disjoint(*program.findFunctionInstance(address.owner)))\n', '        (BROKEN || disjoint(*program.findFunctionInstance(address.owner))))\n')
brk('a cursor lends nothing that it refers to', BODY,
    '!throughObject.contains(i) &&', '(BROKEN || !throughObject.contains(i)) &&')
brk('a written lifetime excuses a part of the cursor', BODY,
    '      output.lends = next != object->first;', '      output.lends = BROKEN || next != object->first;')
brk('the attribute grants a written lifetime by hand', BODY,
    '      if (loopElements.contains(instruction.id) || lends', '      if (BROKEN || loopElements.contains(instruction.id) || lends')
brk('an overridable operator lends what one body lends', BODY,
    '           !function.virtualMethod && !function.overrideMethod;', '           (BROKEN || (!function.virtualMethod && !function.overrideMethod));')
brk('operands of one instruction share a point', BODY,
    '    const bool staged = stagedAt', '    const bool staged = !BROKEN && stagedAt')
brk('operands of one step that conflict go unnoticed', BODY,
    '          return unsupported("operands of one step that conflict");',
    '          return BROKEN ? void() : unsupported("operands of one step that conflict");')
brk('the check analyses every body of the library', CHECK,
    '  if (options.lowerLibraryReachableOnly)', '  if (options.lowerLibraryReachableOnly && !BROKEN)')

brk('a receiver behind a stored reference is borrowed last', BODY,
    '            !keepsItsPlace(receiverPlace(call)))', '            !BROKEN && !keepsItsPlace(receiverPlace(call)))')
brk('every receiver is borrowed before its operand', BODY,
    '           !place.alternative &&', '           !BROKEN && !place.alternative &&')
brk('an operand borrows the receiver in its first block only', BODY,
    '        earlyReceivers[instruction.id].push_back(&call);',
    '        earlyReceivers[instruction.id].push_back(&call);\n        if (BROKEN) return;')
brk('taking an address is no access', BODY,
    '      access(at, place, AccessKind::Read, "a read");\n      Typed result{.type = operand.type',
    '      if (BROKEN) {\n        use(place.storage, at);\n        passedOn = true;\n      } else\n        access(at, place, AccessKind::Read, "a read");\n      Typed result{.type = operand.type')
brk('the address for a reference field is no access', BODY,
    '      access(at, place, AccessKind::Read, "a read");\n      Typed result{.type = operand.type',
    '      if (BROKEN && body.kind == MirBodyKind::Constructor) {\n        use(place.storage, at);\n        passedOn = true;\n      } else\n        access(at, place, AccessKind::Read, "a read");\n      Typed result{.type = operand.type')
brk('a field borrows before the address of its argument is taken', BODY,
    'const bool address = instruction.operation == MirOperation::AddressOf;',
    'const bool address = instruction.operation == MirOperation::AddressOf;\n          if (BROKEN && address)\n            continue;')
brk('a field borrows at the first address of its parameter', BODY,
    '!fills(loan, instruction.hirValue)', '(!BROKEN && !fills(loan, instruction.hirValue))')
brk('an operand without an access goes unnoticed', BODY,
    '    if (usesPlace(operand) && !passedOn &&', '    if (!BROKEN && usesPlace(operand) && !passedOn &&',
    unnoticed='the switch above it knows no such kind either. Without both, region_made_up_operand_of_an_unknown_kind fails')
brk('a field that its class does not have goes unnoticed', BODY, '            !throughBases(at.typed.type, step.field, at.place.projections))', '            !throughBases(at.typed.type, step.field, at.place.projections) && !BROKEN)')
brk('two members of a forged union are apart', BODY, '                            owner->unionLayout.has_value();', '                            !BROKEN && owner->unionLayout.has_value();')
brk('a skipped place goes unnoticed', BODY, '    if (named && !used &&\n', '    if (!BROKEN && named && !used &&\n')
brk('a destination that nothing fills goes unnoticed', BODY, '    if (instruction.destination && !filled &&\n', '    if (!BROKEN && instruction.destination && !filled &&\n')
brk('a member of a union keeps its place', BODY, '          at.alternative = true;', '          at.alternative = !BROKEN;',
    unnoticed='a union member is no `Part`, so nothing in it is lent. Without both, '
    'region_check_alternative_consumption fails')

brk('a function pointer hides what its function needs', BODY,
    '    if (kind == IntrinsicKind::FunctionPointerFromItem) {', '    if (!BROKEN && kind == IntrinsicKind::FunctionPointerFromItem) {')
brk('a native callback hides what its function needs', BODY,
    '      if (instruction.operation == MirOperation::NativeCallback) {',
    '      if (!BROKEN && instruction.operation == MirOperation::NativeCallback) {')
brk('a callable hides what the body of its function needs', BODY,
    '    const InferredRelations *const needs = needsOf(key);', '    const InferredRelations *const needs = BROKEN ? nullptr : needsOf(key);')
brk('a converted function is not followed', CHECK,
    '          if (instruction.functionPointerFunctionTarget)', '          if (instruction.functionPointerFunctionTarget && !BROKEN)')
brk('a converted closure is not followed', CHECK,
    '          if (instruction.functionPointerLambdaTarget)', '          if (instruction.functionPointerLambdaTarget && !BROKEN)')
brk('a native callback is not followed', CHECK,
    '          if (instruction.nativeCallbackAdapter)', '          if (instruction.nativeCallbackAdapter && !BROKEN)')

brk('a temporary ends only with the first end of its expression', BODY,
    '          endStorage(storage, end.at);\n', '          endStorage(storage, end.at);\n          if (BROKEN)\n            break;\n')
brk('a temporary ends with a statement that a macro runs inside', BODY,
    '            madeIn.emplace(instruction.id, value->second);', '            madeIn.emplace(instruction.id, BROKEN ? 0 : value->second);')
brk('what a consumed object lent is lost to its destructor', BODY,
    '    if (!types.destroys(object->typed.type))\n      return;\n    if (endsReceiver', '    if (BROKEN || !types.destroys(object->typed.type))\n      return;\n    if (endsReceiver')
brk('the end of an object that its call destroys is overlooked', BODY,
    '          if (consumed)\n', '          if (consumed && !BROKEN)\n')
brk('a consumed object lends only what its own fields refer to', BODY,
    '    if (declared.type.kind != Kind::Class)\n      return;\n    // Resolve the projection in the caller',
    '    if (declared.type.kind != Kind::Class || (BROKEN && !object.place.projections.empty()))\n      return;\n    // Resolve the projection in the caller')
brk('a consumed object is destroyed as the class that declares the method', BODY,
    '    std::optional<Resolved> object = holderPlace(receiver);\n    if (!object)\n      return unsupported("a consumed object without a place");\n',
    '    std::optional<Resolved> object = holderPlace(receiver);\n    if (!object)\n      return unsupported("a consumed object without a place");\n    if (BROKEN && object->typed.type != declared.type)\n      return;\n')
brk('every method lends as if it consumed its object', BODY,
    '        consuming = shape->receiver->type.kind != Kind::Reference &&', '        consuming = (BROKEN || shape->receiver->type.kind != Kind::Reference) &&')
brk('a virtual method is taken for one that nobody overrides', BODY,
    '                    !function->virtualMethod && !function->overrideMethod;', '                    (BROKEN || (!function->virtualMethod && !function->overrideMethod));')
brk('a consumed object lends what it owns behind a pointer', BODY,
    '                         return step.kind == Projection::Kind::Part;', '                         return BROKEN || step.kind == Projection::Kind::Part;')
brk('a consumed object lends what is part of it', BODY,
    '    if (!consuming || place.alternative || place.references.size() < 2)\n      return false;', '    if (BROKEN && consuming && place.references.size() < 2)\n      return true;\n    if (!consuming || place.alternative || place.references.size() < 2)\n      return false;')
# A case with changed facts catches it. No program was found that needs the line.
brk('an update in place is no access', BODY,
    '      access(at, place, AccessKind::Read, "a read");\n      access(at, place, AccessKind::Write, "an assignment");', '      if (!BROKEN) { access(at, place, AccessKind::Read, "a read");\n      access(at, place, AccessKind::Write, "an assignment"); }')
brk('a reference read from a payload is no access', BODY,
    '    case PayloadExtractionKind::CopyReference:\n      access(', '    case PayloadExtractionKind::CopyReference:\n      if (!BROKEN) access(')
brk('a reference moved out of a payload is no access', BODY,
    '    case PayloadExtractionKind::TransferReference:\n      access(', '    case PayloadExtractionKind::TransferReference:\n      if (!BROKEN) access(')
brk('an operation that replaces the object in a storage is no access', BODY,
    '          access(at, *holder, AccessKind::Exclusive, "a construction");', '          if (!BROKEN) access(at, *holder, AccessKind::Exclusive, "a construction");',
    unnoticed='the end of the old object is an access, too. Without both, '
    'region_check_replaced_in_a_storage fails')
brk('a consumed object lends what one of its alternatives holds', BODY,
    '    if (!consuming || place.alternative ||', '    if (!consuming || (!BROKEN && place.alternative) ||',
    unnoticed='a union member is no `Part`, so nothing in it is lent. Without both, '
    'region_check_alternative_consumption fails')
brk('the end of a consumed object is not looked for', BODY,
    '        !destroyed(object->storage))', '        !BROKEN && !destroyed(object->storage))')
brk('what a closure writes in its signature is not described', WRITTEN,
    '  if (closure && closure->source &&', '  if (!BROKEN && closure && closure->source &&')
brk('a closure owns the lifetimes of what is around it', 'src/compiler/semantic_region_schemes.cpp', '(body.kind == Kind::Lambda ? info.kind == SchemeRegionKind::Declared\n', '(body.kind == Kind::Lambda ? BROKEN || info.kind == SchemeRegionKind::Declared\n')
brk('the type parameters of a constructor are unknown in its closures', 'src/compiler/semantic_region_schemes.cpp',
    '        parameters = &constructor->genericParameters;\n    break;', '        parameters = BROKEN ? parameters : &constructor->genericParameters;\n    break;')
brk('a closure in a constructor has no type parameters of it', 'src/compiler/semantic_region_schemes.cpp',
    'enclosing != nullptr || lambda.lexicalConstructor == nullptr\n', 'BROKEN || enclosing != nullptr || lambda.lexicalConstructor == nullptr\n')
brk('a variable that a body reads is taken for a type', WRITTEN,
    '        name && value.symbol != 0 &&', '        !BROKEN && name && value.symbol != 0 &&')
brk('a variable that a closure declares is taken for a type', WRITTEN,
    '      found.judged.insert(&binding.variable->name());', '      if (!BROKEN) found.judged.insert(&binding.variable->name());')
brk('a parameter of a closure is taken for a type', WRITTEN,
    '      found.judged.insert(&binding.parameter->name);', '      if (!BROKEN) found.judged.insert(&binding.parameter->name);')
brk('a name in a pattern of a closure is taken for a type', WRITTEN,
    '      found.judged.insert(&*binding.payloadPattern);', '      if (!BROKEN) found.judged.insert(&*binding.payloadPattern);')
brk('the name of a capture is taken for a type', WRITTEN,
    '      found.judged.insert(&capture.name);', '      if (!BROKEN) found.judged.insert(&capture.name);')
brk("a constructor's own lifetime need not say that it outlives the class's", TYPES + '|h',
    'ofClass[shorter] && unwritten[longer]);', 'ofClass[shorter] && (BROKEN || unwritten[longer]));')
brk("a constructor's unwritten lifetime has to say that it outlives the class's", TYPES + '|h',
    '(shorter < ofClass.size() &&', '(!BROKEN && shorter < ofClass.size() &&')

# --- what runs during compilation is judged before it runs
STAGED, CONSTEXPR = 'src/compiler/regions/staged.cpp', 'src/compiler/semantic_constexpr.cpp'
SCHEMES = 'src/compiler/semantic_region_schemes.cpp'
brk('a constant runs what the check refused', STAGED,
    '  return !open && errors_.empty();', '  return BROKEN || (!open && errors_.empty());')
brk('a constant is accepted if no message refuses it', STAGED,
    'open = unproven(report, mir);', 'open =\n      BROKEN ? std::nullopt : unproven(report, mir);')
brk('a refused body of a constant has no message', STAGED,
    '  if (open && errors_.empty()) {', '  if (!BROKEN && open && errors_.empty()) {')
brk('the messages of the lifetime check of a constant are lost', STAGED,
    '  errors_ = std::move(messages);', '  if (!BROKEN) errors_ = std::move(messages);')
brk('a verdict of a constant is not read', STAGED,
    '    if (body.verdict != RegionVerdict::Accepted ||', '    if ((!BROKEN && body.verdict != RegionVerdict::Accepted) ||')
brk('a body of a constant that was not judged is not noticed', STAGED,
    '    if (!body || hasCode(mir, address, *body))', '    if (!BROKEN && (!body || hasCode(mir, address, *body)))')
brk('a constant that was not judged is interpreted from its source', CONSTEXPR,
    'if (!result && !context.stagedProgramAccepted) {', 'if (!BROKEN && !result && !context.stagedProgramAccepted) {')
brk('a constant that was not judged answers no', CONSTEXPR,
    'if (refused && !context.dispensable && !askedAgain) {', 'if (!BROKEN && refused && !context.dispensable && !askedAgain) {')
brk('a constant that helps to answer an open question is an error', CONSTEXPR,
    '  const bool askedAgain =\n', '  const bool askedAgain = !BROKEN &&\n')
brk('a constant without the open type is dropped with the open question', CONSTEXPR,
    ' && openConstantInputs(substitution);', ' && (BROKEN || openConstantInputs(substitution));')
brk('a constant that was not judged is dropped with the question', CONSTEXPR,
    'requestSession.bodyContext->keep(std::move(keep));', '(BROKEN ? void() : requestSession.bodyContext->keep(std::move(keep)));')
brk('a limit that is met before a constant runs answers no', CONSTEXPR,
    '    refused = true;', '    refused = !BROKEN || result->failure != ConstantEvaluationFailure::ResourceLimit;')
brk('a refused constant counts as reported', CONSTEXPR,
    '    if (!refusals[index].reportedBy(reported) &&', '    if (!BROKEN && !refusals[index].reportedBy(reported) &&')
brk('the borrow of a call is not asked for again with a body that was missing', 'src/compiler/semantic_ownership_analysis.cpp',
    '  return withBodyDemands([&] {\n    return completeBorrowQueryOnce(',
    '  if (BROKEN)\n    return completeBorrowQueryOnce(key, result, parameters, name, site,\n                                   constructor);\n'
    '  return withBodyDemands([&] {\n    return completeBorrowQueryOnce(')
brk('a refusal without a body that its constant needs is final', CONSTEXPR,
    'refusal.missing = requestSession.bodyContext->neededSince(needsAtStart);',
    'refusal.missing = BROKEN ? std::vector<const FunctionDecl *>() : requestSession.bodyContext->neededSince(needsAtStart);')
brk('a stored macro program answers for the lifetime check', CONSTEXPR,
    '  return nativeConstants() ? nullptr : macroProofAccess();',
    # The record of evaluated constants turns the lookup off as well, today.
    '  if (BROKEN && requestSession.stagedConstants)\n    requestSession.stagedConstants->instances = nullptr;\n'
    '  return nativeConstants() && !BROKEN ? nullptr : macroProofAccess();')
# A case asks SemanticVisitor directly. No program needs it: Frontend gives an enforcing analysis no such store.
brk('the lifetime check has a store of verified programs', 'src/compiler/semantic_analyzer.cpp',
    '  proceduralVerificationCache = nativeConstants() ? nullptr', '  proceduralVerificationCache = !BROKEN && nativeConstants() ? nullptr')
brk('a stored expansion answers for the lifetime check', 'src/compiler/semantic_macro.cpp',
    '        nativeConstants() ? nullptr\n        : adoptedPreamble', '        !BROKEN && nativeConstants() ? nullptr\n        : adoptedPreamble',
    unnoticed='the setter keeps no such store. Without both, region_constants_from_no_saved_expansion fails')
brk('a constant may not lend a temporary to a runtime call', 'src/compiler/mir_program_verifier.cpp',
    '(program.isStagedForNativeCheck() ||\n                         program.checkedPackageDefinition(', '((!BROKEN && program.isStagedForNativeCheck()) ||\n                         program.checkedPackageDefinition(')
# What no loan names reaches the lifetime check only through these.
brk('a consuming method may not hand out text', 'src/compiler/mir_program_verifier.cpp',
    '        const bool consumedContents =\n            program.requires', '        const bool consumedContents =\n            !BROKEN && program.requires')
brk('a temporary that no loan names may not be a receiver', 'src/compiler/mir_carrier_flow.cpp',
    '  return materialization && place.type.kind == SemanticType::Class &&\n         place.traits.containsBorrowedState &&\n         producer->kind == MirInstructionKind::Call &&', '  return !BROKEN && materialization && place.type.kind == SemanticType::Class &&\n         place.traits.containsBorrowedState &&\n         producer->kind == MirInstructionKind::Call &&')
brk('text without a recorded origin is taken for static', 'src/compiler/semantic_ownership_analysis.cpp',
    '           (staticTextDeclaration(resolved->declaration->returnType(),', '           (BROKEN || staticTextDeclaration(resolved->declaration->returnType(),')
brk('a constant that only names an open type is refused', BODY,
    '(names && types.staged)', '(names && !BROKEN && types.staged)')
brk('a constant that only names a closure is refused', BODY,
    '!(names && reason == undefinedClosure)', '!(names && !BROKEN && reason == undefinedClosure)')
brk('a function that only names a closure of a generic body is refused', BODY,
    'return !holdsUnknown(body.returnType) &&', 'return (!BROKEN || types.staged) && !holdsUnknown(body.returnType) &&')
brk('a constant that leads to a closure it only names is accepted', BODY,
    '(type.kind == Kind::Lambda && !program', '(type.kind == Kind::Lambda && !BROKEN && !program')
# A case with changed facts catches it. No program was found that needs the line.
brk('a constant that holds an open type is accepted', BODY,
    'return type.kind == Kind::Unknown || type.kind == Kind::TypeParameter ||\n           (type.kind == Kind::Lambda', 'return (!BROKEN && (type.kind == Kind::Unknown || type.kind == Kind::TypeParameter)) ||\n           (type.kind == Kind::Lambda')
brk('a constant may not reach a runtime call', STAGED,
    '    // Without a signature the check refuses the call itself.\n    if (signature)\n',
    '    // Without a signature the check refuses the call itself.\n    if (signature && !BROKEN)\n')
brk('a constant may not reach a runtime constructor', STAGED,
    '                        one.typeArguments, one.parameterTypes, nullptr);\n    if (signature)\n',
    '                        one.typeArguments, one.parameterTypes, nullptr);\n    if (signature && !BROKEN)\n')
brk('a constant may not name a class that it has no objects of', 'src/compiler/hir_lowering.cpp',
    'if (constantClosure && !constantSignatures &&\n        (declaration->kind == ClassKind::Union', 'if (constantClosure && (BROKEN || !constantSignatures) &&\n        (declaration->kind == ClassKind::Union')
brk('a constant may not name a closure', 'src/compiler/hir_lowering.cpp',
    '(constantSignatures || output.program.lambdas.empty())', '((!BROKEN && constantSignatures) || output.program.lambdas.empty())')
brk('a constant may not have an object on a path that it does not take', 'src/compiler/mir_constant_evaluator.cpp',
    'const bool eager = procedural || !program.isStagedForNativeCheck();', 'const bool eager = BROKEN || !program.isStagedForNativeCheck();')
brk('a constant may not name a virtual function that it cannot run', 'src/compiler/mir_program_verifier.cpp',
    '           program.isStagedForNativeCheck()) &&\n          std::find(', '           (!BROKEN && program.isStagedForNativeCheck())) &&\n          std::find(')
brk('a constant may not name a function as a value', 'src/compiler/mir_program_verifier.cpp',
    '                program.isStagedForNativeCheck()) ||\n              target->linkage', '                (!BROKEN && program.isStagedForNativeCheck())) ||\n              target->linkage')
brk('a constant may not give a closure to a function that it cannot run', 'src/compiler/mir_program_verifier.cpp',
    '  return target && program.isStagedForNativeCheck() &&\n         target->definitionKind', '  return !BROKEN && target && program.isStagedForNativeCheck() &&\n         target->definitionKind')
brk('a constant may not make a closure in the call of a function that it cannot run', 'src/compiler/mir_program_verifier.cpp',
    '              (!constantStopsAt(program, functionTarget) &&\n', '              ((BROKEN || !constantStopsAt(program, functionTarget)) &&\n')
brk('a constant may not lend a closure that it makes in the call', 'src/compiler/mir_program_verifier.cpp',
    '            constantStopsAt(program, functionTarget) ||\n', '            (!BROKEN && constantStopsAt(program, functionTarget)) ||\n')
brk('a constant does not know what a callee does with a function', 'src/compiler/hir_lowering.cpp',
    '        if (constantSignatures) {\n          // The analysis', '        if (constantSignatures && !BROKEN) {\n          // The analysis')
brk('a constant does not know that a destructor can read text', 'src/compiler/semantic_constexpr.cpp',
    '    return facts.lifecycleBoundBorrowCarrierFor(type);', '    return BROKEN ? SemanticInstanceProvider::lifecycleBoundBorrowCarrierFor(type) : facts.lifecycleBoundBorrowCarrierFor(type);')
brk('a runtime call in a constant can change any global', 'src/compiler/regions/globals.cpp',
    '  return row && row->determined;\n}\n\nbool ClosedCalls::stopsAt(', '  return !BROKEN && row && row->determined;\n}\n\nbool ClosedCalls::stopsAt(')
brk('a runtime constructor in a constant can change any global', 'src/compiler/regions/globals.cpp',
    '  return row && row->determined;\n}\n\nClosedCalls::ClosedCalls', '  return !BROKEN && row && row->determined;\n}\n\nClosedCalls::ClosedCalls')
brk('a constant does not know the lifetimes of the function around it', SCHEMES,
    '    if (impl.currentFunctionDeclaration)\n      name(', '    if (impl.currentFunctionDeclaration && !BROKEN)\n      name(')
brk('a constant does not know the lifetimes of the class around it', SCHEMES,
    '    if (impl.currentClass) {\n      const RegionScheme &open = scheme({Kind::Class, *impl.currentClass});', '    if (impl.currentClass && !BROKEN) {\n      const RegionScheme &open = scheme({Kind::Class, *impl.currentClass});')

# --- the check in the build's own analysis
HIR, FRONTEND, LOWERING = (f'src/compiler/{name}.cpp' for name in ('hir_lowering', 'frontend', 'mir_body_lowering'))
CHECKED, LINKED = 'src/compiler/regions/check.cpp', 'src/compiler/region_check_linked.cpp'
brk('an error has no place without debug information', CHECKED,
    'if (!source || id == 0)', 'if (!source || id == 0 || (BROKEN && !body.sourceDebug.tables))')
brk('a function that nothing calls has no name for the linked program', LINKED,
    'names.instance(address),\n', 'BROKEN && address.owner > 1 ? std::string() : names.instance(address),\n')
brk('the build compiles what only the check needs', HIR,
    '    output.program = std::move(finished);\n', '    if (!BROKEN)\n      output.program = std::move(finished);\n    else\n      output.program = made.program;\n')
brk('the build does not judge a constructor that nothing calls', HIR,
    '    if (inspectsApart && output.program.valid_)', '    if (!BROKEN && inspectsApart && output.program.valid_)')
brk('the statistics count what only the check needs', HIR,
    '    const UncountedWork uncounted;', '    const UncountedWork uncounted(!BROKEN);')
brk('the apart MIR has no scopes', FRONTEND,
    '    apart.recordScopeEnds = true;', '    apart.recordScopeEnds = !BROKEN;')
brk('the MIR of the build has no scopes', FRONTEND,
    '  lowerer.recordScopeEnds = options.needsRegionFacts();', '  lowerer.recordScopeEnds = !BROKEN && options.needsRegionFacts();')
brk('only one variable of a scope ends with it', LOWERING,
    '        present |= scopeBindings[index - 1].binding == binding;', '        present |= BROKEN || scopeBindings[index - 1].binding == binding;')

# --- an editor judges the open file without the bodies of its imports
brk('an editor takes the code it sees for all there is', 'src/compiler/regions/globals.cpp',
    'bool staged, bool part)\n    : program(program), staged(staged) {\n', 'bool staged, bool part)\n    : program(program), staged(staged) {\n  part = part && !BROKEN;\n')
brk('an editor does not count a conflict that it leaves', CHECK,
    '      open += report.leftToProgram;', '      open += BROKEN ? 0 : report.leftToProgram;')
brk('an editor does not ask about overrides with needs', CHECK,
    '            if (!shape || shape->mayBeDoubted())', '            if (!BROKEN && (!shape || shape->mayBeDoubted()))')
brk('an editor does not ask about classes behind an owner', TYPES,
    '  belowAnswers += result.below && !found;', '  belowAnswers += !BROKEN && result.below && !found;')
brk('an editor takes its first answer for the final one', FRONTEND,
    '      if (report.openQuestions != 0) {', '      if (!BROKEN && report.openQuestions != 0) {')
brk('an editor judges imported bodies without a question', CHECK,
    '    std::size_t open = types.answeredByDerived();', '    std::size_t open = types.answeredByDerived() + (BROKEN ? 1 : 0);')
brk('an editor takes a module for the whole program', FRONTEND,
    '        if (lowered.program.hostedStartupPlan())\n          if (auto whole', '        if (BROKEN || lowered.program.hostedStartupPlan())\n          if (auto whole')
brk('an editor judges imports that it could not lower', FRONTEND,
    '  if (!missing.empty() || !hir.valid() || !hir.inspectionGap.empty() ||\n      hir.omittedInstanceBodies != 0 ||',
    '  if ((!BROKEN && !missing.empty()) || !hir.valid() || !hir.inspectionGap.empty() ||\n      hir.omittedInstanceBodies != 0 ||',
    'the missing bodies are listed for the frontend, which then lowers everything again and drops what this pass says')
brk('an editor judges imports whose bodies are not here', FRONTEND,
    '    if (unit.recordedBodies || unit.compiledScalarInterface ||\n        unit.verifiedPackageBodies)\n      return std::nullopt;\n  if (wasCancelled',
    '    if (!BROKEN && (unit.recordedBodies || unit.compiledScalarInterface ||\n        unit.verifiedPackageBodies))\n      return std::nullopt;\n  if (wasCancelled',
    'only the driver gives the frontend files without their bodies. The editor reads every file')
brk('an editor finishes a cancelled lowering of imports', FRONTEND,
    '  if (wasCancelled(options))\n    return std::nullopt;\n  missing = ', '  if (!BROKEN && wasCancelled(options))\n    return std::nullopt;\n  missing = ',
    'the next step asks again, so only time is lost. All of them together are the break after these')
brk('an editor judges imports after it was cancelled', FRONTEND,
    '      wasCancelled(options))\n    return std::nullopt;\n  const bool digests', '      (!BROKEN && wasCancelled(options)))\n    return std::nullopt;\n  const bool digests',
    'the next step asks again, so only time is lost. All of them together are the break after these')
brk('an editor does not hear that it was cancelled', FRONTEND,
    'bool wasCancelled(const FrontendOptions &options) {\n  return options.cancellation &&', 'bool wasCancelled(const FrontendOptions &options) {\n  return !BROKEN && options.cancellation &&')
brk('an editor proves a part of a program', FRONTEND,
    '  if (report.openQuestions != 0)\n    return;\n', '  if (!BROKEN && report.openQuestions != 0)\n    return;\n')
brk('an editor proves a module without its program', FRONTEND,
    '      (part && !result.mir.hostedStartupPlan()) ||\n', '      (!BROKEN && part && !result.mir.hostedStartupPlan()) ||\n')
brk('an editor asks nothing about who imports a module', FRONTEND,
    '  if (options.lowerEntryUnitOnly && !options.requireEntryPoint)\n    return true;', '  if (!BROKEN && options.lowerEntryUnitOnly && !options.requireEntryPoint)\n    return true;')
brk('an editor does not say that a build decides', FRONTEND,
    '        result.leftToBuild = report.openQuestions;', '        result.leftToBuild = BROKEN ? 0 : report.openQuestions;')

# --- what an error names first
brk('a reason that follows from another is told first', MESSAGES,
    '    return std::tuple(reason == callsUncovered', '    return std::tuple(BROKEN ? 0 : reason == callsUncovered')
brk('reasons are told by their text', MESSAGES, 'place ? place->start : 0);', 'place && !BROKEN ? place->start : 0);')
brk('what follows is told among the causes', MESSAGES, '(follows ? following : result)', '(follows && !BROKEN ? following : result)')
brk('a borrow of a global does not name the unknown body', 'src/compiler/regions/check.cpp',
    'found->second != key)', 'found->second != key && !BROKEN)')
brk('unsafe is advised where the global is reached without C', 'src/compiler/regions/globals.cpp',
    '      if (!follow(key, one))', '      if (!follow(key, one) && !BROKEN)')
brk('unsafe is advised for a callback given in the call', 'src/compiler/regions/globals.cpp',
    '            !callsBack(*callee, true, hir, program);', '            (BROKEN || !callsBack(*callee, true, hir, program));')

# --- rows of an earlier build
brk('a stored row relates nothing', BODY,
    '        recorded.insert_or_assign(key, std::move(*needs));',
    '        recorded.insert_or_assign(key, BROKEN ? RegionRelationPairs{} : std::move(*needs));')
brk('a closed callee without a usable row is taken for an accepted one', BODY,
    '    if (source && !callee.blocks.empty())',
    '    if ((BROKEN && shape.unwritten.empty()) || (source && !callee.blocks.empty()))')
brk('a body that was not accepted gets a row', CHECK, '      if (report.verdict == RegionVerdict::Accepted) {\n        // With what', '      if (BROKEN || report.verdict == RegionVerdict::Accepted) {\n        // With what')
brk('a temporary without a known end is passed over', BODY,
    '        unsupported("a temporary whose end is not known");\n        continue;',
    '        if (!BROKEN)\n          unsupported("a temporary whose end is not known");\n        continue;')
brk('a borrow of a thread_local may be static', BODY,
    '        if (!declaration || declaration->threadLocal) {',
    '        if (!BROKEN && (!declaration || declaration->threadLocal)) {')
brk('what only constants run is not judged', HIR,
    '    for (std::size_t i = 0; constants && i < constants->all().size(); ++i) {',
    '    for (std::size_t i = 0; !BROKEN && constants && i < constants->all().size(); ++i) {')
brk('a consteval function that nothing calls is not judged', HIR,
    '(function->isConsteval() && !inspectsEveryBody)',
    '(function->isConsteval() && (BROKEN || !inspectsEveryBody))')
brk('a body of a constant without MIR is not mentioned', CHECK,
    '    for (const auto &one : constants->missingFrom(hir)) {',
    '    for (const auto &one : constants->missingFrom(hir)) {\n      if (BROKEN)\n        continue;')
brk('generic code without an instance is not mentioned', CHECK,
    '    for (const GenericBody &body : schemes.genericBodies())',
    '    if (BROKEN)\n      return;\n    for (const GenericBody &body : schemes.genericBodies())')
brk('a call through a pointer keeps no argument in its result', TYPES,
    '  for (const SchemeOutlives &relation : required) {',
    '  for (const SchemeOutlives &relation : required) {\n    if (BROKEN)\n      break;')
brk('a pointer forgets what its function needs of the signature', OVERRIDE,
    '    else\n      result.needs.emplace_back(', '    else if (!BROKEN)\n      result.needs.emplace_back(')
brk('a pointer forgets what the body of its function needs', OVERRIDE,
    '  if (needs)\n    for (const auto &[longer, shorter] : *needs)',
    '  if (!BROKEN && needs)\n    for (const auto &[longer, shorter] : *needs)')
brk("a pointer's signature relates nothing by its types", TYPES,
    '      for (std::size_t j = 1; j < part.regions.size(); ++j)',
    '      for (std::size_t j = 1; !BROKEN && j < part.regions.size(); ++j)')
brk('a signature in a signature may bind its lifetimes anywhere', TYPES,
    '        if (&part != &signature)\n', '        if (!BROKEN && &part != &signature)\n')
brk('a call need not show what its callee needs of a type argument', BODY,
    '    if (std::ranges::any_of(signature.hidden, [&](Region region) {\n          return !shown', '    if (!BROKEN && std::ranges::any_of(signature.hidden, [&](Region region) {\n          return !shown')
brk("an object shows its own type arguments to its constructor's caller", TYPES,
    'if (shape.receiver && scheme.owner.kind != SchemeOwner::Kind::Constructor)', 'if (shape.receiver && (BROKEN || scheme.owner.kind != SchemeOwner::Kind::Constructor))')
brk('what the signature of a variable says about its own lifetimes is lost', 'src/compiler/semantic_region_schemes.cpp',
    'if (binds || !result.bounds.empty() ||\n              !writesNothing({&type}', 'if ((binds && !BROKEN) || !result.bounds.empty() ||\n              !writesNothing({&type}')
brk('what a written signature says about its own lifetimes is lost', 'src/compiler/semantic_region_schemes.cpp',
    'if (binds || !result.bounds.empty() ||\n              !writesNothing(types', 'if ((binds && !BROKEN) || !result.bounds.empty() ||\n              !writesNothing(types')
brk("a row says nothing about its signature's numbering", TYPES,
    "  part(signature.unwritten, 'u');", "  if (BROKEN)\n    return \"1 of a signature with three positions\";\n  part(signature.unwritten, 'u');")
brk('the constraints of a body depend on numbers of the whole program', CHECKED,
    '          step.id != 0 && (step.kind', '          !BROKEN && step.id != 0 && (step.kind')
brk('what a closure captured is looked for outside it', BODY,
    'source && (!source->projections.empty() || isCaptured(*source))', 'source && (!source->projections.empty() || (!BROKEN && isCaptured(*source)))')
brk('a captured variable without its closure is a variable of its own', BODY,
    '    if (place.capture != 0) {\n      unsupported("a captured variable apart from', '    if (!BROKEN && place.capture != 0) {\n      unsupported("a captured variable apart from')
brk('a local variable may pass for a global', 'src/compiler/semantic_region_schemes.cpp',
    '  if (symbol->kind != SymbolKind::Enumerator &&', '  if (!BROKEN && symbol->kind != SymbolKind::Enumerator &&')
brk("a closure's result cannot come from a capture", 'src/compiler/semantic_region_schemes.cpp',
    '    for (const SchemeMember &capture : scheme.members)\n      freeTerms(capture.type, suppliers);\n    if (lambda.returnType',
    '    for (const SchemeMember &capture : scheme.members)\n      if (!BROKEN)\n        freeTerms(capture.type, suppliers);\n    if (lambda.returnType')
brk("a closure's result cannot come from what it owns", 'src/compiler/semantic_region_schemes.cpp',
    '    if (lambda.returnType.kind == SemanticType::Reference &&\n        std::ranges::any_of(lambda.captures',
    '    if (!BROKEN && lambda.returnType.kind == SemanticType::Reference &&\n        std::ranges::any_of(lambda.captures')

brk('a body does not know every function that it calls', CHECKED,
    '          if (instruction.functionTarget)\n            list.emplace_back(MirBodyKind::Function,',
    '          if (!BROKEN && instruction.functionTarget)\n            list.emplace_back(MirBodyKind::Function,')

brk("a lifetime in a specialization's pattern is not the object's", TYPES,
    '      if (!substitution.regions.contains(region)) {',
    '      if (BROKEN || !substitution.regions.contains(region)) {')

brk('nobody looks for a captured variable in its closure', BODY,
    'return place.capture != 0; }', 'return !BROKEN && place.capture != 0; }')

# --- callables for any lifetime and for one (LC-9)
HEADER = 'src/compiler/regions/types.h'
brk('callable: one for a single lifetime serves any', HEADER,
    '    if (to == boundRegion)\n      return false;', '    if (to == boundRegion)\n      return BROKEN;')
brk('callable: behind `mut` any lifetime serves one', HEADER,
    'return !isFixed(kind);', 'return BROKEN || !isFixed(kind);')
brk('callable: two of its lifetimes need not be equal', HEADER,
    '    if (!isContravariant(kind))\n      relate(from, to);', '    if (!BROKEN && !isContravariant(kind))\n      relate(from, to);')
brk('callable: two of its lifetimes need not be equal, the other way', HEADER,
    '    if (!isCovariant(kind))\n      relate(to, from);', '    if (!BROKEN && !isCovariant(kind))\n      relate(to, from);')
brk('callable: nothing keeps one where another use can change it', TYPES,
    '  fixing.emplace(carrier, found);\n  return found;', '  fixing.emplace(carrier, found && !BROKEN);\n  return found && !BROKEN;')
brk('callable: derived classes keep nothing', TYPES,
    '    if (!base && open(value.type))', '    if (!BROKEN && !base && open(value.type))')
brk('callable: a `mut` place is like any other', TYPES,
    'outer != RegionVariance::Covariant\n                                 ? SlotKind::FixedCallable', '!BROKEN && outer != RegionVariance::Covariant\n                                 ? SlotKind::FixedCallable')
brk('callable: what the function needs is lost', BODY,
    '    for (const auto &[longer, shorter] : found.needs)\n', '    for (const auto &[longer, shorter] : BROKEN ? decltype(found.needs){} : found.needs)\n')
brk('callable: a body that needs any lifetime does not say so', CHECK,
    '    types.bindCallables(key.first, key.second);\n    report.inferred.clear();\n',
    '    if (!BROKEN)\n      types.bindCallables(key.first, key.second);\n    report.inferred.clear();\n')
brk('callable: the second look at a body has the same callables as the first', CHECK,
    '      types.bindCallables(key.first, key.second);\n      const GeneratedBody generated =\n',
    '      if (!BROKEN) types.bindCallables(key.first, key.second);\n      const GeneratedBody generated =\n')
brk('callable: a relation the callee declares is lost', BODY,
    '      if (one.kind == SlotKind::Value) {\n', '      if (one.kind == SlotKind::Value && BROKEN)\n        continue;\n      if (one.kind == SlotKind::Value) {\n')
brk('callable: a lifetime does not spread back from a `mut` place', BODY,
    '        if (isFixed(flow.kind))\n          spread', '        if (!BROKEN && isFixed(flow.kind))\n          spread')
brk('callable: two of its places are read as one', TYPES,
    '  const bool shared = splitSignatures(split, fresh);', '  const bool shared = !BROKEN && splitSignatures(split, fresh);')
brk('callable: another form is not seen', OVERRIDE,
    '    fail("a conversion to a callable whose signature has another form");\n', '    if (!BROKEN)\n      fail("a conversion to a callable whose signature has another form");\n')
brk('callable: other types are not seen', OVERRIDE,
    '      fail("a conversion to a callable whose types are not its own");\n', '      if (!BROKEN)\n        fail("a conversion to a callable whose types are not its own");\n')
brk('callable: a result that nothing lends is `static`', TYPES,
    '      if (i == 0 && region == staticRegion)\n', '      if (!BROKEN && i == 0 && region == staticRegion)\n')
brk('a row leaves out which lifetimes any callable can have', TYPES,
    "  part(signature.generic, 'g');", "  if (!BROKEN)\n    part(signature.generic, 'g');")

brk('callable: generic signature-only holder slots are material', TYPES,
    '            onlyInSignatures(*scheme, pattern.genericParameterId))',
    '            !BROKEN && onlyInSignatures(*scheme, pattern.genericParameterId))')
brk('callable: a material occurrence becomes a signature slot', TYPES,
    'use.signature && !use.held &&', 'use.signature && (BROKEN || !use.held) &&')

brk('callable: generic outside slots lose contravariance', TYPES,
    '                      ? SlotKind::ContravariantCallable',
    '                      ? (BROKEN ? SlotKind::Callable : SlotKind::ContravariantCallable)')


brk('stable method receiver is borrowed before arguments', BODY,
    '    if (input->callInputRole == MirCallInputRole::Receiver &&',
    '    if (!BROKEN && input->callInputRole == MirCallInputRole::Receiver &&')
brk('unstable method receiver is borrowed after arguments', BODY,
    'if (keepsItsPlace(place))',
    'if (BROKEN || keepsItsPlace(place))')


brk('generic signature slot ignores inner variance', TYPES,
    'const RegionVariance slotVariance = result.variance[slot];',
    'const RegionVariance slotVariance = BROKEN ? variance : result.variance[slot];')


brk('a deferred receiver is used outside its call', BODY,
    'value >= valueUses.size() || valueUses[value] != 1 ||',
    'value >= valueUses.size() || (!BROKEN && valueUses[value] != 1) ||')
brk('borrowed value arguments activate together with the receiver', BODY,
    'return input && input->kind == MirInstructionKind::CallInput &&',
    'return !BROKEN && input && input->kind == MirInstructionKind::CallInput &&')
brk('the delayed range end receiver loses its read exception', BODY,
    '      rangeReads.emplace(end->second->id, begin->second->id);',
    '      if (!BROKEN) rangeReads.emplace(end->second->id, begin->second->id);')


brk('receiver reservations follow numeric block order', BODY,
    '    order = std::move(postorder);',
    '    if (!BROKEN) order = std::move(postorder);')

brk('a returned bound callable requires an ordinary supplier', TYPES,
    'return unmatched.contains(region) && positionOf[region] != boundRegion;',
    'return unmatched.contains(region) && (BROKEN || positionOf[region] != boundRegion);')


brk('suggestion: a discarded relation still changes the signature', CHECK,
    '      if (uncertainEdits.contains(key)) {',
    '      if (!BROKEN && uncertainEdits.contains(key)) {')


brk('override: a failed slot check silently approves the comparison', OVERRIDE,
    '      return fail(\n          "an override without ordinary receiver and relation positions");',
    '      return BROKEN ? void() : fail(\n          "an override without ordinary receiver and relation positions");')
brk('override: a missing base signature closes every remaining root', OVERRIDE, '            missed.push_back(\n                "an override without the signature of its base method");', '            if (BROKEN) open.clear(); else missed.push_back(\n                "an override without the signature of its base method");')
brk('override: drop an unbound value relation', OVERRIDE,
    '      return fail("an override relation without its callable binder context");',
    '      return BROKEN ? void() : fail("an override relation without its callable binder context");')


brk('callable: unproved receiver ties justify rejection', BODY,
    '              tie.invocation = callee;',
    '              if (!BROKEN) tie.invocation = callee;')
brk('callable: missing receiver contracts never reach callers', CHECK,
    '                return problem.body.missingNeeds.contains(tie.second);',
    '                return !BROKEN && problem.body.missingNeeds.contains(tie.second);')
brk('callable: an uncertain tie hides independent conflicts', CHECK,
    '            if (found == conflicts.end())',
    '            if (BROKEN || found == conflicts.end())')
brk('callable: an uncertain tie hides written requirements', CHECK,
    '            if (found == missing.end())',
    '            if (BROKEN || found == missing.end())')


brk('an accessor reserves its receiver again during the store', BODY,
    '        index && call.functionTarget == value->functionTarget &&',
    '        !BROKEN && index && call.functionTarget == value->functionTarget &&')


brk('a forwarded pointer uses argument order instead of the written type', BODY,
    '          outer.arguments, id, &SignatureShape::Argument::parameter);',
    '          outer.arguments, BROKEN && index < outer.arguments.size() ? outer.arguments[index].parameter : id, &SignatureShape::Argument::parameter);')
brk('a raw borrow drops the identity of a callable slot', TYPES,
    '        shape.callableIdentities.emplace_back(source[i], target[i + 1]);',
    '        if (!BROKEN) shape.callableIdentities.emplace_back(source[i], target[i + 1]);')


# --- ambient effects and coupled proof convergence (permanent names)
GLOBALS = 'src/compiler/regions/globals.cpp'
GLOBAL_RECORDS = 'src/compiler/region_global_effects.cpp'
brk('global: a mutable receiver never activates', BODY,
    '        if (reserve)\n          *reserve = Reservation{place, loan, own};',
    '        if (reserve && !BROKEN)\n          *reserve = Reservation{place, loan, own};')
brk('global: a class without an instance holds no function for C', GLOBALS,
    '    if (found == program.classInstances().end())\n      return true;\n    if (!seen',
    '    if (found == program.classInstances().end())\n      return !BROKEN;\n    if (!seen')
brk('global: an enum that the program does not have holds no pointer', GLOBALS,
    '      return program.findIntegralEnum(type) == nullptr;\n',
    '      return !BROKEN && program.findIntegralEnum(type) == nullptr;\n')
brk('global: known call writes are omitted', GLOBALS,
    '    for (const auto &place : effects.accesses.writes)\n      add(place, AccessKind::Write);',
    '    for (const auto &place : effects.accesses.writes)\n      if (!BROKEN) add(place, AccessKind::Write);')
brk('global: an unknown call row is treated as empty', GLOBALS,
    'point == body.instructionPoints.end() || !effects.known ||',
    'point == body.instructionPoints.end() || (!effects.known && !BROKEN) ||')
brk('global: a mutable loan loses its nonstatic source flow', GLOBALS,
    '      body.problem.flows.push_back({loan.issued, source, loan.region});\n      body.flows.push_back(\n          {body.loans[borrow.index], "a global borrow\'s source"});',
    '      if (!BROKEN) {\n        body.problem.flows.push_back({loan.issued, source, loan.region});\n        body.flows.push_back(\n            {body.loans[borrow.index], "a global borrow\'s source"});\n      }')
brk('global: failure cleanup loses its invocation target', GLOBALS,
    '      for (const auto target : targets.addresses)\n        node.invokes.emplace_back(target.kind, target.owner);',
    '      for (const auto target : targets.addresses)\n        if (!BROKEN || !block.activeFailure)\n          node.invokes.emplace_back(target.kind, target.owner);')
brk('global: a widened output origin becomes precise', GLOBAL_RECORDS,
    '    w.number(o.widened);', '    w.number(o.widened && !BROKEN);')
brk('global: missing effect facts encode as checked empty', GLOBAL_RECORDS,
    '  if (!row.known)\n    return "?";', '  if (!row.known && !BROKEN)\n    return "?";')


brk('global: a destructor behind a base is not run', GLOBALS,
    '        if (!mirDropHasPolymorphicCleanup(type))\n', '        if (BROKEN || !mirDropHasPolymorphicCleanup(type))\n')
brk('global: an operation that runs user code runs none', GLOBALS, '            if (effects(instruction.intrinsic).invokesUserCode)\n', '            if (!BROKEN && effects(instruction.intrinsic).invokesUserCode)\n')
# No test of the rule. What catches it is a valid program that is refused today
# (thread_starts_under_a_borrow_of_a_thread_local.gti, issue 1715).
brk('global: a synchronized call runs no user code', GLOBALS, '          if (effects(instruction.synchronization.kind).invokesUserCode)', '          if (!BROKEN && effects(instruction.synchronization.kind).invokesUserCode)')

brk('global: a foreign call loses its linked callback family', GLOBALS,
    '          node.direct.invokesNativeCallbacks = true;',
    '          node.direct.invokesNativeCallbacks = !BROKEN;')
brk('global: a pointer-bearing foreign call loses its raw barrier', GLOBALS,
    '                   instruction.unsafeOperation == UnsafeOperationKind::None &&',
    '                   (BROKEN || instruction.unsafeOperation == UnsafeOperationKind::None) &&')
brk('global: a missing foreign declaration counts as resolved', GLOBALS,
    '                   foreignDeclaration(*callee, hir) &&',
    '                   (BROKEN || foreignDeclaration(*callee, hir)) &&')

LINK = 'src/compiler/region_relations.cpp'
brk('link: trust a stale conversion inventory', LINK,
    '        *unit.inventory != found->second ||',
    '        (!BROKEN && *unit.inventory != found->second) ||')
brk('link: drop transitive callback effects', LINK,
    '        if (first.crossing) {',
    '        if (!BROKEN && first.crossing) {')
brk('link: ignore a converted target acquisition', LINK,
    '          !target->second.globals.outputs.empty())',
    '          (!BROKEN && !target->second.globals.outputs.empty()))')
brk('link: confuse the two target families', LINK,
    '        const auto &first = isNative ? native : pointers;',
    '        const auto &first = (isNative || BROKEN) ? native : pointers;')
brk('link: forget obligations of converted targets', LINK,
    '        if (!checked.emplace(o.family, o.place, o.exclusive).second)',
    '        if ((BROKEN && (native.seen.contains({unit, body}) || pointers.seen.contains({unit, body}))) || !checked.emplace(o.family, o.place, o.exclusive).second)')
brk('link: reuse a shared check for an exclusive loan', LINK,
    'checked.emplace(o.family, o.place, o.exclusive)',
    'checked.emplace(o.family, o.place, o.exclusive && !BROKEN)')
brk('link: reuse a check across target families', LINK,
    'checked.emplace(o.family, o.place,',
    'checked.emplace(BROKEN ? Family::NativeCallbacks : o.family, o.place,')
brk('inventory: forget an unformed native callback', GLOBALS,
    'if (seenNative != native || seenTasks != tasks)',
    'if ((!BROKEN && seenNative != native) || seenTasks != tasks)')
brk('inventory: drop a function pointer conversion', GLOBALS,
    'if (instruction.functionPointerFunctionTarget &&\n            !add("pointer",',
    'if (!BROKEN && instruction.functionPointerFunctionTarget &&\n            !add("pointer",')
brk('inventory: drop a lambda pointer conversion', GLOBALS,
    'if (instruction.functionPointerLambdaTarget &&\n            !add("pointer",',
    'if (!BROKEN && instruction.functionPointerLambdaTarget &&\n            !add("pointer",')
brk('inventory: ignore the adapter spawn instruction', GLOBALS,
    'adapter->spawnInstruction != instruction.id ||',
    '(!BROKEN && adapter->spawnInstruction != instruction.id) ||')
brk('inventory: allow swapped scoped lanes', GLOBALS,
    '(scoped && adapter->scopeArgument != index) ||',
    '(!BROKEN && scoped && adapter->scopeArgument != index) ||')
brk('inventory: use a local owner as an imported target', GLOBALS,
    'found->unit == unit ||',
    '(!BROKEN && found->unit == unit) ||')
brk('invocation: omit the final transfer of a parked argument', BODY,
    '    assign(at, parameter, argument, "an argument");',
    '    if (!BROKEN) assign(at, parameter, argument, "an argument");')
brk('invocation: observe global effects before activation', BODY,
    'output.instructionPoints.emplace(instruction.id, at);',
    'output.instructionPoints.emplace(instruction.id, BROKEN ? stagedEnd : at);')


brk('inventory: allow a partial pass to publish whole-unit judgments', LINKED,
    'if (store && !part)', 'if (store && (BROKEN || !part))')
brk('inventory: ignore a private owner mismatch', GLOBAL_RECORDS,
    'if (field() != body)', 'if (field() != body && !BROKEN)')
brk('inventory: let an invalid source slot reach the archive', GLOBAL_RECORDS,
    'return pair.first == staticRelationPosition;', 'return !BROKEN && pair.first == staticRelationPosition;')
brk('inventory: trust an old row after a second analysis', LINKED,
    'result.regionLinkJudgments.reset();', 'if (!BROKEN) result.regionLinkJudgments.reset();')


brk('callback: accept a missing invocation row', GLOBALS,
    'if (replayed != calls)', 'if (!BROKEN && replayed != calls)')
brk('callback: lose retirement on an ambient probe', GLOBALS,
    'probe.retired.emplace_back(clone, at);', 'if (!BROKEN) probe.retired.emplace_back(clone, at);')
brk('callback: forget an exclusive live loan', GLOBALS,
    'body.problem.loans[source].exclusive,', '!BROKEN && body.problem.loans[source].exclusive,')
brk('callback: ignore a live ambient origin', GLOBALS,
    'if (conflict.loan < loanStart || conflict.access < accessStart)',
    'if (BROKEN || conflict.loan < loanStart || conflict.access < accessStart)')


brk('callback: accept a delayed invocation point', GLOBALS,
    'invocation->second - preparation->second != 1 ||',
    '(!BROKEN && invocation->second - preparation->second != 1) ||')


brk('startup: overlook a target lifetime requirement', LINKED,
    '!row.determined || !row.pairs.empty() || !include(row.globals)',
    '!row.determined || (!BROKEN && !row.pairs.empty()) || !include(row.globals)')
brk('startup: lose a callback family', LINKED,
    'effects.invokesNativeCallbacks |= from.invokesNativeCallbacks;',
    'effects.invokesNativeCallbacks |= !BROKEN && from.invokesNativeCallbacks;')
brk('startup: allow a target output without acquisition proof', LINKED,
    'if (!from.known || !from.outputs.empty())',
    'if (!from.known || (!BROKEN && !from.outputs.empty()))')


brk('callbacks: erase the borrower identity', CHECKED,
    'field(unit) + field(owner->second.instance);',
    'field(unit) + (BROKEN ? std::string() : field(owner->second.instance));')
brk('callbacks: confuse two source units', CHECKED,
    'const auto prefix = field(unit) +',
    'const auto prefix = (BROKEN ? std::string() : field(unit)) +')
brk('callbacks: omit recursive propagation', CHECKED, 'return programGlobalEffects(hir, program, local, &closedCalls);', 'return BROKEN ? local : programGlobalEffects(hir, program, local, &closedCalls);')
brk('callbacks: drop conditions for an outer borrower', CHECKED,
    'row.obligations.insert(row.obligations.end(), extra->obligations.begin(),',
    'if (!BROKEN) row.obligations.insert(row.obligations.end(), extra->obligations.begin(),')

# --- a whole program knows what its calls reach
brk('closed: only the named method is called', GLOBALS, '            node.invokes = calls->overrides(*callee);', '            node.invokes = BROKEN ? std::vector<CalleeKey>{} : calls->overrides(*callee);')
brk('closed: an override has only its own name', GLOBALS, '    std::set<FunctionId> roots(function.virtualRoots.begin(),\n                               function.virtualRoots.end());', '    std::set<FunctionId> roots;\n    if (!BROKEN) roots.insert(function.virtualRoots.begin(), function.virtualRoots.end());')
brk('closed: C code calls nothing back', GLOBALS, '            node.invokes = calls->fromC();', '            node.invokes = BROKEN ? std::vector<CalleeKey>{} : calls->fromC();')
brk('closed: what a built-in operation constructs is not run', GLOBALS, '            if (instruction.constructorTarget)\n              node.invokes', '            if (!BROKEN && instruction.constructorTarget)\n              node.invokes')
brk('closed: a destroyed object may be of another class', GLOBALS, '                mirDropHasPolymorphicCleanup(*instruction.elementCleanup)) {', '                !BROKEN && mirDropHasPolymorphicCleanup(*instruction.elementCleanup)) {')
brk('closed: a replaced object may be of another class', GLOBALS, '            mirDropHasPolymorphicCleanup(*instruction.replacementCleanup)) {', '            !BROKEN && mirDropHasPolymorphicCleanup(*instruction.replacementCleanup)) {')

# --- globals
brk('a mutable global lends for ever', BODY, '        if (!declaration || declaration->mutableStorage)\n          output.problem.loans[loan].local = true;', '        if (!BROKEN && (!declaration || declaration->mutableStorage))\n          output.problem.loans[loan].local = true;')
brk('nothing runs during a suspension', GLOBALS, '  for (const Point at : body.suspensions)\n', '  for (const Point at : BROKEN ? std::vector<Point>{} : body.suspensions)\n')
brk('global: a refused borrow is not told', GLOBALS, '          } else if (!refused && !std::ranges::all_of', '          } else if (!BROKEN && !refused && !std::ranges::all_of')
brk('global: what a raw pointer leads to is always unknown', GLOBALS, '                      return step.kind == Projection::Kind::Raw;', '                      return BROKEN || step.kind == Projection::Kind::Raw;')
# A case with changed facts catches it. No program was found that needs the line.
brk('global: a pointer read on the way is not a read', GLOBALS, '        if (access.place.projections[i].kind != Projection::Kind::Raw)\n          continue;', '        if (BROKEN || access.place.projections[i].kind != Projection::Kind::Raw)\n          continue;')
brk('a global is a local variable of its initializer', BODY, '    if (body.kind != MirBodyKind::Module ||\n', '    if (BROKEN || body.kind != MirBodyKind::Module ||\n')
brk('a constant that names a callable fits one lifetime', BODY, '        Typed value = ofGlobal(resolve(*instruction.destination).typed.type);', '        Typed value = ofGlobal(resolve(*instruction.destination).typed.type);\n        if (BROKEN)\n          value.regions.assign(value.regions.size(), staticRegion);')

# --- initializers
brk('a `thread_local` keeps what its initializer borrows', BODY, '      declaredResult = ofGlobal(body.returnType);', '      if (BROKEN) return;\n      declaredResult = ofGlobal(body.returnType);')
brk('a field initializer only holds for one lifetime', BODY, '            storage.typed.regions.push_back(callerRegion());', '            storage.typed.regions.push_back(BROKEN ? staticRegion : callerRegion());')
brk('a field initializer names its own lifetimes', BODY, '      written = field->second.regions;\n      if (written.size() != layout.count)', '      if (!BROKEN) written = field->second.regions;\n      if (!BROKEN && written.size() != layout.count)')
# A case with changed facts catches it. No program was found that needs the line.
brk('an open class is used', BODY, '!(open && reason == openType)', '!(open && (BROKEN || reason == openType))')
brk('initializers are not searched for names', CHECK, 'result = writtenTypes->initializerReason(type, fields, body, judged);', 'if (!BROKEN) result = writtenTypes->initializerReason(type, fields, body, judged);')
brk('a closure in a `thread_local` needs no search', CHECK, '        result = inThreadLocal(key.second);', '        result = BROKEN ? std::nullopt : inThreadLocal(key.second);')

# --- threads and tasks
brk('a thread may outlive what its task holds', BODY, '        flow(at, region, staticRegion, "a new thread");', '        if (!BROKEN) flow(at, region, staticRegion, "a new thread");')
brk('a scope counts as a thread', BODY, 'const bool scoped = instruction.intrinsic == IntrinsicKind::ThreadScope;', 'const bool scoped = !BROKEN && instruction.intrinsic == IntrinsicKind::ThreadScope;')
brk('a task that nobody names is not noticed', BODY, 'if (called != (scoped ? values.size() : 1))', 'if (!BROKEN && called != (scoped ? values.size() : 1))')
brk('a task that holds a callable is accepted', BODY, '      return unsupported("a task that holds a callable");', '      return BROKEN ? void() : unsupported("a task that holds a callable");')
brk('the needs of a task are not asked', BODY, '    const std::vector<Region> positions =\n        applySignature(*signature, callee, at);\n    showNeeds(*signature, {});', '    const std::vector<Region> positions =\n        applySignature(*signature, BROKEN ? std::pair{MirBodyKind::Module, std::size_t{0}} : std::pair<MirBodyKind, std::size_t>(callee), at);\n    showNeeds(*signature, {});')
brk('the result of a thread is free', BODY, '      flow(at, region, staticRegion, "the result of a new thread");', '      if (!BROKEN) flow(at, region, staticRegion, "the result of a new thread");')
brk('the type of a callable asks nothing of an argument', BODY, '    for (const auto &[longer, shorter] : shape.askedOfCall)\n', '    for (const auto &[longer, shorter] :\n         BROKEN ? decltype(shape.askedOfCall){} : shape.askedOfCall)\n')
brk('a global that an object borrows has the type of the object', 'src/compiler/mir_body_lowering.cpp', '        (nativeVerification || completeSet(value.id).has_value() ||\n', '        ((nativeVerification && !BROKEN) || completeSet(value.id).has_value() ||\n')
brk('the type of a base asks nothing of an argument', TYPES, '        const Use use = passedIn.at(region);\n', '        const Use use = BROKEN && kinds[i] == SlotKind::Value ? Use{} : passedIn.at(region);\n')
brk('an argument that takes a borrow owes nothing', TYPES, '        if (use.taken)\n', '        if (use.taken && !BROKEN)\n')
brk('an argument that takes a borrow owes what one that gives it does', TYPES, '          asked.emplace_back(known->second, region);\n', '          BROKEN ? asked.emplace_back(region, known->second) : asked.emplace_back(known->second, region);\n')
brk('an override may not rely on the type of its base', OVERRIDE, '    for (const auto &[longer, shorter] : base.askedOfCall)\n', '    for (const auto &[longer, shorter] :\n         BROKEN ? decltype(base.askedOfCall){} : base.askedOfCall)\n')
brk('a callable for any lifetime asks for one', BODY, '                      "an argument");\n        callableFlows.back().need = true;', '                      "an argument");\n        callableFlows.back().need = !BROKEN;')
THREAD_RESULT = '''    relate(at, result, {result.type, {kept.begin() + 1, kept.end()}},
           "the result of a new thread");
'''
def slots(longer, shorter):
    return f'''    for (std::size_t i = 0; BROKEN && i < result.regions.size(); ++i)
      flow(at, {longer}, {shorter}, "the result of a new thread");
    if (BROKEN) {{
    }} else
''' + THREAD_RESULT
brk("the handle of a thread only goes to its result", BODY, THREAD_RESULT,
    slots("kept[i + 1]", "result.regions[i]"))
brk("a callable in the result of a thread is lost", BODY, THREAD_RESULT, '''    if (BROKEN)
      (void)types.flows(
          result, {result.type, {kept.begin() + 1, kept.end()}},
          [&](Region longer, Region shorter) {
            flow(at, longer, shorter, "the result of a new thread");
          },
          [](Region, Region, SlotKind) {});
    else
''' + THREAD_RESULT)
brk('the result of a thread is not kept', BODY, '    relate(at, result, {result.type, {kept.begin() + 1, kept.end()}},', '    if (!BROKEN) relate(at, result, {result.type, {kept.begin() + 1, kept.end()}},')
brk('the result of a thread only gives', BODY, 'relate(at, result, {result.type, {kept.begin() + 1, kept.end()}},', 'BROKEN ? [&] { for (std::size_t i = 0; i < result.regions.size(); ++i) flow(at, result.regions[i], kept[i + 1], "the result of a new thread"); }() : relate(at, result, {result.type, {kept.begin() + 1, kept.end()}},')
MOVE = '      relate(at, renamed(from, regions), renamed(to, regions), "an operation");\n'
def covariant(longer, shorter):
    return f'''      if (BROKEN) {{
        const Typed one = renamed(from, regions), other = renamed(to, regions);
        for (std::size_t i = 0; i < one.regions.size(); ++i)
          flow(at, {longer}.regions[i], {shorter}.regions[i], "an operation");
      }} else
''' + MOVE
brk("a result does not show the type argument that it names", BODY, "!shown.contains(region) && !inResult(region)", "!shown.contains(region) && (BROKEN || !inResult(region))")
brk("any result shows every type argument", BODY, """             std::ranges::find(signature.result->regions, region) !=
                 signature.result->regions.end();""", """             (BROKEN || std::ranges::find(signature.result->regions, region) !=
                            signature.result->regions.end());""")
brk("a result shows what a callable takes", BODY, "             !isCallable(positions[region - 1]) &&", "             (BROKEN || !isCallable(positions[region - 1])) &&")
brk("a callable with a lifetime has a type identity", "src/compiler/semantic_ownership_analysis.cpp", "      if (!captured && mayNameLifetime(type, visiting, walk))", "      if (!BROKEN)\n      if (!captured && mayNameLifetime(type, visiting, walk))")
brk("a captured callable counts for the type identity", "src/compiler/semantic_ownership_analysis.cpp", "      if (!captured && mayNameLifetime(type, visiting, walk))", "      if ((BROKEN || !captured) && mayNameLifetime(type, visiting, walk))")
brk("the instance of a captured closure is taken for a capture", "src/compiler/semantic_ownership_analysis.cpp", "      const bool outer = std::exchange(captured, false);", "      const bool outer = BROKEN ? captured : std::exchange(captured, false);",
    unnoticed="a second safeguard. A function cannot return a closure, so one of another instance comes in through a type parameter, and the identity already asks for that one")
brk("the text of a type argument does not show its callables", BODY, "        shown.insert(slots[slot]);", "        if (!BROKEN)\n          shown.insert(slots[slot]);")
brk("the callables of a type argument are not those of the body", BODY, "      equate(at, made, own);\n", "      if (!BROKEN)\n        equate(at, made, own);\n")
brk("the release of a shared owner asks what the class of its content says", BODY, "        if (ended == i && !named && !isCallable(region))", "        if (!BROKEN && ended == i && !named && !isCallable(region))")
brk("no call is asked for an ordinary lifetime of a type argument", BODY, "        made.push_back(region);\n        own.push_back(type->regions[slot]);", "        if (BROKEN && !named && !isCallable(region))\n          continue;\n        made.push_back(region);\n        own.push_back(type->regions[slot]);")
brk("a type argument before a pack does not show its callables", BODY, "         !signature.arguments[i].pack;\n", "         !signature.arguments[i].pack &&\n         !(BROKEN && signature.arguments.back().pack);\n")
brk("an allocated place has nothing to do with its object", BODY, "          if (place->hirValue == instruction.hirValue) {", "          if (!BROKEN && place->hirValue == instruction.hirValue) {")
brk("the callable in a type parameter is not asked what it says", TYPES, "  return one && one == said(second) &&", "  return one && (BROKEN || one == said(second)) &&")
brk("the callable in a type parameter binds any number of lifetimes", TYPES, "         first.binder.printable().regions.size() ==\n             second", "         (BROKEN ? second : first).binder.printable().regions.size() ==\n             second")
brk("the callable in a type parameter relates a lifetime that it does not bind", TYPES, "      if (!longer || place(*longer) == std::ssize(regions) ||\n", "      if (BROKEN ? !longer : !longer || place(*longer) == std::ssize(regions) ||\n",
    unnoticed="a second safeguard. The plain type never relates a lifetime that it does not bind, so the two differ without this line too")
brk("a lifetime that a body does not know is static", TYPES, "          region += lostRegions;\n", "          region += lostRegions;\n        if (BROKEN && isLost(region))\n          region = staticRegion;\n")
brk("two lifetimes that a body does not know are the same", TYPES, "          region += lostRegions;\n", "          region += lostRegions;\n        if (BROKEN && isLost(region))\n          region = lostRegions + 1;\n")
brk("a lifetime that the call of a closure binds is one that the body does not know", TYPES, "          region = boundRegion;\n        else\n          region +=", "          region = BROKEN ? region + lostRegions : boundRegion;\n        else\n          region +=")
brk("a lifetime that a body does not know becomes a slot", TYPES, "          if (isLost(region))\n", "          if (!BROKEN && isLost(region))\n")
brk("a signature with a lifetime that the body does not know is proven", TYPES, "            if (isLost(own.regions[i]))\n", "            if (!BROKEN && isLost(own.regions[i]))\n")
brk("a function pointer's type binds fewer lifetimes", TYPES, "      if (holds(type, boundRegion) &&\n", "      if (!BROKEN && holds(type, boundRegion) &&\n")
brk("the callable in a type parameter is compared by its numbers", TYPES, "          (onlyBound(type) ?", "          (!BROKEN && onlyBound(type) ?")
brk("a computed type argument shows its callables", SCHEMES, "              if (forgets(argument))", "              if (!BROKEN && forgets(argument))")
brk("an empty value shows a callable", BODY, "      if (!flow.shown || !isUndecided(flow.from) || shown[flow.from])", "      if (BROKEN || !flow.shown || !isUndecided(flow.from) ||\n          shown[flow.from])")
brk("static ends within the body", BODY, "    add(staticRegion);\n", "    if (!BROKEN)\n      add(staticRegion);\n")
brk("a lifetime of the signature ends within the body", BODY, "      if (region != staticRegion && regions[region].universal)\n        add(region);", "      if (!BROKEN && region != staticRegion && regions[region].universal)\n        add(region);")
brk("what outlives a lasting lifetime ends within the body", BODY, "      relate(flow.longer, flow.shorter);", "      if (!BROKEN)\n        relate(flow.longer, flow.shorter);")
brk("what a callable gives ends within the body", BODY, "      relate(flow.from, flow.to);", "      if (!BROKEN)\n        relate(flow.from, flow.to);")
brk("what a callable takes ends within the body", BODY, "      if (flow.kind != SlotKind::Value)\n        relate(flow.to, flow.from);", "      if (!BROKEN && flow.kind != SlotKind::Value)\n        relate(flow.to, flow.from);")
brk("a body without type parameters has to show its callables", BODY, "    if (output.signature && address.kind", "    if (!BROKEN && output.signature && address.kind")
brk("a closure shows all type parameters that its body names", BODY, "address.kind != MirBodyKind::Lambda &&\n        std::ranges::none_of(", "(BROKEN || address.kind != MirBodyKind::Lambda) &&\n        std::ranges::none_of(")
brk("an intrinsic's requirement needs a callable that shows", BODY, "        if (region(longer) != region(shorter) && callee.second != 0)", "        if (region(longer) != region(shorter) && (BROKEN || callee.second != 0))")
brk("a need of a callee says nothing about its callables", BODY, "            callableFlows.back().shown = other == staticRegion;", "            callableFlows.back().shown = !BROKEN && other == staticRegion;")
brk("what an object needs says nothing about its callables", BODY, ".shown = shorter == staticRegion});", ".shown = !BROKEN && shorter == staticRegion});")
brk("a lifetime of the body has the number of one that a signature bound", TYPES, "    for (SchemeRegion &region : bound.regions)\n      away(region);", "    for (SchemeRegion &region : bound.regions)\n      if (!BROKEN)\n        away(region);")
brk("an owning callable lets its signature change in one direction", TYPES,
    "? kind : withoutDirection(kind));", "|| BROKEN ? kind : withoutDirection(kind));")
brk("a class that uses a result otherwise lets it change", TYPES,
    "const bool given = !givesOnly(", "const bool given = !BROKEN && !givesOnly(")
brk("an interface lets its signature change in one direction", TYPES,
    "        const bool all = this->open(type) ||", "        const bool all = (!BROKEN && this->open(type)) ||")
# A choice, as for `dyn Fn` in Rust. No unsafe program is known without it.
brk("a callable that forgets its target lets its signature change", TYPES,
    "    return member.erased != pattern.erased;", "    return !BROKEN && member.erased != pattern.erased;")
brk("the direction does not turn at a parameter", TYPES,
    "inner.variance[slot], i != 0);", "inner.variance[slot], i != 0 && !BROKEN);")
brk("the direction of a nested callable does not turn", TYPES,
    "  if (taken ? shorter : longer)\n", "  if (BROKEN && !value)\n    taken = false;\n  if (taken ? shorter : longer)\n")
brk("a result has the direction of a parameter", TYPES,
    "  const bool value = kind == SlotKind::Value;\n", "  const bool value = kind == SlotKind::Value;\n  taken = taken || BROKEN;\n")
brk("a nested callable for any lifetime becomes one for one", HEADER,
    "  return kind == SlotKind::FixedCallable ||\n         kind == SlotKind::FixedCovariantCallable ||",
    "  return kind == SlotKind::FixedCallable ||\n         (!BROKEN && kind == SlotKind::FixedCovariantCallable) ||")
brk("an owning callable for any nested lifetime becomes one for one", HEADER,
    "                     ? outer.whole[i]", "                     ? (BROKEN ? SlotKind::Callable : outer.whole[i])")
brk("a class hides the lifetimes of its fields from the type identity", "src/compiler/semantic_ownership_analysis.cpp", "            part(substituteType(member->second.symbol.type, substitution)))", "            (!BROKEN && part(substituteType(member->second.symbol.type, substitution))))")
brk("what an owner stores or hands out is not kept", BODY, MOVE, '      if (BROKEN) {\n      } else\n' + MOVE)
brk("what an owner stores or hands out only gives", BODY, MOVE, covariant("one", "other"))
brk("what an owner stores or hands out only takes", BODY, MOVE, covariant("other", "one"))
brk("a callable that an owner stores or hands out is lost", BODY, MOVE, '''      if (BROKEN)
        (void)types.flows(
            renamed(from, regions), renamed(to, regions),
            [&](Region longer, Region shorter) {
              flow(at, longer, shorter, "an operation");
            },
            [](Region, Region, SlotKind) {});
      else
''' + MOVE)
brk("a hidden object only gives", TYPES,
    "if (variance[i] != RegionVariance::Covariant)\n          shape.relations",
    "if (!BROKEN && variance[i] != RegionVariance::Covariant)\n          shape.relations")
brk('a thread\'s function is judged before it', CHECK, '        if (task.sourceBody == address) {', '        if (!BROKEN && task.sourceBody == address) {')
brk('async: a task\'s body returns the task', BODY, '        declaredResult = types.argument(declaredResult, 0);', '        if (!BROKEN) declaredResult = types.argument(declaredResult, 0);')
brk('async: a finished task is not empty', BODY, '    if (taken->contains(current))\n      return true;', '    if (!BROKEN && taken->contains(current))\n      return true;')
# A case with changed facts catches it. No program was found that needs the line.
brk('async: every move of a task empties it', BODY, 'MirPlaceRootKind::Binding && explicitMove &&', 'MirPlaceRootKind::Binding && (BROKEN || explicitMove) &&')
# A case with changed facts catches it. No program was found that needs the line.
brk('async: every move empties its variable', BODY, '        types.isTask(source->type))', '        (BROKEN || types.isTask(source->type)))')
brk('async: a callable\'s task is one for all calls', TYPES, '    if (callable || (dispatched && isParameter(scheme.result->erased))) {', '    if (!BROKEN && (callable || (dispatched && isParameter(scheme.result->erased)))) {')
brk('async: a new task holds nothing', TYPES, '            bounds.emplace_back(input.regions[i], made);', '            if (!BROKEN) bounds.emplace_back(input.regions[i], made);')
brk('async: the resumed form is judged', BODY, '    if (body.asyncResume)\n', '    if (!BROKEN && body.asyncResume)\n')

# --- callables for any lifetime
brk('undecided: what is stored in one place is not shared', BODY, '          !shared.contains(groupOf(region)))', '          (BROKEN || !shared.contains(groupOf(region))))')
brk('undecided: a borrow is not in use', BODY, '    for (const auto &loan : output.problem.loans)\n      use(loan.region);', '    if (!BROKEN) for (const auto &loan : output.problem.loans)\n      use(loan.region);')
brk('undecided: what a callee needs is not in use', BODY, '    for (const Region region : needed)\n      use(region);', '    if (!BROKEN) for (const Region region : needed)\n      use(region);')
brk('undecided: `static` is not in use', BODY, '    for (const Region region : staticInto)\n      use(region);', '    if (!BROKEN) for (const Region region : staticInto)\n      use(region);')
brk('undecided: related lifetimes are apart', BODY, '        group[groupOf(region)] = groupOf(other);\n', '        if (!BROKEN) group[groupOf(region)] = groupOf(other);\n')
brk('undecided: a stored lifetime is the parameter\'s own borrow', BODY, '    return places != 0 && places == borrows;', '    return BROKEN || (places != 0 && places == borrows);')
brk('generic closures: any two have the same captures', TYPES, '  return first && second && first->captureSymbols == second->captureSymbols &&', '  if (BROKEN) return true;\n  return first && second && first->captureSymbols == second->captureSymbols &&')
brk('a callable\'s shared lifetime is split in a type that must keep it', TYPES, '                    shortens(parameter.erased))))', '                    (BROKEN || shortens(parameter.erased)))))')
brk('a callable\'s shared lifetime is always split', TYPES, 'if (sharing.size() < 2 || sharing.size() != all ||', 'if (sharing.size() < 2 || (!BROKEN && sharing.size() != all) ||')
brk('a split lifetime is not in the result', TYPES, '              bounds.insert(number(longer) + ":" + number(region));', '              if (!BROKEN) bounds.insert(number(longer) + ":" + number(region));')
brk('a defaulted object lives for ever', BODY, '  Typed unborrowed(const SemanticType &type) {\n', '  Typed unborrowed(const SemanticType &type) {\n    if (BROKEN) return constant(type);\n')
brk('a defaulted object is free of a callable', BODY, '      if (region == staticRegion)\n        region = temporaryRegion();\n    return made;', '      if (BROKEN || region == staticRegion)\n        region = temporaryRegion();\n    return made;')

# --- loops
brk('the end of a loop keeps nothing', BODY, '        access(at, place, AccessKind::Exclusive, "a loop over the range",\n               index);', '        if (!BROKEN) access(at, place, AccessKind::Exclusive, "a loop over the range",\n               index);')
brk('an end marker with fields stores nothing', BODY, '           found->fields.empty() && found->bases.empty();', '           (BROKEN || found->fields.empty()) && found->bases.empty();')
brk('an end marker with a base stores nothing', BODY, ' && found->bases.empty();', ' && (BROKEN || found->bases.empty());')

# --- restored objects
brk('restored: a wrapped operation is not found', BODY, '        if (restores(instruction.intrinsic)) {', '        if (!BROKEN && restores(instruction.intrinsic)) {')
brk('restored: one that a loop repeats is one object', BODY, '    if (repeats(current)) {', '    if (!BROKEN && repeats(current)) {')
brk('restored: any lifetime can be stored', BODY, '    checkRestored();\n', '    if (!BROKEN) checkRestored();\n')
brk('restored: a read-only object cannot be replaced', BODY, '                   return variance != RegionVariance::Covariant;\n                 });\n  }\n\n  // The operation', '                   return !BROKEN && variance != RegionVariance::Covariant;\n                 });\n  }\n\n  // The operation')

# --- overrides ask through the method they override
brk('override: a call does not ask for the override\'s needs', CHECK, '          if (const auto bases = dispatchNeeds(', '          if (const auto bases = BROKEN ? std::nullopt : dispatchNeeds(')
brk('override: a bound slot may differ', OVERRIDE, '        if (position != seen[i])\n          return fail(', '        if (!BROKEN && position != seen[i])\n          return fail(')
brk('override: the object itself may be bound', OVERRIDE, '            shape.receiver->regions.front() == boundRegion)))', '            (!BROKEN && shape.receiver->regions.front() == boundRegion))))')
# A case with changed facts catches it. No program was found that needs the line.
brk('override: every relation can be asked for', OVERRIDE, '                                   : base.inferableOutlives(first, second));', '                                   : BROKEN || base.inferableOutlives(first, second));')
# A case with changed facts catches it. No program was found that needs the line.
brk('override: `static` can always be asked for', OVERRIDE, '                                   ? base.inferableStatic(first)', '                                   ? BROKEN || base.inferableStatic(first)')

# --- types that name no value
brk('a class that borrows only describes types', TYPES, '    if (type.erased.kind == Kind::Class && type.erased.classId != 0 &&\n        schemes', '    if (BROKEN && type.erased.kind == Kind::Class && !type.erased.arguments.empty())\n      return;\n    if (type.erased.kind == Kind::Class && type.erased.classId != 0 &&\n        schemes',
    'the layout refuses such an argument first. Without both, region_made_up_signature_of_an_open_type fails. A pair with onlyNames() would show nothing, for that forgives the open type with or without this break')
brk('every open type is allowed in a description', TYPES, 'if (scheme->describesType && isOpenType(type.arguments[i]))', 'if (scheme->describesType && (BROKEN || isOpenType(type.arguments[i])))')
brk('a projection is an open type', TYPES, '             !part.isAssociatedTypeProjection() && part.arguments.empty();', '             (BROKEN || !part.isAssociatedTypeProjection()) && part.arguments.empty();')

# --- names in a body
brk('written: a default argument has the names of its call', WRITTEN, 'std::exchange(scope, *written);', 'BROKEN ? scope : std::exchange(scope, *written);')
brk('written: the default of a field has the names of the body that runs it', WRITTEN,
    'return field == fieldDefaults.end() || field->second.owner == running.owner', 'return BROKEN || field == fieldDefaults.end() || field->second.owner == running.owner')
brk('written: a selected branch is left out', WRITTEN, '              !selected.contains(branch.get()))', '              (BROKEN || !selected.contains(branch.get())))')
brk('written: a value hides a type everywhere', WRITTEN, '            !values.contains(name->name().lexeme) &&', '            !BROKEN && !values.contains(name->name().lexeme) &&')
brk('written: a called type is a field', WRITTEN, '             value.info.category == ValueCategory::Place;', '             (BROKEN || value.info.category == ValueCategory::Place);')
brk('written: a case names a type without a search', WRITTEN, '          if (path->ownerType())\n            addType(*path->ownerType(), found.judged);\n          for', '          if (!BROKEN && path->ownerType())\n            addType(*path->ownerType(), found.judged);\n          for')
brk('written: a case names an alias without a search', WRITTEN, '          for (const Token &segment : path->name().segments)\n            found.judged.insert(&segment);\n          found', '          for (const Token &segment : path->name().segments)\n            if (!BROKEN) found.judged.insert(&segment);\n          found')

# --- text that a function gives back
SCHEMES = 'src/compiler/semantic_region_schemes.cpp'
brk('a borrow that waits across a block is lost', BODY, '        waiting.insert(before->second);', '        if (!BROKEN) waiting.insert(before->second);')

brk('an escape does not say where the owner is declared', CHECK,
    '        error.ownerPlace = declared(storage.binding);\n', '        if (!BROKEN) error.ownerPlace = declared(storage.binding);\n')
brk('the owner of a block is said to end with the function', CHECK,
    '            source && endsWithFunction(*source, storage.binding);\n', '            BROKEN || (source && endsWithFunction(*source, storage.binding));\n')
# This changes only the text. Nothing but region_check_diagnostics.cpp reads the owner.
brk('a reference is named as the owner of what it borrows', CHECK,
    '      if (std::ranges::none_of(steps, throughReference) &&\n          !named(', '      if ((BROKEN || std::ranges::none_of(steps, throughReference)) &&\n          !named(')


def broken_sources():
    texts = {}
    for number, (name, path, anchor, replacement) in enumerate(breaks, 1):
        path = path.replace(".cpp|h", ".h")
        shared.apply(texts, number, name, path, anchor, replacement)
    # The copies include each other's headers and never the originals, so each
    # header of the checker is copied, and each source that includes one.
    for path in sorted((ROOT / "src/compiler/regions").iterdir()):
        name = str(path.relative_to(ROOT))
        texts.setdefault(name, path.read_text())
    return {path: GUARDED + text for path, text in texts.items()}

# --- destructors behind an owner of a base class, and borrows in a circle
brk('a cleanup of an unknown class runs nothing', GLOBALS,
    '    if (step.polymorphicCleanup && step.uniquePointeeClass)\n      result.open',
    '    if (!BROKEN && step.polymorphicCleanup && step.uniquePointeeClass)\n      result.open')
brk('a derived class is not looked for', GLOBALS,
    '      derived[id].push_back(type.id);\n',
    '      if (!BROKEN || id == type.id)\n        derived[id].push_back(type.id);\n')
brk('a class without a known cleanup runs nothing', GLOBALS,
    '    if (!add(entry->second))\n      return std::nullopt;',
    '    if (!add(entry->second) && !BROKEN)\n      return std::nullopt;')
brk('the owners inside of a derived class are overlooked', GLOBALS,
    '          if (seen.insert(one).second)\n            pending.push_back(one);',
    '          if (seen.insert(one).second && (!BROKEN || cleanups.empty()))\n            pending.push_back(one);')
brk('an owner of a base class runs no destructor', GLOBALS,
    '          node.invokes.insert(node.invokes.end(), run->begin(), run->end());',
    '          node.invokes.insert(node.invokes.end(), run->begin(), BROKEN ? run->begin() : run->end());')
brk('borrows in a circle lead nowhere', GLOBALS,
    '      return wholeGlobals(index);', '      return BROKEN ? std::vector<Origin>{} : wholeGlobals(index);')
brk('a circle without a way in is known', GLOBALS,
    '    if (!grounded)\n', '    if (!grounded && !BROKEN)\n')
brk('a circle names a part of the global only', GLOBALS,
    '      origin.place.projections.clear();\n      origin.widened = true;\n',
    '      if (!BROKEN)\n        origin.place.projections.clear();\n      origin.widened = !BROKEN;\n')
brk('a pointer calls only what has another type', GLOBALS,
    '    if (type == own)\n', '    if ((type == own) != BROKEN)\n')
brk('a pointer type that nobody made calls nothing', GLOBALS,
    '  if (result.empty())\n    for (const auto &[type, callee] : addressed)',
    '  if (result.empty() && !BROKEN)\n    for (const auto &[type, callee] : addressed)')
# For this one and the five below the cases overlook GTI-S2054, which refuses each such program first.
brk('a function pointer can come from nowhere', GLOBALS,
    '          if (pointerFromNowhere(one, program)) {', '          if (!BROKEN && pointerFromNowhere(one, program)) {')
brk('what a foreign function gives counts only as the pointer itself', GLOBALS,
    '    return holdsFunctionPointer(call.info.type, program, seen);', '    return BROKEN ? isFunctionPointer(call.info.type, program) : holdsFunctionPointer(call.info.type, program, seen);')
brk('a function pointer behind a type argument is not found', GLOBALS,
    '  if (isFunctionPointer(type, program) ||\n      std::ranges::any_of(type.arguments, inside))',
    '  if (isFunctionPointer(type, program) ||\n      (!BROKEN && std::ranges::any_of(type.arguments, inside)))')
brk('a function pointer in a payload is not found', GLOBALS,
    'return std::ranges::any_of(variant.payloadTypes, inside);', 'return !BROKEN && std::ranges::any_of(variant.payloadTypes, inside);')
brk('a function pointer in a field is not found', GLOBALS,
    'return inside(field.type);', 'return !BROKEN && inside(field.type);')
brk('a function pointer in a base is not found', GLOBALS,
    'return !one || inside(one->type);', 'return !BROKEN && (!one || inside(one->type));')
brk('a pointer that destroys an object runs nothing', GLOBALS,
    '      if (auto run = destructors(*recipe))\n        return *run;',
    '      if (auto run = destructors(*recipe))\n        return BROKEN ? std::vector<CalleeKey>{} : *run;')
brk('C does not call what a call gives it', GLOBALS,
    '  if (type.kind == SemanticType::NativeFunction)\n    return true;',
    '  if (type.kind == SemanticType::NativeFunction)\n    return !BROKEN;')
brk('a record that C gets holds no function', GLOBALS,
    '      return holdsNativeFunction(field.type, program, seen);',
    '      return !BROKEN && holdsNativeFunction(field.type, program, seen);')
brk('no C function keeps a callback', GLOBALS,
    '  return unit == units.end() || unit->role == SourceUnitRole::Application;',
    '  return !BROKEN && (unit == units.end() || unit->role == SourceUnitRole::Application);')
brk('safe code answers for the callbacks that C kept', GLOBALS,
    '  if (unsafe)\n    return false;', '  if (unsafe || BROKEN)\n    return false;')
brk('an `unsafe` block says nothing about a C call without pointers', GLOBALS,
    'instruction.vouchedForeignCall ||', '(!BROKEN && instruction.vouchedForeignCall) ||')

brk('what a macro writes in an initializer is not searched', WRITTEN,
    '      if (macrosToo && value.kind', '      if (!BROKEN && macrosToo && value.kind')
brk('the declarations beside an initializer belong to it', WRITTEN,
    '      return run.statements.contains(statement.id);', '      return BROKEN || run.statements.contains(statement.id);')
brk('the macros of a field are searched beside the constructor', WRITTEN,
    '  search.visitInitializers(body, !fields);', '  search.visitInitializers(body, BROKEN || !fields);')
brk('a member in a constant condition is noted', WRITTEN,
    '      if (!constant.contains(name))', '      if (BROKEN || !constant.contains(name))')
brk('only the condition of an `if constexpr` is constant', WRITTEN,
    '      if (const auto *assertion = stmtAs<StaticAssertDecl>(original))', '      if (const auto *assertion = BROKEN ? nullptr : stmtAs<StaticAssertDecl>(original))')
# A case with changed facts catches it. No program was found that needs the line.
brk('the condition of every `if` is constant', WRITTEN,
    '          branches && branches->isConstexpr())\n        addConstant', '          branches && (BROKEN || branches->isConstexpr()))\n        addConstant')
# A case with changed facts catches it. No program was found that needs the line.
brk('a closure in a constant condition is a part of it', WRITTEN,
    '      if (exprAs<Lambda>(&expression))\n        return', '      if (!BROKEN && exprAs<Lambda>(&expression))\n        return')
brk('nothing describes what the initializer of a global writes', CHECK,
    '    if (key.first == MirBodyKind::Module)\n      return', '    if (!BROKEN && key.first == MirBodyKind::Module)\n      return')
brk('nothing describes what the initializer of a `thread_local` writes', CHECK,
    '      owner = {Owner::Variable, key.second};', '      if (!BROKEN) owner = {Owner::Variable, key.second};')
brk('the initializer of a `thread_local` runs in its function, too', WRITTEN,
    '    return ownValues.contains(value.id) && !run.contains(value.source);', '    return !BROKEN && ownValues.contains(value.id) && !run.contains(value.source);')
brk('what a function runs itself is left to the initializer that runs it, too', WRITTEN,
    '      if (!part.values.contains(value.id))\n', '      if (!BROKEN && !part.values.contains(value.id))\n')
brk('a function has to judge the closures of its `thread_local` variables', CHECK,
    '      for (const HirThreadLocalStorage &storage : hir.threadLocalStorage())\n        addJudged(', '      for (const HirThreadLocalStorage &storage : hir.threadLocalStorage())\n        if (!BROKEN) addJudged(')
brk('a default argument has the names of its call', WRITTEN,
    '        called ? place->second : owner, *value.source, fresh);', '        !BROKEN && called ? place->second : owner, *value.source, fresh);')
# A case with changed facts catches it. No program was found that needs the line.
brk('a variable in a default argument has the names of the call', WRITTEN,
    'schemes.writtenLocalType(called ? place->second : owner,', 'schemes.writtenLocalType(!BROKEN && called ? place->second : owner,')
brk('a default argument that runs another one has the names for both', WRITTEN,
    '      order, {}, [&](std::size_t i) { return parts[i].values.size(); });', '      order, {}, [&](std::size_t i) { return BROKEN ? ~parts[i].values.size() : parts[i].values.size(); });')
brk('the default argument of a base has the names of the derived class', WRITTEN,
    '        if (initializer.constructorTarget)', '        if (!BROKEN && initializer.constructorTarget)')
brk('the default argument of an element has the names around the braces', WRITTEN,
    '          elements.contains(value.id) ? value.operands\n', '          !BROKEN && elements.contains(value.id) ? value.operands\n')
brk('what a call gives to a constructor counts as its default arguments', WRITTEN,
    '                                      : value.defaultArguments);', '                                      : BROKEN ? value.operands : value.defaultArguments);')
brk('a default argument can name the lifetimes of its function', WRITTEN,
    '  return region != staticSchemeRegion && region < firstUnwritten;', '  return !BROKEN && region != staticSchemeRegion && region < firstUnwritten;')
brk('what two initializers leave open is one lifetime', CHECK,
    '                     hir, schemes, nullptr, &next);', '                     hir, schemes, nullptr, BROKEN ? nullptr : &next);')
brk('an initializer that is not known as a whole is described in part', CHECK,
    '      if (!parts[i].complete)', '      if (!BROKEN && !parts[i].complete)')
brk('a static field has the lifetimes of its class', SCHEMES,
    '    if (owner != 0 && variable == nullptr)', '    if (owner != 0 && (BROKEN || variable == nullptr))')
brk('a `thread_local` in a function has the place of a global', SCHEMES,
    '        step.kind == ProgramStorageKind::FunctionLocal) {', '        !BROKEN && step.kind == ProgramStorageKind::FunctionLocal) {')
brk('the names of a global are those outside of every namespace', SCHEMES,
    '                    : variable != nullptr ? namespaceOf(*variable)', '                    : variable != nullptr ? (BROKEN ? std::vector<std::string>{} : namespaceOf(*variable))')
brk('the place of a closure in a global is unknown', SCHEMES,
    '      (lambda == nullptr || !lambda->place))', '      (BROKEN || lambda == nullptr || !lambda->place))')
brk('the names in the types of such a closure are those outside of every namespace', SCHEMES,
    '                    : lambda.place       ? lambda.place->namespaceScope', '                    : !BROKEN && lambda.place ? lambda.place->namespaceScope')
brk('every type of a local is the type of a number', WRITTEN,
    '        if (isPassiveScalarValueType(binding.info.type))', '        if (BROKEN || isPassiveScalarValueType(binding.info.type))')
brk('a call through a callable never ties it to what the call is given', BODY,
    '      if (one.chosen && decided(one.from) == boundRegion)\n', '      if (one.chosen && (BROKEN || decided(one.from) == boundRegion))\n')
brk('a call through a callable gives it what the call is given', BODY,
    '    for (const std::size_t slot : signature.chosenSlots) {\n', '    for (const std::size_t slot : signature.chosenSlots) {\n      if (BROKEN)\n        break;\n')
brk('a call through a pointer to a C function takes its text for good', BODY,
    '        callNative(instruction, values, at);', '        BROKEN ? (void)0 : callNative(instruction, values, at);')
brk('a C function gives back what nothing lends', BODY,
    '      flow(at, region(longer), region(shorter), "what the signature says");', '      if (!BROKEN) flow(at, region(longer), region(shorter), "what the signature says");')
brk('nobody answers for what a virtual method asks of its object', BODY,
    '          for (const std::size_t slot : needs.any)\n', '          for (const std::size_t slot : BROKEN ? std::set<std::size_t>{} : needs.any)\n')
brk('a virtual method that asks something of its object says nothing', CHECK,
    '      else\n        complete = false;\n    }\n    if (!complete)\n', '      else\n        complete = BROKEN;\n    }\n    if (!complete)\n')
brk('what a virtual method relates in its object is asked of nobody', CHECK,
    '        needs.outlives.emplace(*longer, *shorter);\n', '        BROKEN ? (void)0 : (void)needs.outlives.emplace(*longer, *shorter);\n')
brk('an erased object can have a callable that cannot take any lifetime', BODY,
    '      eraseCallables(values, at);\n', '      BROKEN ? (void)0 : eraseCallables(values, at);\n')
brk('nobody asks what a destructor needs of its object', CHECK,
    '    if (!dispatched(key) && key.first != MirBodyKind::Destructor)\n', '    if (!dispatched(key) && (BROKEN || key.first != MirBodyKind::Destructor))\n')
brk('the callables of a restored object take one lifetime', BODY,
    '        joinCallables(at, boundRegion, result.regions[outer + i],\n', '        joinCallables(at, BROKEN ? temporaryRegion() : boundRegion, result.regions[outer + i],\n')
# --- the results of callables
brk('the type of an object ties a result to the arguments', SCHEMES,
    '    const bool open = frame.openResults &&', '    const bool open = !BROKEN && frame.openResults &&')
brk('the type of an instance has a `static` result', SCHEMES,
    '  return regionSchemeBuilder().freshType(type, fresh, true);', '  return regionSchemeBuilder().freshType(type, fresh, !BROKEN);')
brk('a reference that a callable returns borrows from nothing', SCHEMES,
    '                      type.arguments.front().kind != SemanticType::Reference;',
    '                      (BROKEN || type.arguments.front().kind != SemanticType::Reference);')
brk('a C function gets a result that borrows from nothing', BODY,
    '        types.writtenCallable(nativeSignature(*instruction.nativeCalleeType));',
    '        BROKEN ? types.callable(nativeSignature(*instruction.nativeCalleeType)) : types.writtenCallable(nativeSignature(*instruction.nativeCalleeType));')
brk('a C callback has to serve a result that borrows from nothing', BODY,
    '            nativeSignature(instruction.info.type), at, true);',
    '            nativeSignature(instruction.info.type), at, !BROKEN);')

# --- what an object needs, wherever its type is named
brk('an object can get anything before it is seen as its base', BODY,
    '          // From here on, its virtual methods can run.\n          meetCreationNeeds(object, at);\n',
    '          if (!BROKEN) meetCreationNeeds(object, at);\n')
brk('an object can have got anything when it ends', BODY,
    '    meetCreationNeeds(place.typed, at);\n', '    if (!BROKEN) meetCreationNeeds(place.typed, at);\n')
brk('a call does not prove what its callee counts on', BODY,
    '      meetCreationNeeds(renamed(value, positions), at);\n', '      if (!BROKEN) meetCreationNeeds(renamed(value, positions), at);\n')
brk('a body does not count on the callables that its types need', BODY,
    '    for (const Region number : any)\n      regions[number - 1] = boundRegion;\n', '    for (const Region number : any)\n      if (!BROKEN) regions[number - 1] = boundRegion;\n')
brk('a body does not count on the lifetimes that its types need', BODY,
    '      if (!any.contains(longer) && !any.contains(shorter))\n', '      if (!BROKEN && !any.contains(longer) && !any.contains(shorter))\n')
brk('a need of an object fixes its callables', BODY, '        else if (!one.need)\n', '        else if (!one.need || BROKEN)\n')
brk('the members of an object are no objects', TYPES,
    '    findNamed(child, search);\n', '    if (!BROKEN) findNamed(child, search);\n')
brk('a reference leads to no object', TYPES,
    '  // A type without lifetimes can have a member with one, such as `static`.\n', '  if (BROKEN && value.type.kind == Kind::Reference)\n    return;\n')
brk('an object whose type names no lifetime needs nothing', BODY,
    '    for (const TypeTable::NamedObject &object :\n', '    if (BROKEN && value.regions.empty())\n      return;\n    for (const TypeTable::NamedObject &object :\n')

# --- what a task made by a function that is not async holds
brk('a relayed task holds every input', 'src/compiler/semantic_region_schemes.cpp',
    'function.taskInputs ? &*function.taskInputs : nullptr', 'function.taskInputs && !BROKEN ? &*function.taskInputs : nullptr')

# --- callables that an object hides, and those that a virtual method finds
brk('a callable that a base hides may end before the base', BODY,
    '      joinCallables(at, region, hidden, SlotKind::Value, what);\n', '      { if (!BROKEN) joinCallables(at, region, hidden, SlotKind::Value, what); }\n')
brk('every body is also for callables of any lifetime', CHECK,
    '    if (any == had)\n      return false;\n', '    if (BROKEN && had)\n      return false;\n    if (BROKEN && signature != signatures.end() && signature->second && signature->second->passesCallables)\n      any = true;\n    if (any == had)\n      return false;\n')
brk('a need that is new for such callables is no reason', CHECK,
    '                  // Callers provide this one already.\n', '                  if (BROKEN)\n                    return true;\n',
    unnoticed='what follows from two needs is asked as well. Without both, region_made_up_need_that_follows_from_two fails')
brk('a call may mix callables of one and of any lifetime', BODY,
    '          for (const Region region : group.needed)\n', '          if (!BROKEN) for (const Region region : group.needed)\n')
brk('a virtual method may give out a callable of its object as one for any lifetime', BODY,
    '        (signature.result && bound(*signature.result)))\n', '        (!BROKEN && signature.result && bound(*signature.result)))\n')
brk('a virtual method may write a callable of its object as one for any lifetime', BODY,
    '        std::ranges::any_of(signature.parameters, bound) ||\n', '        (!BROKEN && std::ranges::any_of(signature.parameters, bound)) ||\n')
brk('a direct call does not ask what the virtual method needs of its object', BODY,
    '    meetCreationNeeds(receiver, at);\n', '    if (!BROKEN) meetCreationNeeds(receiver, at);\n')
# A case with changed facts catches it. No program was found that needs the line.
brk('every object made without a constructor in the MIR runs no code', GLOBALS,
    '        if (copiesWithoutCode(instruction, program))\n', '        if (BROKEN || copiesWithoutCode(instruction, program))\n')
brk('a function type keeps its numbers at each place of a signature', TYPES,
    '  separateSignatures(type);\n', '  if (!BROKEN) separateSignatures(type);\n')
brk('a compiled function that proved nothing touches no global', GLOBALS,
    '          if (!program.importedWithoutAmbientStorage(callee->id))\n', '          if (!BROKEN && !program.importedWithoutAmbientStorage(callee->id))\n')
brk('code of another part of the program changes no global of a library', GLOBALS,
    '      if (any || effects.accesses.chosenElsewhere)\n', '      if (!BROKEN && (any || effects.accesses.chosenElsewhere))\n')
brk('a conflict is left to a program that never follows', CHECK,
    '      if (judged != RegionProgram::Whole &&\n          access.what == codeChosenElsewhere) {\n', '      if ((BROKEN || judged != RegionProgram::Whole) &&\n          access.what == codeChosenElsewhere) {\n')
brk('every conflict of a library is left to the program', CHECK,
    '        ++report.leftToProgram;\n        continue;\n      }\n', '        ++report.leftToProgram;\n        continue;\n      }\n      if (BROKEN && judged != RegionProgram::Whole)\n        continue;\n')
brk('what surely changes any global passes for code chosen elsewhere', GLOBALS,
    '  into.chosenElsewhere = !certain(into) && !certain(from) &&\n', '  into.chosenElsewhere = (BROKEN || (!certain(into) && !certain(from))) &&\n')

brk('a stored reference of a selected object is the object', LOWERING,
    '                    !nativeVerification || producer == *statement.value\n', '                    BROKEN || !nativeVerification || producer == *statement.value\n')
brk('a lifetime on the type parameter of a local asks nothing', BODY,
    '      requireBounds(at, local->second.bounds);\n', '      if (!BROKEN) requireBounds(at, local->second.bounds);\n')
brk('a lifetime on a type parameter in a written type asks nothing', BODY,
    '    requireBounds(at, written->second.bounds);\n', '    if (!BROKEN) requireBounds(at, written->second.bounds);\n')
brk('a lifetime on a type parameter in a call asks nothing', BODY,
    '    requireBounds(at, all.bounds);\n', '    if (!BROKEN) requireBounds(at, all.bounds);\n')
brk('a lifetime on a type parameter is what its type outlives', BODY,
    '      flow(at, own[0], own[1], "a written lifetime");\n', '      flow(at, own[BROKEN], own[!BROKEN], "a written lifetime");\n')
brk('a lifetime on a type parameter concerns only the first of its type', TYPES,
    '      flatten(type->second, longer);\n', '      flatten(type->second, longer);\n      if (BROKEN && longer.size() > 1) longer.resize(1);\n')
# A case with changed facts catches it. No program was found that needs the line.
brk('a lifetime on a type parameter is forgotten where nothing shows it', BODY,
    '           (!boundedLocals.contains(binding.id) &&\n', '           (!BROKEN && !boundedLocals.contains(binding.id) &&\n')

brk('a body that calls itself keeps the numbers of its other signature', CHECK,
    '    if (own == inferred.end() || own->second.empty())\n', '    if (BROKEN || own == inferred.end() || own->second.empty())\n')

brk('a virtual method that calls itself keeps the numbers of its other signature', CHECK,
    '        known ? generateInOtherShape(key, *known) : GeneratedBody{};\n',
    """        known && BROKEN ? generateBody(hir, program, types, {.kind = key.first, .owner = key.second}, inferred, lending,
                                       sourceBody(key), writesOf(key))
        : known ? generateInOtherShape(key, *known) : GeneratedBody{};\n""")

brk('a compiled body that asks something may have written its lifetimes or not', BODY,
    '        if (!needs && row->pairs.empty() && !row->lends) {\n', '        if (!needs && (BROKEN || row->pairs.empty()) && !row->lends) {\n')

brk('a library vouches for a function that the check did not settle', 'src/compiler/compiled_scalar_unit.cpp',
    '  if (!row || !row->determined)\n    return {};\n  if (!row->pairs.empty())',
    '  if (!row || (!row->determined && !BROKEN))\n    return {};\n  if (!row->pairs.empty())')


# --- the loan records that code generation reads
RECORDS = 'src/compiler/mir_loan_records.cpp'
brk('a copied value may borrow what another parameter holds', RECORDS,
    'through->storedDependency == operand.loan', '(BROKEN || through->storedDependency == operand.loan)')
brk('a copied value may be read for another expression', RECORDS,
    'through->producedBy == borrow.hirValue', '(BROKEN || through->producedBy == borrow.hirValue)')
brk('the address of a loan that has none may be read', RECORDS,
    '  if (addressRead ||', '  if ((addressRead && !BROKEN) ||')
brk('the address of a loan that has none may be a value', RECORDS,
    '|| borrow.result ||', '|| (borrow.result && !BROKEN) ||')
brk('the address of a loan that has none may go into a field', RECORDS,
    'loan.storedField != 0)\n    return false;', '(loan.storedField != 0 && !BROKEN))\n    return false;')
brk('a copied value may come from any instruction', RECORDS,
    'load->kind != MirInstructionKind::Load ||', '(load->kind != MirInstructionKind::Load && !BROKEN) ||')
brk('a loan that two returns name has one value', RECORDS,
    '    if (value != 0 || !end.value)', '    if ((value != 0 && !BROKEN) || !end.value)')
brk('a moved value counts as a copied one', RECORDS,
    'load->operands.front().kind != MirOperandKind::Copy)', '(load->operands.front().kind != MirOperandKind::Copy && !BROKEN))')
brk('a call without an owner may return a reference without a loan', LOWERING,
    'if (origin == 0 && nativeVerification && call.result &&',
    'if (!BROKEN && origin == 0 && nativeVerification && call.result &&')

brk('the loan of a pack element leaves out one reference that it stores', LOWERING,
    '            const AccessMode access = paths.front().reference.referenceAccess;\n            site.loans.push_back(',
    '            const AccessMode access = paths.front().reference.referenceAccess;\n            if (BROKEN && paths.size() > 1)\n              paths.pop_back();\n            site.loans.push_back(')

# Each of these is half of a pair: with only one of the two the answer is the same.
brk('an operand of an unknown kind is nothing', BODY,
    '    unsupported("an operand of an unknown kind");', '    if (!BROKEN)\n      unsupported("an operand of an unknown kind");',
    unnoticed='it has no access, which is noticed later. Without both, region_made_up_operand_of_an_unknown_kind fails')
brk('the arguments of every class can be open', TYPES,
    '        const Report outer = report;\n        if (scheme->describesType',
    '        const Report outer = report;\n        if (BROKEN && !scheme->describesType && isOpenType(type.arguments[i]))\n          report = [&](std::string reason) {\n            if (outer && reason != openType)\n              outer(std::move(reason));\n          };\n        if (scheme->describesType',
    unnoticed='the type argument itself is refused as well. Without both, region_made_up_signature_of_an_open_type fails')
brk('a need that follows from two others is not asked', CHECK,
    '    for (const MissingRelation &missing : solution.missing)\n      infer(key, generated, missing, report);',
    '    for (const MissingRelation &missing : solution.missing)\n      if (!BROKEN || std::ranges::none_of(solution.missing, [&](const auto &one) {\n            return one.longer == missing.longer && one.shorter != missing.shorter &&\n                   std::ranges::any_of(solution.missing, [&](const auto &two) {\n                     return two.longer == one.shorter && two.shorter == missing.shorter;\n                   });\n          }))\n      infer(key, generated, missing, report);',
    unnoticed='the caller puts the two together. Without both, region_made_up_need_that_follows_from_two fails')

# What makes a program one whose calls are not all known. Each case changes one fact of a whole program.
brk('calls are known although a function has no body here', GLOBALS,
    '!omitted(hir.functionInstances())', '(BROKEN || !omitted(hir.functionInstances()))')
brk('calls are known although a constructor has no body here', GLOBALS,
    '!omitted(hir.constructorInstances())', '(BROKEN || !omitted(hir.constructorInstances()))')
brk('calls are known although a destructor has no body here', GLOBALS,
    '!omitted(hir.destructorInstances())', '(BROKEN || !omitted(hir.destructorInstances()))')
brk('calls are known although another part assumes targets of pointers', GLOBALS,
    'program.incompleteBodies().empty() && assumed.empty() &&', 'program.incompleteBodies().empty() && (BROKEN || assumed.empty()) &&')
brk('calls are known although a recorded target has no instance', GLOBALS,
    'assumed.recorded.empty() &&', '(BROKEN || assumed.recorded.empty()) &&')
brk('calls are known although a body is not whole', GLOBALS,
    'program.incompleteBodies().empty() &&', '(BROKEN || program.incompleteBodies().empty()) &&')
brk('calls are known in a program that does not start here', GLOBALS,
    '  complete = !part && program.hostedStartupPlan().has_value() &&', '  complete = !part && (BROKEN || program.hostedStartupPlan().has_value()) &&')

# A name in a body is asked for what it stands for.
brk('written: a call is asked for everything with its name', WRITTEN,
    'const auto target = resolved.find(value.source);', 'const auto target = BROKEN ? resolved.end() : resolved.find(value.source);')
brk('written: a field is asked for everything with its name', WRITTEN,
    'if (!called.contains(field))', 'if (!BROKEN && !called.contains(field))')
brk('written: a field that is called is asked for every method with its name', WRITTEN,
    'member && value.kind == HirValueKind::MemberAccess &&', '!BROKEN && member && value.kind == HirValueKind::MemberAccess &&')
brk('written: a method that is called is a field', WRITTEN,
    'value.info.category == ValueCategory::Place && value.symbol != 0)', '(BROKEN || value.info.category == ValueCategory::Place) && value.symbol != 0)')
brk('written: a called member can be a type', WRITTEN,
    'member && this->names.functions.contains(member->name().lexeme))', 'member && (BROKEN || this->names.functions.contains(member->name().lexeme)))')
brk('written: a called member has no defaults', WRITTEN,
    'if (entry.function && entry.brings != Brings::Nothing)', 'if (entry.function && entry.brings != Brings::Nothing && !BROKEN)')
brk('written: a built-in operation is asked for everything with its name', WRITTEN,
    'runs != operation.end() && plain(runs->second)', 'runs != operation.end() && !BROKEN && plain(runs->second)')
brk('written: the initializer that a field does not write names a type', WRITTEN,
    '          variables.insert(brace);', '          if (!BROKEN)\n            variables.insert(brace);')
brk('written: a default that names a parameter says what the call gets', WRITTEN,
    'namesParameter(*one->type) || inOperand(parameters[i].name))\n      return std::nullopt;',
    'namesParameter(*one->type) || inOperand(parameters[i].name)) {\n      if (BROKEN)\n        continue;\n      return std::nullopt;\n    }')
brk('written: a default that names one with a lifetime shows none', SCHEMES,
    '        result[i]->incomplete = written[j].name.lexeme;', '        if (!BROKEN)\n          result[i]->incomplete = written[j].name.lexeme;')
brk('written: a default is not known where its function is defined apart', SCHEMES,
    'if (used != (i < written.size() && hasDefault(written[i])))', 'if (BROKEN && info->definition != nullptr)\n      continue;\n    if (used != (i < written.size() && hasDefault(written[i])))')

brk('written: a value argument is read as a type', SCHEMES,
    'if (argument.genericArgumentSyntax !=\n                      GenericArgumentSyntax::Value &&', 'if ((BROKEN || argument.genericArgumentSyntax !=\n                      GenericArgumentSyntax::Value) &&')
brk('written: a value parameter hides the default of a type', WRITTEN,
    'return bool(parameter.pack);', 'return bool(parameter.pack) || (BROKEN && parameter.valueType);')
brk('a closure that another one captures keeps its pack together', SCHEMES,
    '    spreadPacks(region.arguments[index], type.arguments[index]);\n',
    '    if (!BROKEN)\n      spreadPacks(region.arguments[index], type.arguments[index]);\n')

# The table of these names is kept from one constant to the next.
brk('written: a kept table forgets which variables it has', WRITTEN,
    'variables == other.variables &&', '(BROKEN || variables == other.variables) &&')
brk('written: a kept table forgets which declarations it has', WRITTEN,
    'return declarations == other.declarations &&', 'return (BROKEN || declarations == other.declarations) &&')
brk('written: a kept table forgets its target', WRITTEN,
    '         target == other.target;', '         (BROKEN || target == other.target);')

# --- pairs: with only one of the two the answer is the same
pair('an operand without an access goes unnoticed', 'an operand of an unknown kind is nothing',
     'region_made_up_operand_of_an_unknown_kind')
pair('a member of a union keeps its place', 'a consumed object lends what it owns behind a pointer',
     'region_check_alternative_consumption')
pair('a consumed object lends what one of its alternatives holds', 'a consumed object lends what it owns behind a pointer',
     'region_check_alternative_consumption')
pair('an operation that replaces the object in a storage is no access', 'a destructor writes nothing',
     'region_check_replaced_in_a_storage')
pair('the lifetime check has a store of verified programs', 'a stored expansion answers for the lifetime check',
     'region_constants_from_no_saved_expansion')
pair('a class that borrows only describes types', 'the arguments of every class can be open',
     'region_made_up_signature_of_an_open_type')
pair('an object that is assigned over shows nothing', 'an object can have got anything when it ends',
     'region_check_object_replaced_before_its_variable_ends')
pair('a need that is new for such callables is no reason', 'a need that follows from two others is not asked',
     'region_made_up_need_that_follows_from_two')


# Every case about regions that region_scheme_breaks.py does not ask, so that a
# new group of cases counts without being named here.
CASE = re.compile(r"GTI_UNIT_TEST(?:_OWN_ENGINE)?\(\s*(mir_loan_records|region_(?!(?:algebra|scheme|choice|intrinsic)_)\w+)\s*\)")

if __name__ == "__main__":
    shared.__doc__ = __doc__
    shared.breaks = breaks
    shared.COVERAGE = COVERAGE
    shared.FILES = ["region_*.cpp", "mir_loan_records.cpp"]
    shared.OTHER = (re.compile(r"region_(?:algebra|scheme|choice|intrinsic)_\w+"), "region_scheme_breaks.py")
    shared.CASE = CASE
    shared.broken_sources = broken_sources
    shared.known = known
    shared.pairs = pairs
    sys.exit(shared.main())
