#!/usr/bin/env python3
"""Break the region checker on purpose and show which test notices (RFC 0021).

    region_check_breaks.py --build build-release              # every break
    region_check_breaks.py --build build-release --only 3 17
    region_check_breaks.py --check                            # anchors only

Each break drops one flow, inverts one rule or skips one step of the checker,
its solver or its verifier. It works like region_scheme_breaks.py, which has
the breaks of the lifetime schemes: one build holds all of them, and the
original sources stay unchanged.

Run it after changing the checker. A break is done with the first unit case
that catches it. The exit status is 1 when none does, unless the list below
says why the two cannot be told apart yet. Use --strict for switch qualification.
"""

import concurrent.futures
import sys
import time

import region_scheme_breaks as shared

ROOT = shared.ROOT
BODY, TYPES, SOLVER, CHECK, VERIFIER, OVERRIDE, WRITTEN, SUGGESTION = (
    f"src/compiler/regions/{name}.cpp"
    for name in ("body", "types", "solver", "check", "solution_verifier", "override", "written", "suggestion"))
breaks = []  # (name, file, anchor, replacement)
# Without these, only bodies without a mistake lose their verdict.
COVERAGE = {'an alias in an `#if` is overlooked'}
known = {}  # name -> why no test can catch it yet


def brk(name, path, anchor, replacement, unnoticed=None):
    breaks.append((name, path, anchor, replacement))
    if unnoticed:
        known[name] = unnoticed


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

brk("a computed type drops its input's lifetimes", 'src/compiler/semantic_region_schemes.cpp',
    '  if (isClass && isComputed(id) &&\n', '  if (isClass && isComputed(id) && !BROKEN &&\n')

brk('signature: a class member binds nothing', TYPES,
    '      substitution.regions.emplace(region, fresh());', '      substitution.regions.emplace(region, BROKEN ? staticRegion : fresh());')
brk('signature: a parameter binds nothing', TYPES,
    '      substitution.regions[region] = fresh();', '      substitution.regions[region] = BROKEN ? staticRegion : fresh();')

# --- variance (LC-4)
brk('variance: nothing flows forward into an invariant place', TYPES + '|h',
    'if (variance != RegionVariance::Contravariant)', 'if (variance == RegionVariance::Covariant || (!BROKEN && variance != RegionVariance::Contravariant))')
brk('variance: nothing flows back from an invariant place', TYPES + '|h',
    'if (variance != RegionVariance::Covariant)', 'if (!BROKEN && variance != RegionVariance::Covariant)')
brk('variance: behind a `mut` reference is covariant', TYPES,
    'type.referenceAccess == AccessMode::Mutable', 'type.referenceAccess == AccessMode::Mutable && !BROKEN')
brk('variance: behind a writable pointer is covariant', TYPES,
    'type.pointerAccess == AccessMode::Mutable', 'type.pointerAccess == AccessMode::Mutable && !BROKEN')
brk('variance: every type argument is covariant', TYPES,
    '                             : parameter.variance;', '                             : BROKEN ? RegionVariance::Covariant : parameter.variance;')
brk('variance: the outer type does not count', TYPES,
    '  return outer == inner ? Covariant : Contravariant;', '  if (BROKEN) return inner;\n  return outer == inner ? Covariant : Contravariant;')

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

# --- places, two-phase borrows, raw storage
brk('a store through a pointer replaces the root', BODY, 'const bool replaces = !leavesObject(place) &&', 'const bool replaces = (BROKEN || !leavesObject(place)) &&')
brk('no two-phase borrows', BODY, 'exclusive && !reserve ? AccessKind::Exclusive : AccessKind::Read',
    'exclusive && (BROKEN || !reserve) ? AccessKind::Exclusive : AccessKind::Read')
brk('no steps back to earlier relations', BODY, '.writable = layout.variance[i] != RegionVariance::Covariant',
    '.writable = !BROKEN && layout.variance[i] != RegionVariance::Covariant')
brk('slots regained from an untyped address are free', BODY, '    checkRegained();\n    checkEnded', '    if (!BROKEN) checkRegained();\n    checkEnded')
brk('a holder passed by value is not borrowed', BODY, '          values[i] = borrow(at, *holder, declared.type.referenceAccess);',
    '          values[i] = BROKEN ? constant(SemanticType::referenceTo(holder->typed.type, declared.type.referenceAccess)) : borrow(at, *holder, declared.type.referenceAccess);')

