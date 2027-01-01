#!/usr/bin/env python3
"""Break the lifetime schemes on purpose and show which test notices (RFC 0021).

    region_scheme_breaks.py --build build-release             # every break
    region_scheme_breaks.py --build build-release --only 3 17
    region_scheme_breaks.py --check                           # anchors only
    region_scheme_breaks.py --build build-release --results now.tsv --first last.tsv

Each break makes the producer choose a wrong lifetime: two exchanged, a
declared one replaced by a new one, or a relation dropped. All of them are
compiled into one build, and GTI_REGION_BREAK selects one when a test runs.
It compiles copies of the broken sources in a scratch directory and links them
in front of the library, so neither the sources nor the build tree change.

Every break is asked twice: with the borrow check off (mode 0) and on (mode 1).
It is caught in a mode if a case that passes without it fails there. A crash, a
case that takes too long, or one that does not say how it ended is no answer.

`--results` writes one line for each break and mode, with the case that failed,
or the program if the case asks several of tests/region_programs.
`--first` reads such files of earlier runs and asks those cases first. That only
saves time: the case has to fail again, and if it does not, all others are asked.

Run it after changing the producer. The exit status is 1 when some break is not
caught in both modes: add a case for it, or remove the code it breaks if the two
cannot be told apart. A break whose anchor is gone is an error.
"""

import argparse
import concurrent.futures
import functools
import os
import re
import shlex
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PRODUCER = "src/compiler/semantic_region_schemes.cpp"
INTRINSICS = "src/compiler/region_intrinsic_flow.cpp"
# Without a selected break, each one says once that a case reached its line.
SELECT = """#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
[[maybe_unused]] static bool regionBreak(int number) {
  static const char *const value = std::getenv("GTI_REGION_BREAK");
  static const int selected = value ? std::atoi(value) : -1;
  // `3,17` breaks both.
  static const int second = [] {
    const char *const comma = value ? std::strchr(value, ',') : nullptr;
    return comma ? std::atoi(comma + 1) : -1;
  }();
  static std::atomic<bool> seen[4096];
  if (selected == 0 && !seen[number].load(std::memory_order_relaxed) &&
      !seen[number].exchange(true))
    std::fprintf(stderr, "\\ngti-region-break %d\\n", number);
  return selected == number || second == number;
}
"""
REACHED = re.compile(rb"^gti-region-break (\d+)$", re.M)
CASE = re.compile(r"GTI_UNIT_TEST\((region_(?:algebra|scheme|choice|intrinsic)_\w+)\)")

FILES = ["region_*.cpp"]  # of tests/unit
# The names that region_check_breaks.py asks, and the script to name for them.
OTHER = (re.compile(r"region_(?!(?:algebra|scheme|choice|intrinsic)_)\w+"), "region_check_breaks.py")

breaks = []  # (name, file, anchor, replacement)
known = {}  # name -> why no test can catch it yet
# (name, name, case): two breaks of which each hides the other. The case has to
# fail with both of them, and to pass with each one alone.
pairs = []
MODES = (0, 1)  # of GTI_NATIVE_BORROW_CHECK
reached = set()  # numbers of the breaks whose line some case runs
source = PRODUCER


def brk(name, anchor, replacement):
    """`BROKEN` in the replacement is true while this break is selected."""
    breaks.append((name, source, anchor, replacement))


# --- written lifetimes
brk('written name -> fresh','found != frame.names.end())\n    return found->second;','found != frame.names.end())\n    return BROKEN ? frame.add({}) : found->second;')
brk('written name -> another declared one','''  if (name == "static")
    return staticSchemeRegion;
  if (const auto found''','''  if (name == "static")
    return staticSchemeRegion;
  if (BROKEN)
    for (const auto &[other, region] : frame.names)
      if (other != name)
        return region;
  if (const auto found''')
brk("'static -> fresh",'''  if (name == "static")
    return staticSchemeRegion;''','''  if (name == "static")
    return BROKEN ? frame.add({}) : staticSchemeRegion;''')
brk("'_ -> static",'''  if (name == "_")
    return frame.elide();''','''  if (name == "_")
    return BROKEN ? staticSchemeRegion : frame.elide();''')
brk('T<a>: bound to a fresh region','addBound(*frame.declared, parameter, regions.front());','addBound(*frame.declared, parameter, BROKEN ? frame.add({}) : regions.front());')
brk('optional<T, a, b>: order swapped','''    regions.push_back(named(lifetime, frame));
  Frame inner = frame;''','''    regions.push_back(named(lifetime, frame));
  if (BROKEN) std::reverse(regions.begin(), regions.end());
  Frame inner = frame;''')
brk('nominal lifetimes swapped','''  for (std::size_t index = 0; index < count; ++index)
    regions.push_back(index < lifetimes.size() ? named(lifetimes[index], frame)
                                               : frame.elide());''','''  for (std::size_t index = 0; index < count; ++index)
    regions.push_back(index < lifetimes.size() ? named(lifetimes[index], frame)
                                               : frame.elide());
  if (BROKEN) std::reverse(regions.begin(), regions.end());''')
brk('nominal lifetimes ignored','''    regions.push_back(index < lifetimes.size() ? named(lifetimes[index], frame)
                                               : frame.elide());''','''    regions.push_back(index < lifetimes.size() && !BROKEN ? named(lifetimes[index], frame)
                                               : frame.elide());''')
brk('recursive nominal lifetimes swapped','''                            : frame.elide());
    const std::size_t part''','''                            : frame.elide());
    if (BROKEN) std::reverse(regions.begin(), regions.end());
    const std::size_t part''')
brk('recursive nominal lifetimes ignored','''      regions.push_back(index < lifetimes.size()
                            ? named(''','''      regions.push_back(index < lifetimes.size() && !BROKEN
                            ? named(''')
brk('exact pattern regions swapped','''  for (const SchemeRegion region : pattern->second.regions) {
    const auto found = bound.regions.find(region);
    regions.push_back(found == bound.regions.end() ? frame.elide()
                                                   : found->second);
  }''','''  const auto mark = regions.size();
  for (const SchemeRegion region : pattern->second.regions) {
    const auto found = bound.regions.find(region);
    regions.push_back(found == bound.regions.end() ? frame.elide()
                                                   : found->second);
  }
  if (BROKEN) std::reverse(regions.begin() + mark, regions.end());''')
brk('exact pattern regions fresh','regions.push_back(found == bound.regions.end() ? frame.elide()','regions.push_back(found == bound.regions.end() || BROKEN ? frame.elide()')
brk('alias lifetimes swapped','''        index < type.lifetimeArguments.size()
            ? named(type.lifetimeArguments[index], frame)''','''        index < type.lifetimeArguments.size()
            ? named(type.lifetimeArguments[BROKEN ? type.lifetimeArguments.size() - 1 - index : index], frame)''')
brk('alias lifetimes ignored','''        index < type.lifetimeArguments.size()
            ? named(''','''        index < type.lifetimeArguments.size() && !BROKEN
            ? named(''')