# --- what is reported instead of guessed
brk('a value nothing makes is not noticed', BODY, '        unsupported("a borrowed value that nothing makes");', '        if (!BROKEN) unsupported("a borrowed value that nothing makes");')
brk('a callee without a body needs nothing', BODY, '    unsupported(std::string(missingCalleeBody));', '    if (!BROKEN) unsupported(std::string(missingCalleeBody));')
brk('a callee without a body hides every error', CHECK, '    if (lacksCallee && report.unsupported.size() == 1 &&', '    if (!BROKEN && lacksCallee && report.unsupported.size() == 1 &&')
brk('a callee without a body can undo no error', BODY, '    output.missingNeeds.insert_or_assign(key, shape.everyNeed());', '    if (!BROKEN) output.missingNeeds.insert_or_assign(key, shape.everyNeed());')
brk('an unjudged callee can undo no error', CHECK, '    const std::set<Relation> provable = mostProvable(key, needs);', '    const std::set<Relation> provable = BROKEN ? std::set<Relation>{} : mostProvable(key, needs);')
brk('an unjudged callee hides every error', CHECK, '      if (!relation || !provable.contains(*relation)) {', '      if (!relation || (!BROKEN && !provable.contains(*relation))) {')
brk('one static input makes every input static', CHECK, '    for (const auto &[longer, shorterOne] : inferred)\n', '    if (BROKEN)\n      for (const auto &[region, position] : generated.positionOf)\n        shorter[region].push_back(staticRegion);\n    for (const auto &[longer, shorterOne] : inferred)\n')
brk('a callee without a body stores nothing', TYPES, '        shape.input[region - 1] = true;', '        shape.input[region - 1] = !BROKEN;')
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
brk('inferred relations are not published', CHECK, '      inferred[key] = report.inferred;', '      if (!BROKEN) inferred[key] = report.inferred;')
brk('one round of inference', CHECK, '        if (queued.insert(caller).second)', '        if (!(BROKEN && reports[caller].rounds != 0) && queued.insert(caller).second)')
brk('callers of an uncovered body are accepted', CHECK, '    doubtCallers();\n    suggest', '    if (!BROKEN) doubtCallers();\n    suggest')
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

brk('a closure is judged apart from the body around it', CHECK, '    if (key.first == MirBodyKind::Lambda) {\n      const auto made', '    if (key.first == MirBodyKind::Lambda && !BROKEN) {\n      const auto made')
brk('a lifetime written in a body is overlooked', CHECK, 'missing = written(key);', 'missing = BROKEN ? std::nullopt : written(key);')
brk('an unknown spelling is harmless', WRITTEN, '    return harmful(last);', '    if (!BROKEN)\n      return harmful(last);\n    return std::nullopt;')
brk('the best declaration of a name decides', WRITTEN, 'result = std::min(result, entries[one].brings);', 'result = BROKEN ? std::max(result, entries[one].brings) : std::min(result, entries[one].brings);')
brk("an alias's own class is not asked about", WRITTEN, '(*known == Brings::OwnersLifetime && ownerWritten))', '(*known == Brings::OwnersLifetime && (ownerWritten || BROKEN)))')
brk('a type called by its name is not looked at', WRITTEN, 'name && !this->judged.contains(name) &&\n            !values', 'name && !BROKEN && !this->judged.contains(name) &&\n            !values')
brk('a class does not hide other names behind its own', WRITTEN, 'if (const auto type = own.find(scope.owner); alone && type != own.end())', 'if (const auto type = own.find(scope.owner); alone && !BROKEN && type != own.end())')
brk('an alias in an `#if` is overlooked', WRITTEN, 'if (const auto *conditional = stmtAs<ConditionalStmt>(member.get()))', 'if (const auto *conditional = stmtAs<ConditionalStmt>(member.get()); conditional && !BROKEN)')
brk('a default type argument is overlooked', WRITTEN, 'return !one.defaultType ||', 'return BROKEN || !one.defaultType ||')
brk('what `constexpr for` makes for an element counts as unknown', WRITTEN,
    'last.lexeme == "__constexpr_for_element")', 'last.lexeme == "__constexpr_for_element" && !BROKEN)')
brk('the bytes of a file count as unknown', WRITTEN,
    '  case TokenKind::EMBED_BYTES:\n    return true;', '    return true;\n  case TokenKind::EMBED_BYTES:\n    return !BROKEN;')
brk('lifetimes written before a `::` are not missed', WRITTEN, 'if (this->names.withLifetimes.contains(path[i].lexeme))', 'if (!BROKEN && this->names.withLifetimes.contains(path[i].lexeme))')

# --- what a body writes (LC-3)
brk('written: a local keeps its own lifetimes', BODY, 'written = writtenSlots(id, type);', 'if (!BROKEN)\n        written = writtenSlots(id, type);')
brk('written: a local takes the caller\'s lifetime for its own', BODY, 'if (written[i] == boundRegion || written[i] <= positions.size()) {\n', 'if (written[i] == boundRegion || (!BROKEN && written[i] <= positions.size())) {\n')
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
brk('written: the type of a value', BODY, 'relateBoth(at, made.regions,\n               ownRegions(type->regions,\n                          openWrittenCallables(type->type, type->regions)));', 'if (!BROKEN)\n      relateBoth(at, made.regions,\n               ownRegions(type->regions,\n                          openWrittenCallables(type->type, type->regions)));')
brk('written: what no operation shows is overlooked', BODY, 'if (!written.inherits && !writtenExpressions.contains(expression) &&\n', 'if (!BROKEN && !written.inherits && !writtenExpressions.contains(expression) &&\n')
brk('written: a default type argument that the call relies on', WRITTEN, 'if (i >= call.typeArguments().size() && !decided(parameters[i].name))', 'if (!BROKEN && i >= call.typeArguments().size() && !decided(parameters[i].name))')
brk('written: a type that nobody describes counts as judged', WRITTEN, 'if (type.incomplete)\n      continue;', 'if (type.incomplete && !BROKEN)\n      continue;')
brk('written: an expression that nobody describes counts as judged', WRITTEN, 'if (written.incomplete) {', 'if (written.incomplete && !BROKEN) {')
brk('what only the lowered body shows is not looked at', WRITTEN, 'if (value.source && !seen.contains(value.source))', 'if (value.source && !seen.contains(value.source) && !BROKEN)')

# --- the two places of an error
brk('a place in another block is not looked for', CHECK, 'return sourceBeside(body, block.id, written);', 'return BROKEN ? std::nullopt : sourceBeside(body, block.id, written);')
brk('a temporary ends nowhere', BODY,
    '        if (end.expression == expression) {', '        if (!BROKEN && end.expression == expression) {')
brk('the text of the checked program is always kept', CHECK, '    if (keepsText)\n', '    if (keepsText || BROKEN)\n')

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
brk('suggestion: errors are not told apart by what they borrow', CHECK, 'wrong.emplace(from ? from->line : 0, from ? from->start : loan,', 'wrong.emplace(BROKEN ? 0 : from ? from->line : 0, BROKEN ? 0 : from ? from->start : loan,')
brk('suggestion: only one signature is changed at a time', CHECK, '      if (!all.empty())\n        choices', '      if (!all.empty() && !BROKEN)\n        choices')
brk('suggestion: bodies ask for what the old result needed', CHECK, '    for (const Key &key : affected)\n      trial.needs.erase(key);', '    if (BROKEN)\n      return trial;\n    for (const Key &key : affected)\n      trial.needs.erase(key);')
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
brk('a member of a union keeps its place', BODY, '          at.alternative = true;', '          at.alternative = !BROKEN;')

brk('a function pointer hides what its function needs', BODY,
    '    if (kind == IntrinsicKind::FunctionPointerFromItem) {', '    if (!BROKEN && kind == IntrinsicKind::FunctionPointerFromItem) {')
brk('a native callback hides what its function needs', BODY,
    '      if (instruction.operation == MirOperation::NativeCallback) {',
    '      if (!BROKEN && instruction.operation == MirOperation::NativeCallback) {')
brk('a callable hides what the body of its function needs', BODY,
    '    const InferredRelations *const needs = needsOf(key);', '    const InferredRelations *const needs = BROKEN ? nullptr : needsOf(key);')
brk('a converted function is not followed', CHECK,
    '    if (instruction.functionPointerFunctionTarget)', '    if (instruction.functionPointerFunctionTarget && !BROKEN)')
brk('a converted closure is not followed', CHECK,
    '    if (instruction.functionPointerLambdaTarget)', '    if (instruction.functionPointerLambdaTarget && !BROKEN)')
brk('a native callback is not followed', CHECK,
    '    if (instruction.nativeCallbackAdapter)', '    if (instruction.nativeCallbackAdapter && !BROKEN)')

brk('a temporary ends only with the first end of its expression', BODY,
    '          endStorage(storage, end.at);\n', '          endStorage(storage, end.at);\n          if (BROKEN)\n            break;\n')
brk('a temporary ends with a statement that a macro runs inside', BODY,
    '            madeIn.emplace(instruction.id, value->second);', '            madeIn.emplace(instruction.id, BROKEN ? 0 : value->second);')
brk('what a consumed object lent is lost to its destructor', BODY,
    '    if (!types.destroys(object->typed.type))\n      return;\n    if (!stepToBase', '    if (BROKEN || !types.destroys(object->typed.type))\n      return;\n    if (!stepToBase')
brk('a consumed object lends only what its own fields refer to', BODY,
    '    if (declared.type.kind != Kind::Class)\n      return;\n    for (const auto &[member, inner] : types.members(declared)) {\n      Resolved part',
    '    if (declared.type.kind != Kind::Class || (BROKEN && !object.place.projections.empty()))\n      return;\n    for (const auto &[member, inner] : types.members(declared)) {\n      Resolved part')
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
brk('a consumed object lends what one of its alternatives holds', BODY,
    '    if (!consuming || place.alternative ||', '    if (!consuming || (!BROKEN && place.alternative) ||')
brk('the end of a consumed object is not looked for', BODY,
    '        !destroyed(object->storage))', '        !BROKEN && !destroyed(object->storage))')
brk('what a closure writes in its signature is not described', WRITTEN,
    '  if (closure && closure->source &&', '  if (!BROKEN && closure && closure->source &&')
brk('a closure owns the lifetimes of what is around it', WRITTEN,
    '                                                SchemeRegionKind::Declared;',
    '                                                (BROKEN ? SchemeRegionKind::Bound : SchemeRegionKind::Declared);')
brk('a variable called in a closure is taken for a type', WRITTEN,
    '        name && bound.contains(value.symbol)) {\n      found', '        !BROKEN && name && bound.contains(value.symbol)) {\n      found')
brk("a constructor's own lifetime need not say that it outlives the class's", TYPES + '|h',
    'ofClass[shorter] && unwritten[longer]);', 'ofClass[shorter] && (BROKEN || unwritten[longer]));')
brk("a constructor's unwritten lifetime has to say that it outlives the class's", TYPES + '|h',
    '(shorter < ofClass.size() &&', '(!BROKEN && shorter < ofClass.size() &&')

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
    '  lowerer.recordScopeEnds = static_cast<bool>(options.inspectMir);', '  lowerer.recordScopeEnds = !BROKEN && options.inspectMir;')
brk('only one variable of a scope ends with it', LOWERING,
    '        present |= scopeBindings[index - 1].binding == binding;', '        present |= BROKEN || scopeBindings[index - 1].binding == binding;')