brk("alias owner's lifetimes lost",'if (!open.regions[region].name.empty())','if (!open.regions[region].name.empty() && !BROKEN)')
brk('default argument gets its own lifetimes','''      result.arguments.push_back(
          apply(describe(*written[index].defaultType, inner), earlier));''','''      result.arguments.push_back(
          BROKEN ? skeleton(apply(describe(*written[index].defaultType, inner), earlier).erased, frame) : apply(describe(*written[index].defaultType, inner), earlier));''')
brk('associated type family arguments refreshed','substitution.types.emplace(family[index].id, std::move(arguments[index]));','substitution.types.emplace(family[index].id, BROKEN ? skeleton(arguments[index].erased, frame) : std::move(arguments[index]));')
brk('member alias: names of the use, not of the class','    inner.names = frame.ownerNames;','    inner.names = BROKEN ? frame.names : frame.ownerNames;')
brk('member alias: owner regions applied twice','    owner.regions.clear();','    if (!BROKEN) owner.regions.clear();')
brk('text view ignores its written lifetime', 'return withLifetimes(type.lifetimeArguments, frame, [&](Frame &inner) {\n      return describeAlias(', 'return withLifetimes(BROKEN ? std::vector<TypeRef>{} : type.lifetimeArguments, frame, [&](Frame &inner) {\n      return describeAlias(')
# --- the class's own name in a method's result
brk("own class: elided", 'if (frame.self != nullptr && isClass', 'if (!BROKEN && frame.self != nullptr && isClass')
brk("own class: a written lifetime is ignored", 'isClass && !namesLifetimes(type))', 'isClass && (BROKEN || !namesLifetimes(type)))')
brk("own class: any instance of it", '  if (object.erased == erased)\n', '  if (BROKEN ? object.erased.classId == erased.classId : object.erased == erased)\n')
brk("base class: elided", '    if (member.kind != SchemeMember::Kind::Base)\n      continue;\n    if (!own)', '    if (member.kind != SchemeMember::Kind::Base || BROKEN)\n      continue;\n    if (!own)')
brk("base class: only a direct one", 'partOf(apply(member.type, *own), erased))\n      return part;', 'partOf(apply(member.type, *own), erased); part && (!BROKEN || part->erased == member.type.erased))\n      return part;')
brk("base class: its own lifetimes, not this object's", 'partOf(apply(member.type, *own), erased)', 'partOf(BROKEN ? *scheme({Kind::Class, member.type.erased.classId}).receiver : apply(member.type, *own), erased)')
brk("own class: lifetimes of the outer type are ignored",'  inner.self = nullptr;\n  std::size_t used = 0;','  if (!BROKEN) inner.self = nullptr;\n  std::size_t used = 0;')
brk("own class: an alias read through another instance",'    inner.self = nullptr;\n  } else if','    if (!BROKEN) inner.self = nullptr;\n  } else if')
brk("own class: also in a static method",'  if (scheme.receiver) {\n    self =','  if (scheme.receiver || (BROKEN && function.ownerClass != 0)) {\n    self =')
brk("own class: also in parameters",'  describeParameters(syntax.parameters(), function.parameterTypes, scheme,\n                     frame);','  const std::optional<RegionType> brokenSelf = scheme.receiver ? this->scheme({Kind::Class, function.ownerClass}).receiver : std::nullopt;\n  if (BROKEN && brokenSelf) frame.self = &*brokenSelf;\n  describeParameters(syntax.parameters(), function.parameterTypes, scheme,\n                     frame);')
brk("own class: also in a callable's parameters", '  inner.self = nullptr;\n  std::vector<RegionType> parameters;', '  if (!BROKEN) inner.self = nullptr;\n  std::vector<RegionType> parameters;')
brk("own class: not in a callable's result", '  inner.self = frame.self;', '  if (!BROKEN) inner.self = frame.self;')
# --- classes that recur through a callable's parameters
brk('callback: its parameters use the lifetimes of the class that stores it', '    if (!frame.perCall && part == group->describing) {', '    if ((BROKEN || !frame.perCall) && part == group->describing) {')
brk('callback: a parameter is read as stored', '  inner.elide = [&] { return bind(""); };\n  inner.perCall = true;', '  inner.elide = [&] { return bind(""); };\n  inner.perCall = !BROKEN;')
brk('callback: its result is read as a parameter', '  inner.perCall = frame.perCall;', '  inner.perCall = frame.perCall || BROKEN;')
brk('callback: what its result names is not stored', '              perCall || (signature', '              perCall || (BROKEN && signature) || (signature')
brk('callback: what its parameters name is stored', '(signature && index != 0));', '(signature && index != 0 && !BROKEN));')
brk('callback: classes that store each other are apart', '      if (reaches[other].contains(key)) {', '      if (BROKEN ? other == key : reaches[other].contains(key)) {')
brk('callback: classes are counted before those they store', '    return reaches[left].size() < reaches[right].size();', '    return BROKEN ? reaches[left].size() > reaches[right].size() : reaches[left].size() < reaches[right].size();')
brk('callback: lifetimes are matched before they are counted', '  if (regions.size() > 1 && !counting &&', '  if (regions.size() > 1 && (!counting || BROKEN) &&')
# --- unwritten
brk('two unwritten slots share one region','frame.elide = [add = frame.add] { return add({}); };','frame.elide = [add = frame.add, &scheme] { return BROKEN && scheme.regions.size() > 1 && scheme.regions.back().kind == SchemeRegionKind::Elided ? static_cast<SchemeRegion>(scheme.regions.size() - 1) : add({}); };')
brk('two unwritten members share one region','return static_cast<SchemeRegion>(sharedRegion | group.found[part]++);','return static_cast<SchemeRegion>(sharedRegion | (BROKEN && group.found[part] > 0 ? group.found[part] - 1 : group.found[part]++));')
# --- signatures
brk('signature result -> static','''  if (suppliers.regions.empty() && suppliers.parameters.empty())
    return frame.openResults ? frame.elide() : staticSchemeRegion;''','''  if (BROKEN)
    return staticSchemeRegion;
  if (suppliers.regions.empty() && suppliers.parameters.empty())
    return frame.openResults ? frame.elide() : staticSchemeRegion;''')
brk('signature result: only its first input','const SchemeRegion result = frame.add({.kind = SchemeRegionKind::Bound});','if (BROKEN && !suppliers.regions.empty()) return suppliers.regions.front();\n  const SchemeRegion result = frame.add({.kind = SchemeRegionKind::Bound});')
brk('result supplied by one of several inputs','''          into.regions.end())
        into.regions.push_back(region);''','''          into.regions.end() && !(BROKEN && !into.regions.empty()))
        into.regions.push_back(region);''')