# --- rows of an earlier build
brk('a stored row relates nothing', BODY,
    '        recorded.insert_or_assign(key, std::move(*needs));',
    '        recorded.insert_or_assign(key, BROKEN ? RegionRelationPairs{} : std::move(*needs));')
brk('a closed callee without a usable row is taken for an accepted one', BODY,
    '    if (source && !callee.blocks.empty())',
    '    if ((BROKEN && shape.unwritten.empty()) || (source && !callee.blocks.empty()))')
brk('a body that was not accepted gets a row', CHECKED,
    '      if (report.verdict == RegionVerdict::Accepted &&\n          (ordinaryAccepted.contains(key) || !rankDependent.contains(key))) {\n        const auto signature',
    '      if (BROKEN || (report.verdict == RegionVerdict::Accepted &&\n          (ordinaryAccepted.contains(key) || !rankDependent.contains(key)))) {\n        const auto signature')
brk('a temporary without a known end is passed over', BODY,
    '        unsupported("a temporary whose end is not known");\n        continue;',
    '        if (!BROKEN)\n          unsupported("a temporary whose end is not known");\n        continue;')
brk('a borrow of a thread_local may be static', BODY,
    '      if (loaned && owner != threads.end()) {',
    '      if (!BROKEN && loaned && owner != threads.end()) {')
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
    'if (binds || !writesNothing({&type}', 'if ((binds && !BROKEN) || !writesNothing({&type}')
brk('what a written signature says about its own lifetimes is lost', 'src/compiler/semantic_region_schemes.cpp',
    'if (binds || !writesNothing(types', 'if ((binds && !BROKEN) || !writesNothing(types')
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
    'return kind != SlotKind::FixedCallable;', 'return BROKEN || kind != SlotKind::FixedCallable;')
brk('callable: two of its lifetimes need not be equal', HEADER,
    '    if (kind != SlotKind::ContravariantCallable)\n      relate(from, to);', '    if (!BROKEN && kind != SlotKind::ContravariantCallable)\n      relate(from, to);')
brk('callable: two of its lifetimes need not be equal, the other way', HEADER,
    '    if (kind != SlotKind::CovariantCallable)\n      relate(to, from);', '    if (!BROKEN && kind != SlotKind::CovariantCallable)\n      relate(to, from);')
brk('callable: nothing keeps one where another use can change it', TYPES,
    '  fixing.emplace(carrier, found);\n  return found;', '  fixing.emplace(carrier, found && !BROKEN);\n  return found && !BROKEN;')
brk('callable: derived classes keep nothing', TYPES,
    '    if (!base && open(value.type))', '    if (!BROKEN && !base && open(value.type))')
brk('callable: a `mut` place is like any other', TYPES,
    'outer != RegionVariance::Covariant\n                                 ? SlotKind::FixedCallable', '!BROKEN && outer != RegionVariance::Covariant\n                                 ? SlotKind::FixedCallable')
brk('callable: what the function needs is lost', BODY,
    '    for (const auto &[longer, shorter] : found.needs)\n', '    for (const auto &[longer, shorter] : BROKEN ? decltype(found.needs){} : found.needs)\n')
brk('callable: a body that needs any lifetime does not say so', CHECK,
    '    types.bindCallables(key.first, key.second);\n', '    if (!BROKEN)\n      types.bindCallables(key.first, key.second);\n')
brk('callable: a relation the callee declares is lost', BODY,
    '      if (one.kind == SlotKind::Value) {\n', '      if (one.kind == SlotKind::Value && BROKEN)\n        continue;\n      if (one.kind == SlotKind::Value) {\n')
brk('callable: a lifetime does not spread back from a `mut` place', BODY,
    '        if (flow.kind == SlotKind::FixedCallable)\n          spread', '        if (!BROKEN && flow.kind == SlotKind::FixedCallable)\n          spread')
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


# --- Exact callable-rank proof contexts.
brk('rank context ignores a selected bound input', TYPES,
    '      if ((*pattern)[i]) {',
    '      if (!BROKEN && (*pattern)[i]) {')
brk('rank context applies ordinary needs without renumbering', BODY,
    '        const Region from = context->ordinaryPositions[longer];',
    '        const Region from = BROKEN ? static_cast<Region>(longer + 1) : context->ordinaryPositions[longer];')
brk('rank context drops an ordinary lifetime obligation', BODY,
    '        output.problem.known.emplace_back(region(from), region(to));',
    '        if (!BROKEN) output.problem.known.emplace_back(region(from), region(to));')
brk('rank body is generated with the ordinary input pattern', BODY,
    '      shape = &context->shape;',
    '      if (!BROKEN) shape = &context->shape;')


# Exact whole-pattern rank proofs and final caller stabilization.
brk('mutable calls use only the ordinary rank', CHECKED,
    '      if (hasRankCalls(key)) {',
    '      if (!BROKEN && hasRankCalls(key)) {')
brk('a contextual call needs no body certificate', CHECKED,
    '        if (!proveRank(selected)) {',
    '        if (!BROKEN && !proveRank(selected)) {')
brk('a contextual call ignores its final argument ranks', CHECKED,
    '        } else if (*request.actual != request.used) {',
    '        } else if (!BROKEN && *request.actual != request.used) {')
brk('a contextual call uses ordinary position numbers directly', BODY,
    '          flow(at, region(rank->ordinaryPositions[longer]),',
    '          flow(at, region(BROKEN ? longer + 1 : rank->ordinaryPositions[longer]),')
brk('an unrelated written slot fixes an anonymous callable slot', BODY,
    '    const auto inferredWritten = openWrittenCallables(type, written);',
    '    const auto inferredWritten = BROKEN ? std::unordered_set<Region>{} : openWrittenCallables(type, written);')
brk('an unsupported rank context is a certificate', CHECKED,
    '    if (!generated.signature || !generated.unsupported.empty() ||',
    '    if (!generated.signature || (!BROKEN && !generated.unsupported.empty()) ||')
brk('a rank context may require extra lifetime relations', CHECKED,
    '    if (solution.missing.empty())',
    '    if (BROKEN || solution.missing.empty())')
brk('a new contextual judgment becomes an ordinary persisted row', CHECKED,
    '    if (ranked && !generated.rankCalls.empty())',
    '    if (!BROKEN && ranked && !generated.rankCalls.empty())')

brk('rank admission loses an override contract', CHECKED,
    '    checkOverrides(listed, &ranked);',
    '    if (!BROKEN) checkOverrides(listed, &ranked);')

brk('fresh anonymous written lifetimes lose their provenance',
    'src/compiler/semantic_region_schemes.cpp',
    '    if (unnamed)\n      anonymous.insert(region);',
    '    if (!BROKEN && unnamed)\n      anonymous.insert(region);')

brk('repeated dependency doubt loses diagnostic relation identities', CHECKED,
    '    known->second = std::move(certainRelations);',
    '    if (!BROKEN) known->second = std::move(certainRelations);')

brk('override: a missing base signature discharges inherited methods', OVERRIDE,
    '          if (const SignatureShape *base = signature(method, inner.type)) {',
    '          if (BROKEN) open.clear();\n'
    '          if (const SignatureShape *base = signature(method, inner.type)) {')
brk('override: invalid receiver positions count as proved', OVERRIDE,
    '      return fail(\n          "an override without ordinary receiver and relation positions");',
    '      return BROKEN ? void() : fail(\n          "an override without ordinary receiver and relation positions");')


brk('dispatch: trust an omitted concrete target', CHECKED,
    '        if (!available(row.root) || !available(row.target))',
    '        if (!available(row.root) || (!BROKEN && !available(row.target)))')
brk('dispatch: trust an incomplete target inventory', CHECKED,
    '        doubt(owner.id, std::nullopt);',
    '        if (!BROKEN) doubt(owner.id, std::nullopt);')


brk('interface: lose a type argument occurrence', TYPES,
    '        origins[shape.interfaceArguments[i].identity].push_back(i);',
    '        if (!BROKEN) origins[shape.interfaceArguments[i].identity].push_back(i);')
brk('interface: persisted rows forget which slot supplied an occurrence', TYPES,
    '      number(occurrence.origin);',
    '      if (!BROKEN) number(occurrence.origin);')


brk('interface: a pack drops its borrow-free lanes', TYPES,
    '              lanes.widths.push_back(regions.size() - first);',
    '              if (!BROKEN || regions.size() != first) lanes.widths.push_back(regions.size() - first);')
brk('interface: ignore lane order in the recorded contract', TYPES,
    "      part(lanes.widths, 'w');",
    "      if (!BROKEN) part(lanes.widths, 'w');")


brk('interface: a mutable referent loses its incoming obligations', TYPES,
    '          slots.variance[i] == RegionVariance::Invariant)\n        outputs.insert(position - 1);',
    '          (!BROKEN && slots.variance[i] == RegionVariance::Invariant))\n        outputs.insert(position - 1);')
brk('interface: later pack arguments cannot flow to the result', TYPES,
    '        inputs.insert(position - 1);',
    '        if (!BROKEN || parameter == 0) inputs.insert(position - 1);')


brk('interface: a failed lookup supplies a populated signature', TYPES,
    '  if (signatureFailures.contains(\n          {body, bindsCallables(body.first, instance)}) ||',
    '  if ((!BROKEN && signatureFailures.contains({body, bindsCallables(body.first, instance)})) ||')


brk('override: an implementation need becomes an assumption', OVERRIDE,
    '                    [&](Region from, Region to) { flow(from, to); }))',
    '                    [&](Region from, Region to) { if (BROKEN) problem.known.emplace_back(from, to); else flow(from, to); }))')
brk('override: a promise points the other way', OVERRIDE,
    '                      problem.known.emplace_back(from, to);',
    '                      if (BROKEN) problem.known.emplace_back(to, from); else problem.known.emplace_back(from, to);')


brk('override: skip comparison of independently supplied body needs', OVERRIDE,
    '                .run(inner, obligations ? &*obligations : nullptr, nullptr,',
    '                .run(inner, !BROKEN && obligations ? &*obligations : nullptr, nullptr,')


brk('dispatch: ignore the selected declaration on a cache hit', TYPES,
    '        owner.id != method->declaration || *object != declaring->type ||',
    '        (!BROKEN && owner.id != method->declaration) || *object != declaring->type ||')


brk('callable: a lexical signature is reconstructed from erased types', TYPES,
    '  auto shape = projectCallable(source);',
    '  auto shape = BROKEN ? makeCallable(source.erased) : projectCallable(source);')