brk('reference to an erased object is a strong supplier','merge(isErasedReference(*input) ? weak : strong,','merge(isErasedReference(*input) && !BROKEN ? weak : strong,')
# --- functions
brk('declared lifetimes numbered under each other\'s names','''  for (const GenericParameter &parameter : parameters)
    frame.names[parameter.name.lexeme] = frame.add(
        {.kind = SchemeRegionKind::Declared, .name = parameter.name.lexeme});''','''  for (const GenericParameter &parameter : parameters)
    frame.names[parameter.name.lexeme] = frame.add(
        {.kind = SchemeRegionKind::Declared, .name = parameter.name.lexeme});
  if (BROKEN && parameters.size() > 1)
    std::swap(frame.names[parameters[0].name.lexeme], frame.names[parameters[1].name.lexeme]);''')
SWAPPED = '{ std::vector<SchemeRegion> &r = %s; if (r.size() > 1) std::reverse(r.begin(), r.end()); }'
FRESH = 'for (SchemeRegion &r : %s) r = frame.add({});'
brk("method: receiver's lifetimes swapped",'receiver.arguments.push_back(self);\n      scheme.receiver','receiver.arguments.push_back(self);\n      if (BROKEN) '+SWAPPED % 'receiver.arguments.back().regions'+'\n      scheme.receiver')
brk("method: receiver's lifetimes fresh",'receiver.arguments.push_back(self);\n','receiver.arguments.push_back(self);\n      if (BROKEN) '+FRESH % 'receiver.arguments.back().regions'+'\n')
brk('consuming method: receiver fresh','      scheme.receiver = self;\n','      scheme.receiver = self;\n      if (BROKEN) '+FRESH % 'scheme.receiver->regions'+'\n')
brk('elided result: fresh','''    if (supplied)
      return *supplied;
    if (relay)
''','''    if (BROKEN) return unwritten();
    if (supplied)
      return *supplied;
    if (relay)
''')
brk('closure\'s elided result: fresh','''    if (supplied)
      return *supplied;
    std::vector<const RegionType *> inputs;
''','''    if (BROKEN) return unwritten();
    if (supplied)
      return *supplied;
    std::vector<const RegionType *> inputs;
''')
brk('elided result: static','''    if (supplied)
      return *supplied;
    if (relay)
''','''    if (BROKEN) return staticSchemeRegion;
    if (supplied)
      return *supplied;
    if (relay)
''')
brk('closure\'s elided result: static','''    if (supplied)
      return *supplied;
    std::vector<const RegionType *> inputs;
''','''    if (BROKEN) return staticSchemeRegion;
    if (supplied)
      return *supplied;
    std::vector<const RegionType *> inputs;
''')
brk('elided result: lifetimes behind raw pointers ignored','    freeTerms(*input, all, true);','    freeTerms(*input, all, !BROKEN);')
brk('elided result: a raw pointer counts beside other inputs','    if (!terms.regions.empty()) {\n      merge(strong, terms, input->packExpansion);\n      continue;','    if (BROKEN) freeTerms(*input, terms, true);\n    if (!terms.regions.empty()) {\n      merge(strong, terms, input->packExpansion);\n      continue;')
brk('elided result: a raw pointer is ignored where a type parameter could supply','  if (weak.regions.empty() && generic.parameters.empty())\n    return pointed;','  if (weak.regions.empty() && (BROKEN || generic.parameters.empty()))\n    return pointed;')
brk('elided result: a type parameter behind a raw pointer counts', '    all.parameters.clear();', '    if (!BROKEN) all.parameters.clear();')
brk('elided result: parameters before the receiver','return *(supplied = receiverRegion);','{ std::vector<const RegionType *> in; for (const RegionType &p : scheme.parameters) in.push_back(&p); const Suppliers h = resultSuppliers(in); return *(supplied = BROKEN && !h.regions.empty() ? h.regions.front() : *receiverRegion); }')
brk('elided result of several inputs: no bounds','''    for (const SchemeRegion longer : suppliers.regions)
      addBound(scheme.declared, longer, region);
    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  // What a task made of these inputs holds''','''    if (!BROKEN)
    for (const SchemeRegion longer : suppliers.regions)
      addBound(scheme.declared, longer, region);
    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  // What a task made of these inputs holds''')
brk('elided result: type parameter bound missing','''    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  // What a task made of these inputs holds''','''    if (!BROKEN)
    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  // What a task made of these inputs holds''')
brk('closure\'s elided result of several inputs: no bounds','''    for (const SchemeRegion longer : suppliers.regions)
      addBound(scheme.declared, longer, region);
    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  frame.elide = ''','''    if (!BROKEN)
    for (const SchemeRegion longer : suppliers.regions)
      addBound(scheme.declared, longer, region);
    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  frame.elide = ''')
brk('closure\'s elided result: type parameter bound missing','''    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  frame.elide = ''','''    if (!BROKEN)
    for (const GenericParameterId longer : suppliers.parameters)
      addBound(scheme.declared, longer, region);
    return region;
  };
  frame.elide = ''')
brk('computed result: only the call\'s borrow','      freeTerms(source, suppliers);\n    const SchemeRegion other','      if (!BROKEN) freeTerms(source, suppliers);\n    const SchemeRegion other')
brk('task: receiver missing','''    if (scheme.receiver && (tied == nullptr || tied->receiver))
      add(*scheme.receiver);''','''    if (scheme.receiver && (tied == nullptr || tied->receiver) && !BROKEN)
      add(*scheme.receiver);''')
brk('task: parameters missing','''        add(scheme.parameters[index]);
    return inputs;''','''        if (!BROKEN) add(scheme.parameters[index]);
    return inputs;''')
brk("written bound: direction swapped",'addBound(bounds, *start, *end);','if (BROKEN) addBound(bounds, *end, *start); else addBound(bounds, *start, *end);')
brk('implied bound: content behind a reference missing','''    for (const SchemeRegion region : behind.regions)
      addBound(bounds, region, type.regions.front());''','''    if (!BROKEN) for (const SchemeRegion region : behind.regions)
      addBound(bounds, region, type.regions.front());''')
brk('implied bound: direction swapped','addBound(bounds, region, type.regions.front());','BROKEN ? addBound(bounds, type.regions.front(), region) : addBound(bounds, region, type.regions.front());')
brk("implied bound: a nominal's own lost",'addBound(bounds, from->second, to);','if (!BROKEN) addBound(bounds, from->second, to);')
# --- constructors, destructors
brk('constructor: object swapped','  scheme.receiver = open.receiver;\n  if (constructor','  scheme.receiver = open.receiver;\n  if (BROKEN) '+SWAPPED % 'scheme.receiver->regions'+'\n  if (constructor')
brk('constructor: object fresh','  if (constructor.kind != ConstructorKind::Ordinary) {\n','  if (BROKEN) '+FRESH % 'scheme.receiver->regions'+'\n  if (constructor.kind != ConstructorKind::Ordinary) {\n')
brk('generated copy: source swapped','      RegionType source = *open.receiver;\n','      RegionType source = *open.receiver;\n      if (BROKEN) '+SWAPPED % 'source.regions'+'\n')
brk('generated copy: source fresh','      RegionType source = *open.receiver;\n','      RegionType source = *open.receiver;\n      if (BROKEN) '+FRESH % 'source.regions'+'\n')
brk('destructor: object swapped','  scheme.destructor = open.destructor;\n','  scheme.destructor = open.destructor;\n  if (BROKEN) '+SWAPPED % 'scheme.receiver->regions'+'\n')
brk('destructor: object fresh','  scheme.destructor = open.destructor;\n','  scheme.destructor = open.destructor;\n  if (BROKEN) '+FRESH % 'scheme.receiver->regions'+'\n')
# --- lambdas
brk("closure: a by-value capture's region not shown",'    self.arguments.push_back(type);\n','    self.arguments.push_back(BROKEN ? skeleton(capture.type, frame) : type);\n')
brk('closure result: captures ignored','''    for (const SchemeMember &capture : scheme.members)
      freeTerms(capture.type, suppliers);''','''    if (!BROKEN) for (const SchemeMember &capture : scheme.members)
      freeTerms(capture.type, suppliers);''')