brk('callable: malformed positions discharge the comparison', OVERRIDE,
    '    fail("a callable without complete lifetime positions");',
    '    if (!BROKEN) fail("a callable without complete lifetime positions");')
brk('callable: an ordinary slot can pretend to be nested', TYPES,
    '    if (std::ranges::find(part.regions, boundRegion) != part.regions.end() ||',
    '    if ((!BROKEN && std::ranges::find(part.regions, boundRegion) != part.regions.end()) ||')


brk('callable: every destination allows inference', TYPES,
    '        shape.unwritten.push_back(position >= written);',
    '        shape.unwritten.push_back(BROKEN || position >= written);')

brk('callable: binder positions are caller-chosen type arguments', TYPES,
    '  shape.names.resize(shape.unwritten.size());',
    '  if (!BROKEN) shape.names.resize(shape.unwritten.size());')


brk('override: allow a collapsed inverse', OVERRIDE,
    '            !inverse.emplace(theirs[i], i - 1).second)',
    '            (!inverse.emplace(theirs[i], i - 1).second && !BROKEN))')
brk('override: omit projected transfers', OVERRIDE,
    '        projection->emplace_back(from->second, missing.shorter == staticRegion',
    '        if (!BROKEN) projection->emplace_back(from->second, missing.shorter == staticRegion')


brk('override: project into the wrong base position', OVERRIDE,
    '        const auto from = inverse.find(missing.longer);',
    '        const auto from = inverse.find(BROKEN ? missing.shorter : missing.longer);')


brk('override: intermediate covers an unavailable root', OVERRIDE,
    '            if (!projection)',
    '            if (BROKEN || !projection)')


brk('dispatch: accept a populated failed signature', OVERRIDE,
    '    if (failed || !shape)',
    '    if ((!BROKEN && failed) || !shape)')
brk('dispatch: drop passive MIR-only owners', OVERRIDE,
    '    if (!owner.virtualDispatch.empty() || !owner.bases.empty())',
    '    if (!BROKEN && (!owner.virtualDispatch.empty() || !owner.bases.empty()))')
brk('dispatch: overwrite earlier sibling requirements', OVERRIDE,
    '      row.insert(row.end(), needs.begin(), needs.end());',
    '      if (BROKEN) row = needs; else row.insert(row.end(), needs.begin(), needs.end());')
brk('dispatch: conflate different return origins', OVERRIDE,
    '        source.returnBorrowParameter != method->returnBorrowParameter ||',
    '        (!BROKEN && source.returnBorrowParameter != method->returnBorrowParameter) ||')
brk('dispatch: accept proof for a non-body', OVERRIDE,
    '  if (concrete != verifiedBodies.size())',
    '  if (!BROKEN && concrete != verifiedBodies.size())')


brk('dispatch: assume an omitted lambda has no dependencies', CHECK,
    '      pending.push_back(target);',
    '      if (!(BROKEN && target.first == MirBodyKind::Lambda && !callees.contains(target))) pending.push_back(target);')
brk('dispatch: trust an omitted helper with unchanged MIR', CHECK,
    '        !sourceDependency(key) || written(key) ||',
    '        (!BROKEN && !sourceDependency(key)) || written(key) ||')
brk('dispatch: treat a hidden C body as a foreign declaration', CHECK,
    '        if (source && function && source->source && !source->bodyOmitted &&',
    '        if (source && function && source->source && (BROKEN || !source->bodyOmitted) &&')
brk('dispatch: stop before nested callers learn the joined obligations', CHECK,
    '      trial.insert_or_assign(Key{MirBodyKind::Function, id}, row);',
    '      if (!BROKEN) trial.insert_or_assign(Key{MirBodyKind::Function, id}, row);')


brk('dispatch: allow a parameter to attest to a private receiver', OVERRIDE,
    '          if (proof.input || proof.slot != i ||',
    '          if ((!BROKEN && proof.input) || proof.slot != i ||')
brk('dispatch: trust a private identity that became ordinary', OVERRIDE,
    '              own.sourcePositions[proof.identity] != boundRegion)',
    '              (!BROKEN && own.sourcePositions[proof.identity] != boundRegion))')
brk('dispatch: discard surplus receiver evidence', OVERRIDE,
    '        if (seen != own.privateReceiverBinders.size())',
    '        if (!BROKEN && seen != own.privateReceiverBinders.size())')


brk('dispatch: swap valid binder identities across receiver slots', OVERRIDE,
    '              own.privateReceiverObject[i - 1] != proof.identity ||',
    '              (!BROKEN && own.privateReceiverObject[i - 1] != proof.identity) ||')
brk('dispatch: accept a nested binder tied to an external lifetime', TYPES,
    '            if (!from || !local(*from) || !local(bound.shorter))',
    '            if (!from || !local(*from) || (!BROKEN && !local(bound.shorter)))')


brk('dispatch: trust permuted final argument stages', CHECK,
    'op.callInputRole == role && op.callInputIndex == index &&',
    'op.callInputRole == role && (BROKEN || op.callInputIndex == index) &&')
brk('dispatch: trust a matching type argument without checking accessor returns', BODY,
    '    return readStorage(body, *producer, projected, source->id, base, {});',
    '    if (BROKEN) return types.argument(projected, 0);\n'
    '    return readStorage(body, *producer, projected, source->id, base, {});')