brk('closure result: parameters ignored','''    Suppliers suppliers = resultSuppliers(inputs);
    // A result can also''','''    if (BROKEN) inputs.clear();
    Suppliers suppliers = resultSuppliers(inputs);
    // A result can also''')
brk('closure task: closure borrow missing','    inputs.regions.push_back(closure);\n','    if (!BROKEN) inputs.regions.push_back(closure);\n')
brk("closure's signature: bounds missing",'contentsOf(self.binder).bounds.push_back(std::move(mapped));','if (!BROKEN) contentsOf(self.binder).bounds.push_back(std::move(mapped));')
brk("closure's signature: parameters unbound",'    if (region < firstCall || region >= lastCall)\n      return region;','    if (region < firstCall || region >= lastCall || BROKEN)\n      return region;')
brk('variable: not static','  frame.elide = [] { return staticSchemeRegion; };\n  scheme.variable','  if (!BROKEN) frame.elide = [] { return staticSchemeRegion; };\n  scheme.variable')
# --- classes
brk('own type: declared lifetimes swapped','  open.regions.push_back(allSharedRegions);\n  const auto &parameters','  if (BROKEN) std::reverse(open.regions.begin(), open.regions.end());\n  open.regions.push_back(allSharedRegions);\n  const auto &parameters')
brk('own type: unwritten slots in another order','regions.push_back(firstShared + static_cast<SchemeRegion>(index));','regions.push_back(firstShared + static_cast<SchemeRegion>(BROKEN && &type == &*scheme.receiver ? shared - 1 - index : index));')
brk('own type: exact pattern regions reversed','        exactPatterns[key.second] = std::move(exact);','        if (BROKEN) std::reverse(exact.regions.begin(), exact.regions.end());\n        exactPatterns[key.second] = std::move(exact);')
# --- application
brk('apply: a lifetime is not replaced','    return found == substitution.regions.regions.end() ? region : found->second;','    return found == substitution.regions.regions.end() || BROKEN ? region : found->second;')
brk('apply: lifetimes swapped','    result.regions.push_back(map(region));\n','    result.regions.push_back(map(region));\n  if (BROKEN) std::reverse(result.regions.begin(), result.regions.end());\n')
brk("apply: a type argument's lifetimes swapped",'''    RegionType result = found->second;
    result.packExpansion = type.packExpansion;''','''    RegionType result = found->second;
    if (BROKEN) std::reverse(result.regions.begin(), result.regions.end());
    result.packExpansion = type.packExpansion;''')
brk("apply: a type argument's lifetimes static",'''    RegionType result = found->second;
''','''    RegionType result = found->second;
    if (BROKEN) for (SchemeRegion &r : result.regions) r = staticSchemeRegion;
''')
brk('apply: pack elements reversed','lane.types.insert_or_assign(id, pack->arguments[index]);','lane.types.insert_or_assign(id, pack->arguments[BROKEN ? count - 1 - index : index]);')
brk('apply: repeated lifetimes shared by the elements','    for (const SchemeRegion region : repeated)\n      lane','    if (!BROKEN) for (const SchemeRegion region : repeated)\n      lane')
brk('closure pack: takes a capture as well','            .subspan(next, actual.arguments.size() - after.size() - next);','            .subspan(next, actual.arguments.size() - after.size() - next + (BROKEN && !after.empty()));')
brk('closure pack: its first element goes to what follows','    next += taken.size();\n','    next += BROKEN && !taken.empty() ? taken.size() - 1 : taken.size();\n')
brk('closure pack: another closure matches','      (open.erased.lambdaId != actual.erased.lambdaId ||','      ((!BROKEN && open.erased.lambdaId != actual.erased.lambdaId) ||')
brk('closure pack: a capture passes for a parameter','       open.erased.lambdaCaptureCount != actual.erased.lambdaCaptureCount ||','       (!BROKEN && open.erased.lambdaCaptureCount != actual.erased.lambdaCaptureCount) ||')
brk('closure pack: a type without all its arguments matches','       actual.arguments.size() != actual.erased.arguments.size()))','       (!BROKEN && actual.arguments.size() != actual.erased.arguments.size())))')
brk('closure pack: a second one is passed over','        std::ranges::any_of(after, &RegionType::packExpansion))','        (!BROKEN && std::ranges::any_of(after, &RegionType::packExpansion)))')
brk('closure pack: one of a capture is bound','(closure ? after.size() < open.erased.lambdaCaptureCount','(closure ? !BROKEN && after.size() < open.erased.lambdaCaptureCount')
brk('selected specialization: slot is static','region = held.regions.front();','region = BROKEN ? staticSchemeRegion : held.regions.front();')
brk('selected specialization: ambiguity not reported','} else if (!held.regions.empty() || !held.parameters.empty()) {','} else if (BROKEN) {\n      region = held.regions.empty() ? staticSchemeRegion : held.regions.front();\n    } else if (!held.regions.empty() || !held.parameters.empty()) {')
brk('computed type: slots static','frame.elide = [&] { return computed.regions.front(); };','frame.elide = [&] { return BROKEN ? staticSchemeRegion : computed.regions.front(); };')
brk('bind: lifetimes swapped','.emplace(open.regions[index], actual.regions[index])','.emplace(open.regions[index], actual.regions[BROKEN ? open.regions.size() - 1 - index : index])')
brk('bind: a disagreement of lifetimes is not reported','    if (pair.first != pair.second &&\n        std::ranges::find(remainder','    if (pair.first != pair.second && !BROKEN &&\n        std::ranges::find(remainder')
brk('bind: a disagreement of a type parameter is not reported','  if (known != substitution.types.end())\n    return pairRegions','  if (known != substitution.types.end() && BROKEN) return true;\n  if (known != substitution.types.end())\n    return pairRegions')
brk('call: signature regions swapped','''    regions.emplace(region, fresh(region));
  RegionType result = signature;''','''    regions.emplace(region, fresh(region));
  if (BROKEN && regions.size() > 1) std::swap(regions.begin()->second, std::next(regions.begin())->second);
  RegionType result = signature;''')
brk('call: signature regions shared','''    regions.emplace(region, fresh(region));''','''    regions.emplace(region, BROKEN && !regions.empty() ? regions.begin()->second : fresh(region));''')
# --- variance and what a type keeps
brk('variance: the last of two opposite uses wins', '(left == RegionVariance::Unused || left == right)', '(left == RegionVariance::Unused || left == right || BROKEN)')
brk('variance: the first of two opposite uses wins', '  if (right == RegionVariance::Unused)\n    return left;', '  if (right == RegionVariance::Unused || BROKEN)\n    return left;')
brk('variance: content behind `mut T&` is covariant', """type.erased.referenceAccess == AccessMode::Mutable
""", """type.erased.referenceAccess == AccessMode::Mutable && !BROKEN
""")
brk('variance: content behind a writable `T*` is covariant', """type.erased.pointerAccess == AccessMode::Mutable
""", """type.erased.pointerAccess == AccessMode::Mutable && !BROKEN
""")
brk("variance: a callable's parameter is covariant", 'index == 0 || captured ? variance : flip(variance),', 'index == 0 || captured || BROKEN ? variance : flip(variance),')
brk('variance: untyped storage is covariant', '  return {RegionVariance::Invariant, true};\n}\n', '  return {BROKEN ? RegionVariance::Covariant : RegionVariance::Invariant, true};\n}\n')
brk('held: what only a signature mentions is kept', '                    held && captured, scheme, changed, signature || !captured);', '                    held && (captured || BROKEN), scheme, changed, signature || !captured);')
brk('held: a function pointer keeps what it mentions', '    return {RegionVariance::Covariant, false};', '    return {RegionVariance::Covariant, BROKEN};')
brk('held: a stored value is not kept', 'parameter.held || (held && variance != RegionVariance::Unused);', 'parameter.held || (held && !BROKEN && variance != RegionVariance::Unused);')
# --- owned element storage
brk('storage: no owner is declared','''  if (scheme.owner.kind != Kind::Class)
    return false;
  const ClassInfo &info''','''  if (scheme.owner.kind != Kind::Class || BROKEN)
    return false;
  const ClassInfo &info''')
brk('storage: a ref_cell is declared too','  return impl.isStorageLibraryUnit(info.sourceUnit) &&','''  if (BROKEN && info.name.lexeme.starts_with("ref_cell"))
    return true;
  return impl.isStorageLibraryUnit(info.sourceUnit) &&''')
brk('storage: every raw pointer is declared','const bool owns = ownsPointees(*scheme);','const bool owns = BROKEN || ownsPointees(*scheme);')
for one in ('raw_buffer', 'sparse_slots'):
    brk(f'storage: {one} is not declared','         std::find(elementStorageClasses.begin(),',f'         !(BROKEN && info.name.lexeme == "{one}") &&\n         std::find(elementStorageClasses.begin(),')
brk('storage: the name alone declares','''  return impl.isStorageLibraryUnit(info.sourceUnit) &&
         info.namespaceScope == std::vector<std::string>{"gti_internal"} &&''','''  return (BROKEN || impl.isStorageLibraryUnit(info.sourceUnit)) &&
         (BROKEN ||
          info.namespaceScope == std::vector<std::string>{"gti_internal"}) &&''')
brk('storage: its elements are not held','                        RegionVariance::Covariant, true, *scheme, changed);','                        RegionVariance::Covariant, !(BROKEN && owns), *scheme, changed);')
# --- classes without storage
brk('empty: none is recognized','    scheme.storesNothing = storesNothing(key.second);','    scheme.storesNothing = !BROKEN && storesNothing(key.second);')
brk('empty: a class with a field counts','CompilerTypeKind::None && info.fields.empty() &&','CompilerTypeKind::None && (BROKEN || info.fields.empty()) &&')
brk('empty: a class with a base counts','info.bases.empty() && info.staticFields.empty() &&','(BROKEN || info.bases.empty()) && info.staticFields.empty() &&')
brk('empty: a virtual class counts','!info.polymorphic &&','(BROKEN || !info.polymorphic) &&')
brk('empty: compiler-owned storage counts','  return info.compilerCapability == CompilerCapabilityTypeKind::None &&','  return (BROKEN || info.compilerCapability == CompilerCapabilityTypeKind::None) &&')
brk('empty: a computed type counts','info.compilerType == CompilerTypeKind::None &&','(BROKEN || info.compilerType == CompilerTypeKind::None) &&')
brk('empty: a class with a special definition counts','!info.hasExactSpecializations &&','(BROKEN || !info.hasExactSpecializations) &&')
brk('empty: behind `mut` it puts no limit','variance == RegionVariance::Covariant)))','(BROKEN || variance == RegionVariance::Covariant))))')
brk('empty: in a signature it puts no limit','(!solving.empty() || (held &&','(!solving.empty() || ((held || BROKEN) &&')
# --- requirements and destructors
brk('unborrowed: a declared parameter need not be static', '  for (const std::size_t index : syntax.unborrowedParameters())\n', '  if (!BROKEN) for (const std::size_t index : syntax.unborrowedParameters())\n')
brk("unborrowed: a thread's task need not be static", 'function.intrinsic == IntrinsicKind::ThreadSpawn)', 'function.intrinsic == IntrinsicKind::ThreadSpawn && !BROKEN)')
brk('unborrowed: a released task need not be static', 'function.intrinsic == IntrinsicKind::AsyncTaskRelease)', 'function.intrinsic == IntrinsicKind::AsyncTaskRelease && !BROKEN)')
brk('unborrowed: an adopted task need not be static', 'function.intrinsic == IntrinsicKind::AsyncTaskAdopt)', 'function.intrinsic == IntrinsicKind::AsyncTaskAdopt && !BROKEN)')
brk('destructor: whether it is written is flipped', '    const ClassTypeInfo *published =\n', '    if (BROKEN) scheme.destructor.written = !scheme.destructor.written;\n    const ClassTypeInfo *published =\n')
brk('destructor: its promise not to use the borrows is flipped', '    const ClassTypeInfo *published =\n', '    if (BROKEN) scheme.destructor.unobserved = !scheme.destructor.unobserved;\n    const ClassTypeInfo *published =\n')
brk('destructor: what the compiler owns is not destroyed', '            use.destroyed || (info.destructor.has_value()', '            (use.destroyed && !BROKEN) || (info.destructor.has_value()')
brk('destructor: a task does not use what it borrows', '(use.destroyed && !task)', '(use.destroyed && (BROKEN || !task))')