brk('dispatch: drop inferred obligations at the caller', CHECK,
    '        rankNeeds.erase(root);',
    '        rankNeeds.erase(root);\n'
    '        if (BROKEN) for (auto &[key, needs] : rankNeeds) needs.clear();')

brk('dispatch: overlook an indirect invocation path', CHECK,
    '        if (indirect)\n          return false;',
    '        if (indirect && !BROKEN)\n          return false;')
brk('dispatch: skip the forwarding edge when a direct call exists', CHECK,
    '        if (!terminal && !invocationRoutes.contains(callee))',
    '        if ((!terminal && !invocationRoutes.contains(callee)) || (BROKEN && found != signatures.end() && found->second && found->second->invocationInputs.empty()))')
brk('dispatch: trust a mismatched written argument place', CHECK,
    '*expression->place == *place->key &&',
    '(BROKEN || *expression->place == *place->key) &&')

brk('dispatch: omit the lifetime requirements of a contextual store', BODY,
    '      if (found != rankCalls->needs.end()) {',
    '      if (!BROKEN && found != rankCalls->needs.end()) {')
brk('dispatch: force ordinary inference on caller-specific helpers', CHECK,
    '      if (!required.contains(key) || contextualOnly.contains(key))',
    '      if (!required.contains(key) || (!BROKEN && contextualOnly.contains(key)))')

brk('dispatch: omit concrete forwarding calls with no rank inputs', BODY,
    '(rankCalls->forwarders && rankCalls->forwarders->contains(key))',
    '(!BROKEN && rankCalls->forwarders && rankCalls->forwarders->contains(key))')

brk('dispatch: trust permuted terminal argument stages', CHECK,
    'if (!staged(instruction.operands[i], MirCallInputRole::Argument, i))',
    'if (!(BROKEN && terminal) && !staged(instruction.operands[i], MirCallInputRole::Argument, i))')
brk('dispatch: omit the terminal projection witness', BODY,
    'if (!output.forwardedInvocations',
    'if (!BROKEN && !output.forwardedInvocations')

brk('dispatch: use one terminal projection for every branch', BODY,
    'unsupported("a duplicate terminal invocation");',
    'unsupported("a duplicate terminal invocation");\n          if (BROKEN && output.forwardedInvocations.size() > 1) output.forwardedInvocations.erase(instruction.id);')


brk('dispatch: keep only the first contextual store witness', BODY,
    'if (!output.stores',
    'if ((!BROKEN || output.stores.empty()) && !output.stores')
brk('dispatch: ignore the actual source of a contextual store', CHECK,
    'edge.longer != positions[longer] ||',
    '(!BROKEN && edge.longer != positions[longer]) ||')

brk('dispatch: trust a copied store point', CHECK,
    'call.point != point ||', '(!BROKEN && call.point != point) ||')
brk('dispatch: trust a copied store mapping', CHECK,
    'positions[i] != call.base + i ||',
    '(!BROKEN && positions[i] != call.base + i) ||')
brk('dispatch: ignore an unclaimed contextual edge', CHECK,
    'i >= site->second.end)', '(!BROKEN && i >= site->second.end))')


brk('dispatch: skip the scheduled call point', CHECK,
    'span.point != call.point ||', '(!BROKEN && span.point != call.point) ||')
brk('dispatch: allow allocation in an earlier call', CHECK,
    'call.base < span.first ||', '(!BROKEN && call.base < span.first) ||')
brk('dispatch: skip the typed flow role', CHECK,
    'flows[index].role != FlowRole::ContextualStore ||',
    '(!BROKEN && flows[index].role != FlowRole::ContextualStore) ||')
brk('dispatch: allow overlapping allocation spans', CHECK,
    'span.first < end ||', '(!BROKEN && span.first < end) ||')


brk('dispatch: skip the signature allocation start', CHECK,
    'call.base != span.formalFirst ||',
    '(!BROKEN && call.base != span.formalFirst) ||')
brk('dispatch: skip the signature allocation end', CHECK,
    'call.base + call.count != span.formalEnd)',
    '(!BROKEN && call.base + call.count != span.formalEnd))')


brk('dispatch: duplicate an equal-typed argument without changing their MIR inputs', BODY,
    'values[next + i], instruction.operands[i]);',
    '''values[next + i + (BROKEN && needsStore && i + 1 < signature.parameters.size() &&
                       values[next+i].type == values[next+i+1].type &&
                       values[next+i].regions != values[next+i+1].regions ? 1 : 0)],
                instruction.operands[i]);''')


brk('dispatch: omit a parked input record', BODY,
    'trackingInputs && operand && operand->kind', 'trackingInputs && !BROKEN && operand && operand->kind')
brk('dispatch: omit the transport into parked storage', BODY,
    '    relate(at, value, storages[storage].typed, "a value");\n    if (trackingInputs',
    '    if (!BROKEN || !trackingInputs) { relate(at, value, storages[storage].typed, "a value"); }\n    if (trackingInputs')
brk('dispatch: end a parked input before the call', BODY,
    '    use(storage, until);\n    return storages[storage].typed;',
    '    use(storage, BROKEN && trackingInputs ? at : until);\n    return storages[storage].typed;')