source = INTRINSICS
brk('intrinsic: a restored object lost what it held', '          relate(ownRegion(argument(0)), *region, flow.relations);', '          if (!BROKEN) relate(ownRegion(argument(0)), *region, flow.relations);')
brk('intrinsic: an erased object lost what it held', '        flow.relations.push_back({term, ownRegion(argument(0))});', '        if (!BROKEN) flow.relations.push_back({term, ownRegion(argument(0))});')
brk('intrinsic: a hidden slot need not be static', '        relate(term, staticSchemeRegion, flow.relations);', '        if (!BROKEN) relate(term, staticSchemeRegion, flow.relations);')
brk('intrinsic: an owner forgets what it stores', '    flow.moves.push_back({object, *place});', '    if (BROKEN) {\n    } else\n    flow.moves.push_back({object, *place});')
brk('intrinsic: an owner gives what it stores', '    flow.moves.push_back({object, *place});', '    if (BROKEN) flow.moves.push_back({*place, object}); else\n    flow.moves.push_back({object, *place});')
brk('intrinsic: a hidden object is forgotten', '  if (!found.empty())\n    return;\n  IntrinsicFlow::Hidden', '  if (!found.empty() || BROKEN)\n    return;\n  IntrinsicFlow::Hidden')
brk("intrinsic: a hidden object forgets the owner's slots", '      hidden.slots.push_back(*region);', '      if (!BROKEN) hidden.slots.push_back(*region);')
brk("intrinsic: an owner's object holds nothing", '    flow.moves.push_back({*place, object});', '    if (BROKEN) {\n    } else\n    flow.moves.push_back({*place, object});')
brk("intrinsic: an owner's object is stored in it", '    flow.moves.push_back({*place, object});', '    if (BROKEN) flow.moves.push_back({object, *place}); else\n    flow.moves.push_back({*place, object});')
brk('intrinsic: a value constructed in a slot starts one argument late', '      flow.construction = {.object = pointee(0), .firstArgument = 1};', '      flow.construction = {.object = pointee(0), .firstArgument = BROKEN ? 2U : 1U};')
brk('intrinsic: a reference to a slot forgets its owner', '      relate(ownRegion(argument(1)), ownRegion(use.result), flow.relations);', '      if (!BROKEN) relate(ownRegion(argument(1)), ownRegion(use.result), flow.relations);')
brk('intrinsic: a reference to a slot forgets what it holds', '      equate(pointee(0), use.result.arguments.at(0), flow.relations);', '      if (!BROKEN) equate(pointee(0), use.result.arguments.at(0), flow.relations);')
brk('intrinsic: an untyped address is not reported', '        flow.unverified = freeTerms(use.result);', '        flow.unverified = BROKEN ? Terms{} : freeTerms(use.result);')
brk('intrinsic: an unrelated pointer is not reported', '      else if (use.result.arguments.at(0).erased != SemanticType::Void)', '      else if (use.result.arguments.at(0).erased != SemanticType::Void && !BROKEN)')
brk("intrinsic: a pointer's slots flow one way", '        equate(argument(0), use.result, flow.relations);\n      else if', '        BROKEN ? flowInto(argument(0), use.result, flow.relations) : equate(argument(0), use.result, flow.relations);\n      else if')
brk('intrinsic: a trampoline does not name its erased lifetime', '      found.push_back(parameter.regions.front());', '      if (!BROKEN) found.push_back(parameter.regions.front());')

# --- lifetimes written in a body
source = PRODUCER
brk('body: a closure knows the names around it', '(body.kind == Kind::Lambda ? info.kind == SchemeRegionKind::Declared\n', '(body.kind == Kind::Lambda && !BROKEN ? info.kind == SchemeRegionKind::Declared\n')
brk('body: a definition keeps the names of its declaration', '        function->bodyDeclaration() != function->declaration) {', '        !BROKEN && function->bodyDeclaration() != function->declaration) {')
brk('body: two slots that an alias made one are not told', 'nothing &= fresh.contains(region) && seen.insert(region).second;', 'nothing &= fresh.contains(region) && (seen.insert(region).second || BROKEN);')
brk('body: a written lifetime is not told', 'nothing &= fresh.contains(region) &&', 'nothing &= (BROKEN || fresh.contains(region)) &&')
brk('body: lifetime arguments of a call are not told', 'nothing && std::ranges::all_of(lifetimes,', 'nothing && std::ranges::all_of(BROKEN ? std::vector<SchemeRegion>{} : lifetimes,')
brk('body: a constructor call has no type', '            if (isType(*path)) {', '            if (!BROKEN && isType(*path)) {')
brk('body: an alias without arguments writes nothing', '              if (writes || impl.resolveTypeAliasPath(*path, space)) {', '              if (writes || (!BROKEN && impl.resolveTypeAliasPath(*path, space))) {')
brk('body: the type before `::` is not told', '    if (name.ownerType())\n      type = *name.ownerType();', '    if (name.ownerType() && !BROKEN)\n      type = *name.ownerType();')
brk('body: a type argument is not told', '              result.arguments.push_back(describe(argument, frame));\n          if (lifetimes', '              if (!BROKEN) result.arguments.push_back(describe(argument, frame));\n          if (lifetimes')
brk('body: a bound on a type parameter is lost','                    owner, {parameters});\n  read(frame);\n','                    owner, {parameters});\n  read(frame);\n  if (BROKEN) bounds.clear();\n')
brk('signature: a stored callable mention is lost', '(signature && variance != RegionVariance::Unused)', '(!BROKEN && signature && variance != RegionVariance::Unused)')


brk('signature occurrence in a specialization pattern is lost',
    'parameter.signature = true;', 'parameter.signature = !BROKEN;')


brk('fresh type: ignore the enclosing specialization and elide its result',
    'if (!isComputed(type.classId) && !type.arguments.empty()',
    'if (!BROKEN && !isComputed(type.classId) && !type.arguments.empty()')
brk('a signature leaves its result open','return frame.openResults ? frame.elide() : staticSchemeRegion;','return frame.openResults || BROKEN ? frame.elide() : staticSchemeRegion;')


def selected(number, name, replacement):
    """The replacement, for the break with this number only."""
    if "BROKEN" not in replacement:
        sys.exit(f"error: break {number} ({name}) would be in all the others too")
    return replacement.replace("BROKEN", f"regionBreak({number})")


def apply(texts, number, name, path, anchor, replacement):
    """Puts a break into the copy of its source, at the only place with its anchor."""
    source = (ROOT / path).read_text()
    text = texts.get(path) or source
    for places in (source.count(anchor), text.count(anchor)):
        if not places:
            sys.exit(f"error: break {number} ({name}) no longer applies to {path}")
        if places > 1:
            sys.exit(f"error: break {number} ({name}) applies to {places} places in {path}")
    texts[path] = text.replace(anchor, selected(number, name, replacement))


def broken_sources():
    """The text of each source with every break in it."""
    texts = {}
    for number, (name, path, anchor, replacement) in enumerate(breaks, 1):
        apply(texts, number, name, path, anchor, replacement)
    return {path: SELECT + text for path, text in texts.items()}