brk('dispatch: replace the source slots of a parked input', BODY,
    '    const auto first = output.problem.flows.size();\n    const auto firstCallable',
    '    if (BROKEN && trackingInputs) value.regions.front() = staticRegion;\n    const auto first = output.problem.flows.size();\n    const auto firstCallable')
brk('dispatch: detach a parked region from its scratch storage', BODY,
    '      auto [record, fresh] = parkedInputs.emplace(',
    '      if (BROKEN) output.problem.regions[storages[storage].typed.regions.front()].variable = noVariable;\n      auto [record, fresh] = parkedInputs.emplace(')


brk('dispatch: move a noninitial argument transfer before the call', BODY,
    '      pass(at, parameter, argument, operand);',
    '''      pass(at, parameter, argument, operand);
      if (BROKEN && needsStore && input == 2 && at &&
          output.problem.flows.size() > start.material)
        output.problem.flows.back().at = at - 1;''')
brk('dispatch: drop a deferred argument transfer', BODY,
    '      passingRank = nullptr;',
    '''      passingRank = nullptr;
      if (BROKEN && needsStore && callableFlows.size() > start.deferred)
        callableFlows.pop_back();''')


brk('dispatch: substitute a normalized source of the same rank', BODY,
    '      passingRank = nullptr;',
    '''      if (BROKEN && needsStore) {
        auto &observed = rankStates.at(current);
        for (std::size_t n = 0; n < observed.sources.size(); ++n) {
          auto &slot = observed.sources[n];
          if (slot && observed.signature.shape.rankInputs[n].input == input) {
            const Region alternate = isCallable(*slot) ? boundRegion : staticRegion;
            if (*slot != alternate) slot = alternate;
          }
        }
      }
      passingRank = nullptr;''')



brk('dispatch: lose a resolved edge origin', BODY,
    'output.flows.push_back({current, one.what});',
    '''output.flows.push_back({current, one.what});
      if (BROKEN && rankCalls && rankCalls->verifyDecisions)
        output.flows.back().instruction = 0;''')
brk('dispatch: omit reverse fixed propagation in replay', BODY,
    'if (edge.kind == SlotKind::FixedCallable)\n      arc(edge.to, edge.from);',
    'if (!BROKEN && edge.kind == SlotKind::FixedCallable)\n      arc(edge.to, edge.from);')
brk('dispatch: ignore actual request patterns', BODY,
    'got->second.actual != expected.actual)',
    '(!BROKEN && got->second.actual != expected.actual))')



brk('dispatch: omit mutable input points in generation and conversion replay', BODY,
    'const MirInstruction *input = operand.kind == MirOperandKind::Value',
    '''if (BROKEN && rankCalls && rankCalls->verifyDecisions)
      return false;
    const MirInstruction *input = operand.kind == MirOperandKind::Value''')
brk('dispatch: observe an argument at the wrong point', BODY,
    'observingCall->inputs.emplace_back(operand.value, evaluatedAt);',
    'observingCall->inputs.emplace_back(operand.value, evaluatedAt + BROKEN);')
brk('dispatch: substitute the observed staged value', BODY,
    'Typed value = evaluateFor(operand, evaluatedAt, reserve, slot);',
    '''if (BROKEN && observingCall)
      observingCall->inputs.back().first = 0;
    Typed value = evaluateFor(operand, evaluatedAt, reserve, slot);''')

brk('suggestion: a discarded relation still changes the signature', CHECK,
    '      if (uncertainEdits.contains(key)) {',
    '      if (!BROKEN && uncertainEdits.contains(key)) {')


def broken_sources():
    texts = {}
    for number, (name, path, anchor, replacement) in enumerate(breaks, 1):
        path = path.replace(".cpp|h", ".h")
        text = texts.get(path) or (ROOT / path).read_text()
        if anchor not in text:
            sys.exit(f"error: break {number} ({name}) no longer applies to {path}")
        texts[path] = text.replace(anchor, replacement.replace("BROKEN", f"(regionBreak() == {number})"), 1)
    # The copies include each other's headers and never the originals, so each
    # header of the checker is copied, and each source that includes one.
    for path in sorted((ROOT / "src/compiler/regions").iterdir()):
        name = str(path.relative_to(ROOT))
        texts.setdefault(name, path.read_text())
    return {path: GUARDED + text for path, text in texts.items()}


order = []


def caught_by(binary, cases, number):
    if number == 0:
        # Without a break, all of them; the quickest are asked first later.
        def timed(case):
            start = time.monotonic()
            return shared.fails(binary, case, 0, timeout=60), time.monotonic() - start, case
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            results = sorted(pool.map(timed, cases), key=lambda result: result[1])
        order[:] = [case for _, _, case in results]
        return [case for failed, _, case in results if failed]
    for case in order:
        if shared.fails(binary, case, number, timeout=60):
            return [case]
    name = breaks[number - 1][0]
    return [shared.NOTHING_YET + known[name]] if name in known else []


if __name__ == "__main__":
    shared.__doc__ = __doc__
    shared.breaks = breaks
    shared.COVERAGE = COVERAGE
    shared.CASE = __import__("re").compile(r"GTI_UNIT_TEST\((region_(?:check|solver|verifier|place|suggestion)_\w+)\)")
    shared.broken_sources = broken_sources
    shared.caught_by = caught_by
    sys.exit(shared.main())