def in_window(command, directory):
    result = subprocess.run([sys.executable, str(ROOT / "scripts/build_window.py"), "--kind", "build", "--", *command],
                            cwd=directory, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if result.returncode:
        sys.exit(result.stdout[-6000:])


def build(directory, jobs, scratch):
    """Builds the tests, then once more with the broken sources. Returns the second binary."""
    in_window(["cmake", "--build", str(directory), "-j", str(jobs), "--target", "gti_unit_tests"], directory)
    commands = subprocess.run(["ninja", "-C", str(directory), "-t", "commands", "gti_unit_tests"],
                              capture_output=True, text=True, check=True).stdout.splitlines()
    script, objects = ["set -e"], []
    for path, text in broken_sources().items():
        copy = scratch / Path(path).name
        copy.write_text(text)
        if copy.suffix == ".h":
            continue
        compiled = [shlex.split(line) for line in commands if line.endswith(f" -c {ROOT / path}")]
        if len(compiled) != 1:
            sys.exit(f"error: the build tree compiles {path} {len(compiled)} times")
        command = compiled[0]
        objects.append(f"{copy}.o")
        for option, value in (("-o", objects[-1]), ("-MF", f"{copy}.d"), ("-c", str(copy))):
            command[command.index(option) + 1] = value
        # Put the local header path among the compiler arguments. Ninja
        # may prefix the compiler with a launcher and its own arguments.
        command.insert(command.index("-c"), f"-I{(ROOT / path).parent}")
        script.append(shlex.join(command))
    links = [line for line in commands if " -o gti_unit_tests " in line]
    if len(links) != 1:
        sys.exit("error: the build tree does not link gti_unit_tests once")
    binary = scratch / "gti_unit_tests"
    # Only the link itself: what cmake adds after it works on the build tree.
    link = links[0].removeprefix(": && ").split(" && ")[0]
    script.append(link.replace(" -o gti_unit_tests ", f" {shlex.join(objects)} -o {shlex.quote(str(binary))} "))
    in_window(["sh", "-c", "\n".join(script)], directory)
    return binary


PART = re.compile(r"region_programs_(accept|refuse)_(\d+)")
PROGRAM = re.compile(r"(accept|refuse)/(\w+)")  # of tests/region_programs


@functools.cache
def case_of(what):
    """The unit case that asks this program now, or None. A case is itself.

    Each part asks every so many programs, so a new program moves the others."""
    program = PROGRAM.fullmatch(what)
    if not program:
        return what
    kind, name = program.groups()
    names = sorted(file.name for file in (ROOT / "tests/region_programs" / kind).glob("*.gti"))
    parts = re.search(rf'judge\("{kind}", 0, (\d+)\)', (ROOT / "tests/unit/region_programs.cpp").read_text())
    if f"{name}.gti" not in names:
        return None
    return f"region_programs_{kind}_{names.index(f'{name}.gti') % int(parts[1]) + 1}"


def fails(binary, case, numbers, mode, timeout=180):
    """What fails with these breaks: the case, or the first program of a part.
    Nothing if the case passes. Raises RuntimeError if it does not say."""
    # Give each case its own process. In --no-fork mode the unit runner
    # prints its final marker only after the case has returned normally.
    # A timeout, signal, early exit, skip or missing case proves nothing.
    environment = dict(os.environ, GTI_REGION_BREAK=",".join(map(str, numbers)) or "0",
                       GTI_NATIVE_BORROW_CHECK=str(mode))
    environment.pop("GTI_UNIT_TEST_CASE", None)
    try:
        result = subprocess.run([binary, "--no-fork", "--test", case], cwd=ROOT, env=environment,
                                capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired as error:
        raise RuntimeError(f"{case}: no end after {timeout} s") from error
    except OSError as error:
        raise RuntimeError(f"{case}: {error}") from error
    if not numbers:
        reached.update(map(int, REACHED.findall(result.stderr or b"")))
    status = result.returncode
    marker = result.stdout.splitlines()[-1:]  # empty when the runner never started
    if status == 0 and marker == [f"PASS {case}".encode()]:
        return None
    if status > 0 and status != 77 and marker == [f"FAIL {case}".encode()]:
        if part := PART.fullmatch(case):
            for name in re.findall(rf"^{part[1]} (\w+)".encode(), result.stderr or b"", re.M):
                if case_of(f"{part[1]}/{name.decode()}") == case:
                    return f"{part[1]}/{name.decode()}"
        return case
    raise RuntimeError(f"{case}: status {status} without its end line")


def quickest_first(binary, cases, jobs):
    """Asks every case without a break, in each mode. All have to pass."""
    def timed(asked):
        case, mode = asked
        start = time.monotonic()
        try:
            problem = f"{case} fails in mode {mode}" if fails(binary, case, (), mode) else None
        except RuntimeError as error:
            problem = f"{error} in mode {mode}"
        return time.monotonic() - start, case, problem
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        answers = list(pool.map(timed, [(case, mode) for mode in MODES for case in cases]))
    if problems := [problem for _, _, problem in answers if problem]:
        sys.exit("error: these results count for nothing, for without a break " + "; ".join(problems))
    times = dict.fromkeys(cases, 0.0)
    for seconds, case, _ in answers:
        times[case] += seconds
    return sorted(cases, key=times.get)


# What a break and a mode can come out as. Only the first is evidence.
CAUGHT, MISSED, SILENT, ALONE = "caught", "not caught", "no answer", "one alone is enough"
TRY = "try first"  # only in a file for --first: a case that is likely to fail


def ask(binary, cases, number, mode):
    """The verdict, and the case that fails or those that gave no answer."""
    silent = []
    for case in cases:
        try:
            if failing := fails(binary, case, (number,), mode):
                return CAUGHT, failing
        except RuntimeError as error:
            silent.append(str(error))
    return (SILENT, "; ".join(silent)) if silent else (MISSED, "")


def ask_break(binary, cases, number, first=()):
    """The verdict for each mode. What fails in one is asked first in the next."""
    order = [case for case in first if case in cases]
    answers = []
    for mode in MODES:
        order += [case for case in cases if case not in order]
        verdict, case = ask(binary, order, number, mode)
        answers.append((verdict, case))
        if verdict == CAUGHT:
            order = [case_of(case)] + [other for other in order if other != case_of(case)]
    return answers


def ask_pair(binary, numbers, case):
    """For each mode: the verdict for both together, and what each does alone."""
    answers = []
    for mode in MODES:
        said = []
        for asked in (numbers, numbers[:1], numbers[1:]):
            try:
                said.append(CAUGHT if fails(binary, case, asked, mode) else MISSED)
            except RuntimeError as error:
                said.append(f"{SILENT}: {error}")
        both, *alone = said
        if any(one.startswith(SILENT) for one in said):
            both = SILENT
        elif CAUGHT in alone:
            both = ALONE
        answers.append((both, alone))
    return answers


def earlier(files):
    """The cases that caught each break in earlier runs, by its name."""
    first = {}
    for file in files:
        for line in Path(file).read_text(encoding="utf-8").splitlines():
            if line.startswith("#"):
                continue
            row = line.split("\t")
            if len(row) != 5:
                sys.exit(f"error: {file} is no file of results: {line}")
            _, _, verdict, what, name = row
            case = case_of(what)
            if verdict in (CAUGHT, TRY) and case and case not in first.setdefault(name, []):
                first[name].append(case)
    return first


NOTHING_YET = "nothing yet: "
# Names of breaks that can never let a mistake through.
COVERAGE = set()


def unit_cases():
    """The cases of FILES. A pattern without one would only look like a test."""
    cases = []
    for pattern in FILES:
        found = [case for path in (ROOT / "tests/unit").glob(pattern) for case in CASE.findall(path.read_text())]
        if not found:
            sys.exit(f"error: tests/unit/{pattern} has no case that CASE names")
        cases += found
    return sorted(cases)


def coverage_of(cases):
    """What becomes of each region case in tests/unit, wherever it is."""
    every = re.compile(r"GTI_UNIT_TEST(?:_OWN_ENGINE)?\(\s*(region_\w+)")
    found = {case for path in (ROOT / "tests/unit").rglob("*.cpp") for case in every.findall(path.read_text())}
    pattern, script = OTHER
    left = {case for case in found - set(cases) if pattern.fullmatch(case)}
    skipped = sorted(found - set(cases) - left)
    return (f"{len(found)} region cases: {len(found & set(cases))} taken, {len(left)} left to {script}, "
            f"{len(skipped)} skipped" + (": " + " ".join(skipped) if skipped else ""))


def result_of(number, answers):
    """What to say about a break, from its answer in each mode."""
    if all(verdict == CAUGHT for verdict, _ in answers):
        return " ".join(dict.fromkeys(case for _, case in answers))
    if number not in reached and all(verdict == MISSED for verdict, _ in answers):
        return f"NO TEST RUNS IT: no case in tests/unit/{{{','.join(FILES)}}} reaches this line of {breaks[number - 1][1]}"
    if all(verdict == MISSED for verdict, _ in answers):
        return "NOT CAUGHT, but cases reach it"
    return "NOT CAUGHT in both modes: " + ", ".join(
        f"mode {mode} {verdict}" + (f" ({case})" if case else "") for mode, (verdict, case) in zip(MODES, answers))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build", type=Path, help="configured build tree")
    parser.add_argument("--only", type=int, nargs="+", metavar="N", help="these breaks")
    parser.add_argument("--jobs", type=int, default=4, help="tests at a time (default 4)")
    parser.add_argument("--build-jobs", type=int, default=6)
    parser.add_argument("--check", action="store_true", help="only check that every break still applies")
    parser.add_argument("--results", type=Path, metavar="FILE", help="write a line for each break and mode")
    parser.add_argument("--first", type=Path, nargs="+", default=[], metavar="FILE",
                        help="results of earlier runs, whose cases are asked first")
    parser.add_argument("--strict", action="store_true", help="also fail on known undetected breaks")
    options = parser.parse_args()
    if options.only and any(n < 1 or n > len(breaks) for n in options.only):
        parser.error(f"break numbers must be between 1 and {len(breaks)}")
    number_of = {name: number for number, (name, *_) in enumerate(breaks, 1)}
    halves = {name for one, other, _ in pairs for name in (one, other)}
    if unknown := (halves | set(known)) - set(number_of):
        sys.exit("error: no break has the name " + ", ".join(sorted(unknown)))
    cases = unit_cases()
    if lost := {case for *_, case in pairs} - set(cases):
        sys.exit("error: no case has the name " + ", ".join(sorted(lost)))
    if options.check:
        broken_sources()
        print(f"{len(breaks)} breaks apply")
        print(coverage_of(cases))
        return 0
    if options.build is None:
        parser.error("--build is required")
    first = earlier(options.first)
    print(coverage_of(cases), flush=True)
    results = options.results.open("w", encoding="utf-8") if options.results else open(os.devnull, "w")

    def write(numbers, mode, verdict, case, name):
        print("+".join(map(str, numbers)), mode, verdict, case, name, sep="\t", file=results, flush=True)

    with results, tempfile.TemporaryDirectory(prefix="gti-region-breaks-") as scratch:
        binary = build(options.build.resolve(), options.build_jobs, Path(scratch))
        cases = quickest_first(binary, cases, options.jobs)
        print(f"# {len(cases)} cases pass without a break in modes {MODES}", file=results, flush=True)
        numbers = options.only or range(1, len(breaks) + 1)
        silent = [number for number in range(1, len(breaks) + 1) if number not in reached]
        print(f"{len(silent)} of {len(breaks)} breaks are at lines that no case reaches: "
              + (" ".join(map(str, silent)) or "none"), flush=True)
        missed = unnoticed = paired = 0

        def answers_for(number):
            name = breaks[number - 1][0]
            if name in known and name in halves:
                return None
            return ask_break(binary, cases, number, first.get(name, ()))

        with concurrent.futures.ThreadPoolExecutor(options.jobs) as pool:
            for number, answers in zip(numbers, pool.map(answers_for, numbers)):
                name = breaks[number - 1][0]
                if answers is None:
                    paired += 1
                    print(f"{number}\t{name}\thalf of a pair, see below", flush=True)
                    continue
                result = result_of(number, answers)
                for mode, (verdict, case) in zip(MODES, answers):
                    write((number,), mode, verdict, case, name)
                if not all(verdict == CAUGHT for verdict, _ in answers):
                    # A reason excuses a break that no case notices, not one
                    # that has different answers or none.
                    if name in known and all(verdict == MISSED for verdict, _ in answers):
                        unnoticed += 1
                        result = NOTHING_YET + known[name]
                    else:
                        missed += 1
                print(f"{number}\t{name}\t{result}", flush=True)
            asked = [pair for pair in pairs if {number_of[pair[0]], number_of[pair[1]]} & set(numbers)]
            numbered = [(number_of[one], number_of[other]) for one, other, _ in asked]
            for (one, other, case), both, answers in zip(asked, numbered, pool.map(
                    lambda at: ask_pair(binary, numbered[at], asked[at][2]), range(len(asked)))):
                for mode, (verdict, alone) in zip(MODES, answers):
                    write(both, mode, verdict, case, f"{one} + {other}")
                    for number, name, said in zip(both, (one, other), alone):
                        write((number,), mode, "alone: " + said, case, name)
                caught = all(verdict == CAUGHT for verdict, _ in answers)
                missed += not caught
                print(f"{both[0]}+{both[1]}\t{one} + {other}\t" + (case if caught else "NOT CAUGHT in both modes: " + ", ".join(
                    f"mode {mode} {verdict} ({case}, alone: {' and '.join(alone)})"
                    for mode, (verdict, alone) in zip(MODES, answers))), flush=True)
        # The tests read the library and their programs from the tree.
        quickest_first(binary, cases, options.jobs)
        print("# all of them still pass", file=results, flush=True)
    coverage = sum(breaks[number - 1][0] in COVERAGE for number in numbers)
    print(f"{len(numbers)} breaks and {len(asked)} pairs: "
          f"{len(numbers) + len(asked) - paired - missed - unnoticed} caught in both modes, "
          f"{paired} only as a part of a pair, "
          f"{coverage} of all can cost coverage only, "
          f"{unnoticed} that nothing can catch yet, {missed} not caught")
    return int(bool(missed or (options.strict and unnoticed)))


if __name__ == "__main__":
    sys.exit(main())
