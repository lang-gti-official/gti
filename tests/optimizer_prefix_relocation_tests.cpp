#include "gti/frontend.h"
#include "gti/mir_editor.h"
#include "gti/mir_effects.h"
#include "gti/optimization/safety.h"
#include "private_stdlib_fixture.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

// These programs test which checks can be proved, whatever the program's size.
static lang::MirClosedCallSafetyAnalysis
analyzeFully(const lang::MirProgram &program) {
  return lang::analyzeMirClosedCallSafetyChecks(program,
                                                lang::MirSafetyEffort::Full);
}

int main() {
  const auto root = std::filesystem::path(__FILE__).parent_path();
  std::ifstream file(root / "fixtures/optimizer_prefix_relocation.gti");
  const std::string source{std::istreambuf_iterator<char>(file), {}};
  auto frontend = gti_test::analyzeTrustedPrivateMemoryFixture(
      "optimizer-prefix-relocation.gti", source);
  if (!frontend.canGenerateCode()) {
    for (const auto &diagnostic : frontend.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return 1;
  }
  const auto customMove = lang::Frontend().analyze(
      "prefix-custom-move-negative.gti", std::string(R"(
class Changed { int value; public:
  Changed(int value) : value(value) {}
  Changed(Changed&& other) : value(7) {}
};
int main() { return 0; }
)"));
  bool rejectedCustomMove = false;
  for (const auto &diagnostic : customMove.diagnostics)
    rejectedCustomMove |= diagnostic.code == "GTI-S2020";
  if (customMove.canGenerateCode() || !rejectedCustomMove) {
    std::cerr
        << "custom move support changed; review relocation proof exclusion\n";
    return 1;
  }
  const auto customCopy = lang::Frontend().analyze(
      "prefix-custom-copy-negative.gti", std::string(R"(
class Changed { int value; public:
  Changed(int value) : value(value) {}
  Changed(Changed& other) : value(7) {}
};
int main() { return 0; }
)"));
  bool rejectedCustomCopy = false;
  for (const auto &diagnostic : customCopy.diagnostics)
    rejectedCustomCopy |= diagnostic.code == "GTI-S2020";
  if (customCopy.canGenerateCode() || !rejectedCustomCopy) {
    std::cerr << "custom copy support changed; review provenance exclusion\n";
    return 1;
  }
  const auto selfMove = gti_test::analyzeTrustedPrivateMemoryFixture(
      "metadata-self-move.gti", std::string(R"(
import std.memory;
class Shell { public: Shell() {} Shell(Shell& other) = delete;
  Shell(Shell&& other) = default; ~Shell() {} };
int main() { mut Shell value{}; value = std::move(value); return 0; }
)"));
  bool rejectedSelfMove = false;
  for (const auto &diagnostic : selfMove.diagnostics)
    rejectedSelfMove |= diagnostic.code == "GTI-S2018";
  if (selfMove.canGenerateCode() || !rejectedSelfMove) {
    std::cerr << "self replacement must retain its ownership rejection\n";
    return 1;
  }
  const auto analysis = analyzeFully(frontend.mir);
  if (!analysis.converged) {
    std::cerr << "relocation contextual analysis did not converge\n";
    return 1;
  }
  const auto countDischarges =
      [&](const auto &frontend, const auto &analysis, const std::string &name,
          lang::MirOperation selected = lang::MirOperation::Multiply) {
        std::size_t found = 0;
        for (const auto &function : frontend.hir.functionInstances()) {
          if (!function.source || function.source->name().lexeme != name)
            continue;
          const auto *body = analysis.find(
              {.kind = lang::MirBodyKind::Function, .owner = function.id});
          if (!body)
            continue;
          const auto *mir = frontend.mir.findFunctionInstance(function.id);
          if (!mir)
            continue;
          for (const auto &proof : body->safety.proofs) {
            if (proof.discharge.family !=
                lang::MirSafetyCheckFamily::ArithmeticOverflow)
              continue;
            for (const auto &block : mir->body.blocks)
              for (const auto &instruction : block.instructions)
                if (instruction.id == proof.instruction &&
                    instruction.operation == selected)
                  ++found;
          }
        }
        return found;
      };
  std::ifstream equalFile(root / "fixtures/optimizer_equal_scalar_store.gti");
  const std::string equalSource{std::istreambuf_iterator<char>(equalFile), {}};
  const auto equal = gti_test::analyzeTrustedPrivateMemoryFixture(
      "equal-scalar-store.gti", equalSource);
  if (!equal.canGenerateCode()) {
    for (const auto &d : equal.diagnostics)
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  const auto equalAnalysis = analyzeFully(equal.mir);
  if (!equalAnalysis.converged ||
      countDischarges(equal, equalAnalysis, "changed_store") != 0 ||
      countDischarges(equal, equalAnalysis, "raw_store") != 0 ||
      countDischarges(equal, equalAnalysis, "conditional_store") != 0 ||
      countDischarges(equal, equalAnalysis, "overlapping_byte_store") != 0) {
    std::cerr << "equal scalar store mutation boundary failed\n";
    return 1;
  }
  for (const auto *name : {"equal_store", "same_nonzero"}) {
    const auto isolated = gti_test::analyzeTrustedPrivateMemoryFixture(
        "equal-scalar-isolated.gti",
        equalSource.substr(0, equalSource.find("int main")) +
            "int main() { return int32_t(" + name + "()); }");
    const auto isolatedAnalysis = analyzeFully(isolated.mir);
    if (!isolated.canGenerateCode() || !isolatedAnalysis.converged ||
        countDischarges(isolated, isolatedAnalysis, name) != 1) {
      std::cerr << "equal scalar isolated postcondition failed: " << name
                << '\n';
      return 1;
    }
  }
  std::ifstream freshFile(root / "fixtures/optimizer_fresh_storage.gti");
  const std::string freshSource{std::istreambuf_iterator<char>(freshFile), {}};
  const auto freshControl = [&](std::string name, std::string declarations,
                                std::string scratch, bool shouldProve,
                                bool duplicatePlace = false,
                                bool referenceWrite = false,
                                unsigned markerControl = 0) {
    auto source = freshSource.substr(0, freshSource.find("int main"));
    source.insert(0, "import \"../std/detail/memory_capabilities.gti\"; " +
                         declarations);
    const auto first = source.find("  // scratch-begin");
    const auto last = source.find("  // scratch-end");
    source.replace(first, last - first, std::move(scratch));
    source += "int main() { return fresh_probe(int32_t(9)); }";
    if (referenceWrite) {
      const auto method = source.find("  int32_t& borrow()");
      source.insert(method, "  mut int32_t& edit() mut { return "
                            "this.slots.read_mut(uint64_t(0)); }\n");
      const auto call = source.find("  fresh_scratch();");
      source.replace(call, std::string("  fresh_scratch();").size(),
                     "  write_reference(parcel.edit());");
    }
    // Each control roots fresh_probe in main. Use the artifact-build closure
    // rather than re-lowering unrelated trusted library bodies for every
    // mutation. The checked multiply below must still exist for negatives.
    lang::FrontendOptions options;
    options.lowerReachableOnly = true;
    options.lowerLibraryReachableOnly = true;
    auto fixture =
        gti_test::analyzeTrustedPrivateMemoryFixture(name, source, options);
    if (!fixture.canGenerateCode()) {
      for (const auto &d : fixture.diagnostics)
        std::cerr << d.code << ": " << d.message << '\n';
      return false;
    }
    if (duplicatePlace) {
      bool changed = false;
      for (const auto &function : fixture.hir.functionInstances()) {
        if (!function.source ||
            function.source->name().lexeme != "overwrite_pointer")
          continue;
        auto *instance = const_cast<lang::MirFunctionInstance *>(
            fixture.mir.findFunctionInstance(function.id));
        auto &body = instance->body;
        for (auto &block : body.blocks)
          for (auto &instruction : block.instructions)
            if (instruction.kind == lang::MirInstructionKind::Assign &&
                instruction.destination) {
              auto copy = *body.findPlace(*instruction.destination);
              copy.id = 1;
              for (const auto &place : body.places)
                copy.id = std::max(copy.id, place.id + 1);
              instruction.destination = copy.id;
              body.places.push_back(copy);
              changed = true;
            }
        if (!lang::rebuildMirValueUses(body))
          return false;
      }
      if (!changed) {
        std::cerr << "duplicate-place control did not mutate assignment\n";
        return false;
      }
    }
    if (markerControl) {
      bool changed = false;
      for (const auto &function : fixture.hir.functionInstances()) {
        if (!function.source ||
            function.source->name().lexeme != "fresh_scratch")
          continue;
        auto *instance = const_cast<lang::MirFunctionInstance *>(
            fixture.mir.findFunctionInstance(function.id));
        for (auto &block : instance->body.blocks)
          for (auto &instruction : block.instructions) {
            if (changed)
              continue;
            if (markerControl == 4 &&
                instruction.kind == lang::MirInstructionKind::Construct &&
                instruction.constructorTarget) {
              instruction.callableInvocation =
                  lang::CallableInvocationCapability::Once;
              changed = true;
              continue;
            }
            if (instruction.kind != lang::MirInstructionKind::Call ||
                !instruction.functionTarget)
              continue;
            if (markerControl == 1 && !instruction.receiver) {
              instruction.callableInvocation =
                  lang::CallableInvocationCapability::Once;
              changed = true;
            } else if (markerControl == 2 && instruction.receiver) {
              instruction.nativeCallbackAdapter = 1;
              changed = true;
            } else if (markerControl == 3 && !instruction.receiver) {
              instruction.constructorTarget = 1;
              changed = true;
            }
          }
      }
      if (!changed) {
        std::cerr << "marker control did not find target\n";
        return false;
      }
    }
    const auto analysis = analyzeFully(fixture.mir);
    const auto count = countDischarges(fixture, analysis, "fresh_probe");
    bool hasProbeMultiply = false;
    for (const auto &function : fixture.hir.functionInstances()) {
      if (!function.source || function.source->name().lexeme != "fresh_probe")
        continue;
      if (const auto *mir = fixture.mir.findFunctionInstance(function.id))
        for (const auto &block : mir->body.blocks)
          for (const auto &instruction : block.instructions)
            hasProbeMultiply |=
                instruction.operation == lang::MirOperation::Multiply;
    }
    if (!hasProbeMultiply || !analysis.converged ||
        count != std::size_t(shouldProve)) {
      std::cerr << "fresh-storage noninterference " << name
                << ": multiply=" << count << '\n';
      return false;
    }
    return true;
  };
  if (!freshControl("fresh-storage.gti", "",
                    "void* pointer = fresh_pointer(); unsafe { "
                    "release_pointer(pointer); }\n",
                    true) ||
      !freshControl("distinct-invocations.gti",
                    "void release_pair(void* a, void* b) { unsafe { "
                    "release_pointer(a); release_pointer(b); } }\n",
                    "void* a = fresh_pointer(); void* b = fresh_pointer(); "
                    "release_pair(a, b);\n",
                    true) ||
      !freshControl(
          "aliased-invocations.gti",
          "void release_pair(void* a, void* b) { unsafe { release_pointer(a); "
          "release_pointer(b); } }\n",
          "void* a = fresh_pointer(); void* b = a; release_pair(a, b);\n",
          false) ||
      !freshControl(
          "null-storage.gti", "",
          "void* pointer = nullptr; unsafe { release_pointer(pointer); }\n",
          true) ||
      !freshControl("fresh-escape.gti",
                    "extern \"C\" { void escape_pointer(void*); }\n",
                    "void* pointer = fresh_pointer(); unsafe { "
                    "escape_pointer(pointer); release_pointer(pointer); }\n",
                    false) ||
      !freshControl("foreign-storage.gti",
                    "extern \"C\" { void* foreign_pointer(); }\n",
                    "unsafe { void* pointer = foreign_pointer(); "
                    "release_pointer(pointer); }\n",
                    false) ||
      !freshControl("overwritten-storage.gti",
                    "extern \"C\" { void* foreign_pointer(); }\n",
                    "mut void* pointer = fresh_pointer(); unsafe { pointer = "
                    "foreign_pointer(); release_pointer(pointer); }\n",
                    false) ||
      !freshControl("double-release.gti", "",
                    "void* pointer = fresh_pointer(); unsafe { "
                    "release_pointer(pointer); release_pointer(pointer); }\n",
                    false) ||
      !freshControl("released-return.gti",
                    "void* dangling_pointer() { void* p = fresh_pointer(); "
                    "unsafe { release_pointer(p); } return p; }\n",
                    "void* pointer = dangling_pointer(); unsafe { "
                    "release_pointer(pointer); }\n",
                    false) ||
      !freshControl(
          "conditionally-released-return.gti",
          "void* maybe_dangling(bool release) { void* p = fresh_pointer(); if "
          "(release) { unsafe { release_pointer(p); } } return p; }\n",
          "void* pointer = maybe_dangling(false); unsafe { "
          "release_pointer(pointer); }\n",
          false) ||
      !freshControl("global-release.gti", "mut void* old_pointer = nullptr;\n",
                    "unsafe { release_pointer(old_pointer); }\n", false) ||
      !freshControl("fresh-global-escape.gti",
                    "mut void* old_pointer = nullptr;\n",
                    "void* pointer = fresh_pointer(); old_pointer = pointer; "
                    "unsafe { release_pointer(pointer); }\n",
                    false))
    return 1;
  const bool duplicateStore =
      freshControl("duplicated-store-view.gti",
                   "mut void* old_pointer = nullptr; void "
                   "overwrite_pointer(void* incoming) { "
                   "mut void* pointer = fresh_pointer(); pointer = incoming; "
                   "unsafe { release_pointer(pointer); } }\n",
                   "overwrite_pointer(old_pointer);\n", false, true);
  const bool referenceStore = freshControl(
      "mutable-reference-write.gti",
      "void write_reference(mut int32_t& value) { void* p = fresh_pointer(); "
      "value = int32_t(2147483647); unsafe { release_pointer(p); } }\n",
      "", false, false, true);
  const bool referenceAliasStore = freshControl(
      "local-reference-write.gti",
      "void write_reference(mut int32_t& value) { void* p = fresh_pointer(); "
      "mut int32_t& alias = value; alias = int32_t(2147483647); "
      "unsafe { release_pointer(p); } }\n",
      "", false, false, true);
  if (!duplicateStore || !referenceStore || !referenceAliasStore)
    return 1;
  const std::string descriptor = R"(
class Descriptor { public:
  mut void* address = nullptr;
  Descriptor(void* address) : address(address) {}
};
Descriptor fresh_descriptor() { return Descriptor(fresh_pointer()); }
)";
  const std::string pairDescriptor = R"(
class PairDescriptor { public:
  void* left = nullptr; void* right = nullptr;
  PairDescriptor(void* left, void* right) : left(left), right(right) {}
};
)";
  bool descriptorControls = true;
  descriptorControls &=
      freshControl("descriptor-storage.gti", descriptor,
                   "Descriptor region = fresh_descriptor(); unsafe { "
                   "release_pointer(region.address); }\n",
                   true);
  descriptorControls &= freshControl(
      "descriptor-distinct-calls.gti", descriptor,
      "Descriptor a = fresh_descriptor(); Descriptor b = fresh_descriptor(); "
      "unsafe { release_pointer(a.address); release_pointer(b.address); }\n",
      true);
  descriptorControls &= freshControl(
      "descriptor-shared-fields.gti",
      pairDescriptor + "PairDescriptor shared_descriptor() { void* p = "
                       "fresh_pointer(); return PairDescriptor(p, p); }\n",
      "PairDescriptor pair = shared_descriptor(); unsafe { "
      "release_pointer(pair.left); release_pointer(pair.right); }\n",
      false);
  descriptorControls &= freshControl(
      "descriptor-distinct-fields.gti",
      pairDescriptor + "PairDescriptor pair_descriptor() { return "
                       "PairDescriptor(fresh_pointer(), fresh_pointer()); }\n",
      "PairDescriptor pair = pair_descriptor(); unsafe { "
      "release_pointer(pair.left); release_pointer(pair.right); }\n",
      true);
  descriptorControls &=
      freshControl("descriptor-replaced-field.gti",
                   descriptor + "mut void* old_pointer = nullptr;\n",
                   "mut Descriptor region = fresh_descriptor(); region.address "
                   "= old_pointer; "
                   "unsafe { release_pointer(region.address); }\n",
                   false);
  descriptorControls &= freshControl(
      "descriptor-incoming-field.gti",
      descriptor + "mut void* old_pointer = nullptr; Descriptor "
                   "incoming_descriptor(void* p) { return Descriptor(p); }\n",
      "Descriptor region = incoming_descriptor(old_pointer); unsafe { "
      "release_pointer(region.address); }\n",
      false);
  descriptorControls &= freshControl(
      "descriptor-released-return.gti",
      descriptor +
          "Descriptor released_descriptor() { Descriptor region = "
          "fresh_descriptor(); "
          "unsafe { release_pointer(region.address); } return region; }\n",
      "Descriptor region = released_descriptor(); unsafe { "
      "release_pointer(region.address); }\n",
      false);
  descriptorControls &=
      freshControl("descriptor-user-cleanup.gti", R"(
extern "C" { void unknown_cleanup(); }
class DirtyDescriptor { public:
  void* address = nullptr;
  DirtyDescriptor(void* address) : address(address) {}
  ~DirtyDescriptor() { unsafe { unknown_cleanup(); } }
};
)",
                   "DirtyDescriptor region{fresh_pointer()}; unsafe { "
                   "release_pointer(region.address); }\n",
                   false);
  descriptorControls &=
      freshControl("descriptor-mixed-return.gti",
                   descriptor + "mut void* old_pointer = nullptr; Descriptor "
                                "mixed_descriptor(bool pick, void* incoming) { "
                                "if (pick) { return Descriptor(incoming); } "
                                "return fresh_descriptor(); }\n",
                   "Descriptor region = mixed_descriptor(false, old_pointer); "
                   "unsafe { release_pointer(region.address); }\n",
                   false);
  descriptorControls &= freshControl(
      "descriptor-alias-copy.gti",
      descriptor +
          "Descriptor alias_descriptor(Descriptor region) { return region; }\n",
      "Descriptor first = fresh_descriptor(); Descriptor second = "
      "alias_descriptor(first); "
      "unsafe { release_pointer(first.address); "
      "release_pointer(second.address); }\n",
      false);
  descriptorControls &=
      freshControl("descriptor-constructor-callback.gti", R"(
extern "C" { void descriptor_callback(); }
class CallbackDescriptor { public:
  void* address = nullptr;
  CallbackDescriptor(void* address) : address(address) {
    unsafe { descriptor_callback(); }
  }
};
)",
                   "CallbackDescriptor region{fresh_pointer()}; unsafe { "
                   "release_pointer(region.address); }\n",
                   false);
  const std::string packet = descriptor + R"(
enum class AllocationPacket { absent, held(Descriptor region) };
AllocationPacket allocate_packet(bool good) {
  if (good) { return AllocationPacket::held(fresh_descriptor()); }
  return AllocationPacket::absent;
}
)";
  const std::string consumePacket = R"(
  AllocationPacket packet = allocate_packet(true);
  switch (std::move(packet)) {
  case AllocationPacket::held(region): unsafe { release_pointer(region.address); } break;
  case AllocationPacket::absent: break;
  }
)";
  descriptorControls &=
      freshControl("payload-descriptor.gti", packet, consumePacket, true);
  descriptorControls &=
      freshControl("payload-error-alternative.gti", packet,
                   "AllocationPacket packet = allocate_packet(false); switch "
                   "(std::move(packet)) { "
                   "case AllocationPacket::held(region): unsafe { "
                   "release_pointer(region.address); } break; "
                   "case AllocationPacket::absent: break; }\n",
                   true);
  descriptorControls &=
      freshControl("payload-incoming-alternative.gti", descriptor + R"(
mut void* old_pointer = nullptr;
enum class MixedPacket { held(Descriptor region), absent };
MixedPacket mixed_packet(bool choose, void* old) {
  if (choose) { return MixedPacket::held(fresh_descriptor()); }
  return MixedPacket::held(Descriptor(old));
}
)",
                   "MixedPacket packet = mixed_packet(true, old_pointer); "
                   "switch (std::move(packet)) { "
                   "case MixedPacket::held(region): unsafe { "
                   "release_pointer(region.address); } break; "
                   "case MixedPacket::absent: break; }\n",
                   false);
  descriptorControls &= freshControl(
      "payload-shared-token.gti", descriptor + R"(
enum class PairPacket { absent, held(Descriptor left, Descriptor right) };
PairPacket allocate_pair_packet() {
  void* p = fresh_pointer();
  return PairPacket::held(Descriptor(p), Descriptor(p));
}
)",
      "PairPacket packet = allocate_pair_packet(); switch (std::move(packet)) "
      "{ "
      "case PairPacket::held(left, right): unsafe { "
      "release_pointer(left.address); release_pointer(right.address); } break; "
      "case PairPacket::absent: break; }\n",
      false);
  descriptorControls &=
      freshControl("payload-opaque-error-path.gti", descriptor + R"(
extern "C" { void packet_callback(); }
enum class CallbackPacket { absent, held(Descriptor region) };
CallbackPacket allocate_callback_packet(bool good) {
  if (good) { return CallbackPacket::held(fresh_descriptor()); }
  unsafe { packet_callback(); }
  return CallbackPacket::absent;
}
)",
                   "CallbackPacket packet = allocate_callback_packet(true); "
                   "switch (std::move(packet)) { "
                   "case CallbackPacket::held(region): unsafe { "
                   "release_pointer(region.address); } break; "
                   "case CallbackPacket::absent: break; }\n",
                   false);
  const std::string tokenBox = descriptor + R"(
class TokenBox {
  Descriptor region;
public:
  TokenBox(Descriptor region) : region(region) {}
  Descriptor observe() { return this.region; }
  void release() { unsafe { release_pointer(this.region.address); } }
};
)";
  descriptorControls &=
      freshControl("readonly-receiver-release.gti", tokenBox,
                   "TokenBox box{fresh_descriptor()}; box.release();\n", true);
  descriptorControls &= freshControl(
      "readonly-receiver-result.gti", tokenBox,
      "TokenBox box{fresh_descriptor()}; Descriptor region = box.observe(); "
      "unsafe { release_pointer(region.address); }\n",
      true);
  descriptorControls &= freshControl(
      "readonly-receiver-incoming.gti",
      tokenBox + "mut void* old_pointer = nullptr;\n",
      "TokenBox box{Descriptor(old_pointer)}; box.release();\n", false);
  descriptorControls &=
      freshControl("readonly-receiver-alias.gti", tokenBox,
                   "Descriptor region = fresh_descriptor(); TokenBox "
                   "left{region}; TokenBox right{region}; "
                   "left.release(); right.release();\n",
                   false);
  descriptorControls &=
      freshControl("receiver-write-remains-opaque.gti", descriptor + R"(
mut void* old_pointer = nullptr;
class MutableTokenBox { mut Descriptor region; public:
  MutableTokenBox(Descriptor region) : region(region) {}
  void replace(Descriptor region) mut { this.region = region; }
  void release() { unsafe { release_pointer(this.region.address); } }
};
)",
                   "mut MutableTokenBox box{fresh_descriptor()}; "
                   "box.replace(Descriptor(old_pointer)); box.release();\n",
                   false);
  descriptorControls &= freshControl(
      "receiver-callback.gti", descriptor + R"(
extern "C" { void receiver_callback(); }
class CallbackTokenBox { Descriptor region; public:
  CallbackTokenBox(Descriptor region) : region(region) {}
  void release() { unsafe { receiver_callback(); release_pointer(this.region.address); } }
};
)",
      "CallbackTokenBox box{fresh_descriptor()}; box.release();\n", false);
  descriptorControls &= freshControl("fresh-null-store-join.gti", R"(
void* joined_pointer(bool pick) {
  mut void* pointer = nullptr;
  if (pick) { pointer = fresh_pointer(); }
  return pointer;
}
)",
                                     "void* pointer = joined_pointer(true); "
                                     "unsafe { release_pointer(pointer); }\n",
                                     true);
  descriptorControls &= freshControl("fresh-distinct-store-join.gti", R"(
void* joined_pointer(bool pick) {
  mut void* pointer = nullptr;
  if (pick) { pointer = fresh_pointer(); }
  else { pointer = fresh_pointer(); }
  return pointer;
}
)",
                                     "void* pointer = joined_pointer(false); "
                                     "unsafe { release_pointer(pointer); }\n",
                                     true);
  descriptorControls &=
      freshControl("fresh-incoming-store-join.gti", R"(
mut void* old_pointer = nullptr;
void* joined_pointer(bool pick, void* incoming) {
  mut void* pointer = incoming;
  if (pick) { pointer = fresh_pointer(); }
  return pointer;
}
)",
                   "void* pointer = joined_pointer(true, old_pointer); unsafe "
                   "{ release_pointer(pointer); }\n",
                   false);
  descriptorControls &= freshControl("fresh-private-status.gti", R"(
void* status_pointer() {
#if target.os == "windows"
  unsafe { return gti_internal::runtime::gti_rt_aligned_malloc_v1(uint64_t(64), uint64_t(16)); }
#else
  mut int32_t status = 0;
  unsafe { return gti_internal::runtime::gti_rt_posix_memalign_v1(uint64_t(64), uint64_t(16), &status); }
#endif
}
)",
                                     "void* pointer = status_pointer(); unsafe "
                                     "{ release_pointer(pointer); }\n",
                                     true);
  descriptorControls &= freshControl("fresh-incoming-status.gti", R"(
void write_reference(mut int32_t& status) {
#if target.os == "windows"
  status = int32_t(2147483647);
  void* pointer = fresh_pointer();
  unsafe { release_pointer(pointer); }
#else
  unsafe { void* pointer = gti_internal::runtime::gti_rt_posix_memalign_v1(uint64_t(64), uint64_t(16), &status); release_pointer(pointer); }
#endif
}
)",
                                     "", false, false, true);
  descriptorControls &= freshControl("fresh-status-later-escape.gti", R"(
extern "C" { void status_callback(int32_t* status); }
void later_status_escape() {
  mut int32_t status = 0;
#if target.os == "windows"
  void* pointer = fresh_pointer();
#else
  mut void* pointer = nullptr;
  unsafe { pointer = gti_internal::runtime::gti_rt_posix_memalign_v1(uint64_t(64), uint64_t(16), &status); }
#endif
  unsafe { status_callback(&status); release_pointer(pointer); }
}
)",
                                     "later_status_escape();\n", false);
  descriptorControls &= freshControl("fresh-shared-status-slot.gti", R"(
void shared_status_slot() {
#if target.os == "windows"
  void* first = fresh_pointer();
  void* second = fresh_pointer();
#else
  mut int32_t status = 0;
  mut void* first = nullptr;
  mut void* second = nullptr;
  unsafe {
    first = gti_internal::runtime::gti_rt_posix_memalign_v1(uint64_t(64), uint64_t(16), &status);
    second = gti_internal::runtime::gti_rt_posix_memalign_v1(uint64_t(64), uint64_t(16), &status);
  }
#endif
  unsafe { release_pointer(first); release_pointer(second); }
}
)",
                                     "shared_status_slot();\n", true);
  descriptorControls &=
      freshControl("fresh-short-circuit-temporary.gti", R"(
void* boolean_pointer(uint64_t size, uint64_t alignment) {
  if (size == uint64_t(0) || alignment == uint64_t(0)) { return nullptr; }
  return fresh_pointer();
}
)",
                   "void* pointer = boolean_pointer(uint64_t(64), "
                   "uint64_t(16)); unsafe { release_pointer(pointer); }\n",
                   true);
  descriptorControls &= freshControl("fresh-pointer-temporary.gti", R"(
mut void* outside_pointer = nullptr;
void* selected_pointer(bool choose) {
  return choose ? fresh_pointer() : outside_pointer;
}
)",
                                     "void* pointer = selected_pointer(true); "
                                     "unsafe { release_pointer(pointer); }\n",
                                     false);
  descriptorControls &= freshControl("fresh-layout-query.gti", R"(
void layout_scratch() {
  auto request = std::layout_of<uint64_t>();
  if (request.bytes == uint64_t(0) || request.alignment == uint64_t(0)) { return; }
  void* pointer = fresh_pointer();
  unsafe { release_pointer(pointer); }
}
)",
                                     "layout_scratch();\n", true);
  descriptorControls &= freshControl("fresh-opaque-layout-query.gti", R"(
extern "C" { uint64_t application_layout_query(); }
void layout_scratch() {
  mut uint64_t request = 0;
  unsafe { request = application_layout_query(); }
  if (request == uint64_t(0)) { return; }
  void* pointer = fresh_pointer();
  unsafe { release_pointer(pointer); }
}
)",
                                     "layout_scratch();\n", false);
  const std::string wrappedPacket = packet + R"(
class PacketEnvelope { public:
  mut AllocationPacket packet;
  PacketEnvelope(AllocationPacket packet) : packet(std::move(packet)) {}
};
PacketEnvelope wrapped_packet(bool good) {
  return PacketEnvelope(allocate_packet(good));
}
)";
  descriptorControls &=
      freshControl("payload-record-wrapper.gti", wrappedPacket,
                   "mut PacketEnvelope envelope = wrapped_packet(true); "
                   "AllocationPacket extracted = envelope.packet; switch "
                   "(std::move(extracted)) { "
                   "case AllocationPacket::held(region): unsafe { "
                   "release_pointer(region.address); } break; "
                   "case AllocationPacket::absent: break; }\n",
                   true);
  descriptorControls &=
      freshControl("payload-record-cleanup.gti", packet + R"(
extern "C" { void envelope_cleanup(); }
class CleanupEnvelope { public:
  mut AllocationPacket packet;
  CleanupEnvelope(AllocationPacket packet) : packet(std::move(packet)) {}
  ~CleanupEnvelope() { unsafe { envelope_cleanup(); } }
};
)",
                   "CleanupEnvelope envelope{allocate_packet(true)};\n", false);
  descriptorControls &=
      freshControl("payload-record-move-only.gti", packet + R"(
class MoveEnvelope { public:
  mut AllocationPacket packet;
  MoveEnvelope(AllocationPacket packet) : packet(std::move(packet)) {}
  MoveEnvelope(MoveEnvelope& other) = delete;
  MoveEnvelope(MoveEnvelope&& other) = default;
};
MoveEnvelope move_packet() { return MoveEnvelope(allocate_packet(true)); }
)",
                   "mut MoveEnvelope envelope = move_packet(); "
                   "AllocationPacket extracted = envelope.packet; switch "
                   "(std::move(extracted)) { "
                   "case AllocationPacket::held(region): unsafe { "
                   "release_pointer(region.address); } break; "
                   "case AllocationPacket::absent: break; }\n",
                   true);
  descriptorControls &=
      freshControl("fresh-consuming-receiver.gti", descriptor + R"(
class ConsumedEnvelope {
  mut Descriptor region;
public:
  ConsumedEnvelope(Descriptor region) : region(std::move(region)) {}
  Descriptor take() && { return std::move(this.region); }
};
)",
                   "ConsumedEnvelope envelope{fresh_descriptor()}; Descriptor "
                   "region = std::move(envelope).take(); unsafe { "
                   "release_pointer(region.address); }\n",
                   true);
  descriptorControls &= freshControl(
      "fresh-mutable-receiver-move.gti", descriptor + R"(
class MutableEnvelope {
  mut Descriptor region;
public:
  MutableEnvelope(Descriptor region) : region(std::move(region)) {}
  Descriptor take() mut { Descriptor old = std::move(this.region); this.region = Descriptor(nullptr); return old; }
};
)",
      "mut MutableEnvelope envelope{fresh_descriptor()}; Descriptor region = "
      "envelope.take(); unsafe { release_pointer(region.address); }\n",
      false);
  descriptorControls &=
      freshControl("fresh-consuming-incoming.gti", descriptor + R"(
mut void* incoming_region = nullptr;
class ConsumedEnvelope {
  mut Descriptor region;
public:
  ConsumedEnvelope(Descriptor region) : region(std::move(region)) {}
  Descriptor take() && { return std::move(this.region); }
};
)",
                   "ConsumedEnvelope envelope{Descriptor(incoming_region)}; "
                   "Descriptor region = std::move(envelope).take(); unsafe { "
                   "release_pointer(region.address); }\n",
                   false);
  descriptorControls &= freshControl(
      "fresh-nonmember-once.gti", "",
      "void* pointer = fresh_pointer(); unsafe { release_pointer(pointer); }\n",
      false, false, false, 1);
  descriptorControls &= freshControl(
      "fresh-mismatched-target.gti", "",
      "void* pointer = fresh_pointer(); unsafe { release_pointer(pointer); }\n",
      false, false, false, 3);
  descriptorControls &=
      freshControl("fresh-consuming-adapter.gti", descriptor + R"(
class ConsumedEnvelope {
  mut Descriptor region;
public:
  ConsumedEnvelope(Descriptor region) : region(std::move(region)) {}
  Descriptor take() && { return std::move(this.region); }
};
)",
                   "ConsumedEnvelope envelope{fresh_descriptor()}; Descriptor "
                   "region = std::move(envelope).take(); unsafe { "
                   "release_pointer(region.address); }\n",
                   false, false, false, 2);
  descriptorControls &=
      freshControl("fresh-constructor-once.gti", descriptor,
                   "Descriptor region{fresh_pointer()}; unsafe { "
                   "release_pointer(region.address); }\n",
                   false, false, false, 4);
  descriptorControls &=
      freshControl("fresh-null-descriptor.gti", descriptor + R"(
Descriptor nullable_descriptor(bool allocate) {
  if (allocate) { return fresh_descriptor(); }
  return Descriptor(nullptr);
}
)",
                   "Descriptor region = nullable_descriptor(false); unsafe { "
                   "release_pointer(region.address); }\n",
                   true);
  descriptorControls &=
      freshControl("fresh-pointer-cast.gti", "",
                   "void* address = fresh_pointer(); int32_t* typed = "
                   "std::typed_address<int32_t>(address); unsafe { "
                   "release_pointer(std::erase_address(typed)); }\n",
                   false);
  descriptorControls &= freshControl("fresh-terminal-failure.gti", R"(
void checked_scratch(bool fail) {
  void* pointer = fresh_pointer(); unsafe { release_pointer(pointer); }
  if (fail) { gti_internal::fail_inactive_error(); }
}
)",
                                     "checked_scratch(false);\n", true);
  descriptorControls &= freshControl("fresh-panic-effect.gti", R"(
void checked_scratch(bool fail) {
  void* pointer = fresh_pointer(); unsafe { release_pointer(pointer); }
  if (fail) { gti_internal::panic("opaque message capture"); }
}
)",
                                     "checked_scratch(false);\n", false);
  descriptorControls &= freshControl("fresh-failure-cleanup.gti", R"(
extern "C" { void failure_cleanup(); }
class FailureCleanup { public: FailureCleanup() {} ~FailureCleanup() { unsafe { failure_cleanup(); } } };
void checked_scratch(bool fail) {
  FailureCleanup cleanup{};
  void* pointer = fresh_pointer(); unsafe { release_pointer(pointer); }
  if (fail) { gti_internal::fail_inactive_error(); }
}
)",
                                     "checked_scratch(false);\n", false);
  descriptorControls &= freshControl("fresh-returned-reference-write.gti", R"(
mut int32_t& relay_reference(mut int32_t& value) {
  mut int32_t& returned = value;
  return returned;
}
void write_reference(mut int32_t& value) {
  void* pointer = fresh_pointer(); unsafe { release_pointer(pointer); }
  mut int32_t& returned = relay_reference(value);
  returned = int32_t(2147483647);
}
)",
                                     "", false, false, true);
  descriptorControls &= freshControl(
      "fresh-returned-reference-origin.gti", descriptor + R"(
class BorrowedDescriptor { public:
  Descriptor region;
  BorrowedDescriptor(Descriptor region) : region(region) {}
  Descriptor& borrow() { Descriptor& view = this.region; return view; }
};
)",
      "BorrowedDescriptor region{fresh_descriptor()}; Descriptor& borrowed = "
      "region.borrow(); unsafe { release_pointer(borrowed.address); }\n",
      false);
  descriptorControls &= freshControl("fresh-reference-callback.gti", R"(
extern "C" { void reference_callback(); }
class CallbackReference { int32_t value; public:
  CallbackReference(int32_t value) : value(value) {}
  int32_t& read() { unsafe { reference_callback(); } int32_t& result = this.value; return result; }
};
void callback_scratch() {
  void* pointer = fresh_pointer(); unsafe { release_pointer(pointer); }
  CallbackReference value{int32_t(7)}; int32_t result = value.read();
}
)",
                                     "callback_scratch();\n", false);
  const std::string mutableDescriptor = R"(
extern "C" { void* external_pointer(); }
void* unsafe_external_pointer() { unsafe { return external_pointer(); } }
class MutableDescriptor {
  mut void* address = nullptr;
public:
  MutableDescriptor(void* address) : address(address) {}
  void attach(void* address) mut { this.address = address; }
  void* take() mut {
    void* previous = this.address;
    this.address = nullptr;
    return previous;
  }
};
)";
  descriptorControls &= freshControl(
      "fresh-mutable-descriptor.gti", mutableDescriptor,
      "mut MutableDescriptor slot{nullptr}; slot.attach(fresh_pointer()); "
      "void* pointer = slot.take(); unsafe { release_pointer(pointer); } "
      "void* empty = slot.take(); unsafe { release_pointer(empty); }\n",
      true);
  descriptorControls &= freshControl(
      "fresh-mutable-descriptor-overwrite.gti", mutableDescriptor,
      "mut MutableDescriptor slot{fresh_pointer()}; "
      "slot = MutableDescriptor(unsafe_external_pointer()); "
      "void* pointer = slot.take(); unsafe { release_pointer(pointer); }\n",
      false);
  descriptorControls &= freshControl(
      "fresh-mutable-descriptor-incoming.gti", mutableDescriptor,
      "mut MutableDescriptor slot{nullptr}; "
      "slot.attach(unsafe_external_pointer()); "
      "void* pointer = slot.take(); unsafe { release_pointer(pointer); }\n",
      false);
  descriptorControls &= freshControl(
      "fresh-mutable-descriptor-alias.gti", mutableDescriptor + R"(
void mutate_descriptor(mut MutableDescriptor& slot) {
  slot.attach(unsafe_external_pointer());
}
)",
      "mut MutableDescriptor slot{fresh_pointer()}; mutate_descriptor(slot); "
      "void* pointer = slot.take(); unsafe { release_pointer(pointer); }\n",
      false);
  descriptorControls &= freshControl("fresh-mutable-descriptor-conditional.gti",
                                     mutableDescriptor + R"(
void conditional_descriptor(bool choose) {
  mut MutableDescriptor slot{fresh_pointer()};
  if (choose) { slot.attach(unsafe_external_pointer()); }
  void* pointer = slot.take();
  unsafe { release_pointer(pointer); }
}
)",
                                     "conditional_descriptor(false);\n", false);
  const std::string parameterDescriptor = mutableDescriptor + R"(
void fill_parameter(mut MutableDescriptor& slot, bool choose) {
  if (choose) { slot.attach(fresh_pointer()); }
}
void replace_parameter(mut MutableDescriptor& slot) {
  slot.attach(unsafe_external_pointer());
}
void ambiguous_parameters(mut MutableDescriptor& first, MutableDescriptor& second) {
  first.attach(fresh_pointer());
}
)";
  descriptorControls &= freshControl(
      "fresh-parameter-publication.gti", parameterDescriptor,
      "mut MutableDescriptor slot{nullptr}; fill_parameter(slot, true); "
      "void* pointer = slot.take(); unsafe { release_pointer(pointer); }\n",
      true);
  descriptorControls &= freshControl(
      "fresh-parameter-unwritten.gti", parameterDescriptor,
      "mut MutableDescriptor slot{nullptr}; fill_parameter(slot, false); "
      "void* pointer = slot.take(); unsafe { release_pointer(pointer); }\n",
      true);
  descriptorControls &= freshControl(
      "fresh-parameter-incoming.gti", parameterDescriptor,
      "mut MutableDescriptor slot{nullptr}; replace_parameter(slot); "
      "void* pointer = slot.take(); unsafe { release_pointer(pointer); }\n",
      false);
  descriptorControls &= freshControl(
      "fresh-parameter-alias-boundary.gti", parameterDescriptor,
      "mut MutableDescriptor slot{nullptr}; MutableDescriptor other{nullptr}; "
      "ambiguous_parameters(slot, other); void* pointer = slot.take(); "
      "unsafe { release_pointer(pointer); }\n",
      false);
  if (!descriptorControls)
    return 1;
  const auto sameReceiver = gti_test::analyzeTrustedPrivateMemoryFixture(
      "fresh-mutated-receiver-metadata.gti",
      "import \"../std/detail/memory_capabilities.gti\"; " +
          freshSource.substr(0, freshSource.find("int main")) +
          "int main() { return mutable_same_receiver_probe(); }");
  const auto sameReceiverAnalysis = analyzeFully(sameReceiver.mir);
  if (!sameReceiver.canGenerateCode() || !sameReceiverAnalysis.converged ||
      countDischarges(sameReceiver, sameReceiverAnalysis,
                      "mutable_same_receiver_probe") != 0) {
    std::cerr << "mutated receiver metadata was incorrectly retained\n";
    return 1;
  }
  const auto returnedWrite = gti_test::analyzeTrustedPrivateMemoryFixture(
      "returned-reference-write.gti",
      "import \"../std/detail/memory_capabilities.gti\"; " +
          freshSource.substr(0, freshSource.find("int main")) +
          "int main() { return mutated_reference_probe(); }");
  if (!returnedWrite.canGenerateCode()) {
    for (const auto &diagnostic : returnedWrite.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return 1;
  }
  const auto returnedWriteAnalysis = analyzeFully(returnedWrite.mir);
  if (!returnedWriteAnalysis.converged ||
      countDischarges(returnedWrite, returnedWriteAnalysis,
                      "mutated_reference_probe") != 0) {
    std::cerr << "returned mutable reference kept overwritten scalar fact\n";
    return 1;
  }
  const auto discharges = [&](const std::string &name) {
    return countDischarges(frontend, analysis, name);
  };
  std::ifstream endpointFile(root / "fixtures/optimizer_prefix_endpoints.gti");
  const std::string endpointSource{std::istreambuf_iterator<char>(endpointFile),
                                   {}};
  const auto endpoints = gti_test::analyzeTrustedPrivateMemoryFixture(
      "prefix-endpoints.gti", endpointSource);
  if (!endpoints.canGenerateCode()) {
    for (const auto &d : endpoints.diagnostics)
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  const auto selfTransfer = gti_test::analyzeTrustedPrivateMemoryFixture(
      "prefix-overlapping-carriers.gti",
      endpointSource.substr(
          0, endpointSource.find("uint64_t fresh_endpoint_positive")) +
          "int main() { mut Parcel value{uint64_t(4)}; value.send(value); "
          "return 0; }");
  bool rejectedOverlap = false;
  for (const auto &d : selfTransfer.diagnostics)
    rejectedOverlap |= d.code == "GTI-S2017";
  if (selfTransfer.canGenerateCode() || !rejectedOverlap) {
    std::cerr << "overlapping mutable carrier transfer lost its rejection\n";
    return 1;
  }
  const auto endpointAnalysis = analyzeFully(endpoints.mir);
  if (!endpointAnalysis.converged)
    return 1;
  std::ifstream crossFile(root / "fixtures/optimizer_prefix_cross_field.gti");
  const std::string crossSource{std::istreambuf_iterator<char>(crossFile), {}};
  const auto cross = gti_test::analyzeTrustedPrivateMemoryFixture(
      "prefix-cross-field.gti", crossSource);
  if (!cross.canGenerateCode()) {
    for (const auto &d : cross.diagnostics)
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  const auto crossAnalysis = analyzeFully(cross.mir);
  if (!crossAnalysis.converged ||
      countDischarges(cross, crossAnalysis, "cross_field_failure",
                      lang::MirOperation::Add) != 0) {
    std::cerr
        << "cross-field replay erased the nonzero source endpoint overflow\n";
    return 1;
  }
  if (countDischarges(endpoints, endpointAnalysis,
                      "reserved_endpoint_positive") != 1) {
    std::cerr << "completed reserve length postcondition was not replayed\n";
    return 1;
  }
  if (countDischarges(endpoints, endpointAnalysis,
                      "opaque_postcondition_negative") != 0 ||
      countDischarges(endpoints, endpointAnalysis,
                      "conditional_postcondition_negative") != 0) {
    std::cerr << "unproved opaque or conditional receiver mutation retained an "
                 "old value\n";
    return 1;
  }
  const auto cleanupStates = [&](const std::string &name) {
    std::pair<unsigned, unsigned> states{};
    for (const auto &function : endpoints.hir.functionInstances()) {
      if (!function.source || function.source->name().lexeme != name)
        continue;
      const auto *mir = endpoints.mir.findFunctionInstance(function.id);
      if (!mir)
        continue;
      for (const auto &block : mir->body.blocks)
        for (const auto &instruction : block.instructions) {
          if (instruction.kind != lang::MirInstructionKind::Drop ||
              instruction.lifecycle.size() != 1)
            continue;
          const auto &event = instruction.lifecycle.front();
          const auto *drop = mir->body.findDropObligation(event.source);
          if (!drop || drop->kind != lang::MirDropObligationKind::Binding ||
              !drop->dropType.destructor)
            continue;
          if (lang::mirDropFollowsDefiniteMove(mir->body, block, drop->id,
                                               instruction.id))
            ++states.first;
          else
            ++states.second;
        }
    }
    return states;
  };
  if (!cleanupStates("moved_cleanup_positive").first ||
      !cleanupStates("conditional_cleanup").second ||
      !cleanupStates("reinitialized_cleanup").second) {
    std::cerr << "moved/live cleanup profile controls were not exercised\n";
    return 1;
  }
  const auto empty = discharges("empty_endpoint_positive");
  const auto fresh =
      countDischarges(endpoints, endpointAnalysis, "fresh_endpoint_positive");
  const auto grown =
      countDischarges(endpoints, endpointAnalysis, "grown_endpoint_positive");
  const auto grownValue =
      countDischarges(endpoints, endpointAnalysis, "grown_value_control");
  const auto metadata = discharges("metadata_move_positive");
  const auto metadataCaptured = discharges("metadata_move_captured");
  const auto positive = discharges("transferred_borrow_positive");
  const auto view = discharges("view_borrow_positive");
  const auto replaced = discharges("replaced_base");
  const auto scalar =
      discharges("transferred_positive") + discharges("view_positive");
  const auto changed = discharges("changed_destination");
  const auto partial = discharges("partial_transfer");
  const auto failed = discharges("failing_transfer");
  if (empty != 1 || fresh != 1 || grown != 1 || grownValue != 0 ||
      metadata != 1 || metadataCaptured != 0 || positive != 1 || view != 1 ||
      changed != 0 || failed != 0 || replaced != 0 || partial != 0 ||
      scalar != 0) {
    std::cerr << "prefix relocation proof mismatch: successful=" << positive
              << " empty=" << empty << " fresh=" << fresh << " grown=" << grown
              << " grown-value=" << grownValue << " metadata=" << metadata
              << " captured=" << metadataCaptured << " raw-view=" << view
              << " replaced=" << replaced << " overwritten=" << changed
              << " scalar-getters=" << scalar << " partial=" << partial
              << " failed=" << failed << '\n';
    return 1;
  }
  const auto sums = gti_test::analyzeTrustedPrivateMemoryFixture(
      "passive-sum-transfer.gti", std::string(R"(
class Active { public: Active() {} ~Active() {} };
enum Passive { number(uint64_t value), flag(bool value) };
enum Owning { owned(std::unique_ptr<int32_t> value) };
enum Cleaned { active(Active value) };
Passive move_passive(Passive value) { return std::move(value); }
Owning move_owning(Owning value) { return std::move(value); }
Cleaned move_cleaned(Cleaned value) { return std::move(value); }
int main() {
  mut Passive p = move_passive(Passive::number(uint64_t(9)));
  mut Owning o = move_owning(Owning::owned(std::make_unique<int32_t>(int32_t(9))));
  mut Cleaned c = move_cleaned(Cleaned::active(Active()));
  return 0;
}
)"));
  if (!sums.canGenerateCode()) {
    for (const auto &d : sums.diagnostics)
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  std::size_t passiveTransfers = 0, activeRejections = 0;
  for (const auto &function : sums.hir.functionInstances()) {
    if (!function.source)
      continue;
    const auto name = function.source->name().lexeme;
    if (name != "move_passive" && name != "move_owning" &&
        name != "move_cleaned")
      continue;
    const auto *mir = sums.mir.findFunctionInstance(function.id);
    for (const auto &block : mir->body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.kind != lang::MirInstructionKind::Move ||
            instruction.info.type.kind != lang::SemanticType::Enum)
          continue;
        const bool structural =
            lang::isMirStructuralValueTransfer(sums.mir, instruction);
        if ((name == "move_passive") != structural) {
          std::cerr << "incorrect passive enum transfer classification: "
                    << name << '\n';
          return 1;
        }
        if (structural) {
          ++passiveTransfers;
          const auto effects = lang::effects(sums.mir, instruction);
          auto malformed = instruction;
          malformed.rawMemoryAccess = true;
          if (effects.invokesUserCode || effects.invokesRuntime ||
              effects.writesUnknownMemory || effects.removableWhenUnused ||
              lang::isMirStructuralValueTransfer(sums.mir, malformed))
            return 1;
        } else {
          ++activeRejections;
        }
      }
  }
  if (!passiveTransfers || activeRejections < 2) {
    std::cerr << "passive enum controls did not exercise all move shapes\n";
    return 1;
  }
  lang::FrontendOptions processOptions;
  processOptions.target.executionProfile = lang::ExecutionProfile::Concurrent;
  const auto process = gti_test::analyzeTrustedPrivateMemoryFixture(
      "process-scalar-profile.gti", std::string(R"(
import "../std/detail/memory_capabilities.gti";
import std.atomic;
extern "C" { void* ordinary_allocator(uint64_t bytes); void mutate_address(uint64_t* address); }
class ScalarBox { public: mut uint64_t value; mut int32_t status;
  ScalarBox() : value(9), status(9) {} };
uint64_t sealed_allocate(mut ScalarBox& box) {
  unsafe {
#if target.os == "windows"
    void* storage = gti_internal::runtime::gti_rt_aligned_malloc_v1(uint64_t(16), uint64_t(8));
    gti_internal::runtime::gti_rt_aligned_free_v1(storage);
#else
    void* storage = gti_internal::runtime::gti_rt_malloc_v1(uint64_t(16));
    gti_internal::runtime::gti_rt_posix_free_v1(storage);
#endif
  }
  return box.value * uint64_t(2);
}
uint64_t foreign_allocate(mut ScalarBox& box) {
  unsafe { void* ignored = ordinary_allocator(uint64_t(16)); }
  return box.value * uint64_t(2);
}
int32_t status_overlap(mut ScalarBox& box) {
  unsafe {
#if target.os == "windows"
    // Windows has no POSIX status-pointer adapter. Exercise the foreign
    // boundary here; the POSIX platforms own the status-overlap assertion.
    void* ignored = ordinary_allocator(uint64_t(16));
#else
    void* storage = gti_internal::runtime::gti_rt_posix_memalign_v1(
        uint64_t(16), uint64_t(8), &box.status);
    gti_internal::runtime::gti_rt_posix_free_v1(storage);
#endif
  }
  return box.status * int32_t(2);
}
class AllocatedShell { mut void* storage = nullptr; public:
  AllocatedShell() {
    std::layout shape = std::layout_of<uint64_t>();
    unsafe {
#if target.os == "windows"
      this.storage = gti_internal::runtime::gti_rt_aligned_malloc_v1(shape.bytes, shape.alignment);
#else
      this.storage = gti_internal::runtime::gti_rt_malloc_v1(shape.bytes);
#endif
    }
  }
  ~AllocatedShell() {
    unsafe {
#if target.os == "windows"
      gti_internal::runtime::gti_rt_aligned_free_v1(this.storage);
#else
      gti_internal::runtime::gti_rt_posix_free_v1(this.storage);
#endif
    }
  }
};
class ForeignShell { public:
  ForeignShell() { unsafe { void* ignored = ordinary_allocator(uint64_t(16)); } }
};
class ReplacingShell { public:
  ReplacingShell(mut ScalarBox& box) { box.value = uint64_t(18446744073709551615); }
};
uint64_t layout_preserves(mut ScalarBox& box) {
  std::layout descriptor = std::layout_of<ScalarBox>();
  return box.value * uint64_t(2);
}
class AddressPacket { public: uint64_t* address = nullptr;
  AddressPacket(uint64_t* address) : address(address) {}
};
uint64_t transport_preserves(mut ScalarBox& box, uint64_t* address) {
  AddressPacket packet{address};
  return box.value * uint64_t(2);
}
uint64_t transport_then_write(mut ScalarBox& box, uint64_t* address) {
  AddressPacket packet{address};
  unsafe { mutate_address(packet.address); }
  return box.value * uint64_t(2);
}
class NumericPacket { mut uint64_t value; public:
  NumericPacket(uint64_t value) : value(value) {}
  uint64_t take() && { return std::move(this.value); }
  uint64_t replace(mut ScalarBox& box) && {
    box.value = uint64_t(18446744073709551615);
    return std::move(this.value);
  }
};
class PointerPacket { mut uint64_t value; void* pointer = nullptr; public:
  PointerPacket() : value(9), pointer(nullptr) {}
  uint64_t take() && { return std::move(this.value); }
};
class WritingPointerPacket { uint64_t* pointer = nullptr; public:
  WritingPointerPacket(uint64_t* pointer) : pointer(pointer) {}
  void replace() && { unsafe { *this.pointer = uint64_t(18446744073709551615); } }
  uint64_t* release() && { return this.pointer; }
};
uint64_t prepared_pointer_write(mut ScalarBox& box) {
  unsafe {
    mut WritingPointerPacket packet{&box.value};
    std::move(packet).replace();
  }
  return box.value * uint64_t(2);
}
uint64_t prepared_pointer_escape(mut ScalarBox& box) {
  unsafe {
    mut WritingPointerPacket packet{&box.value};
    uint64_t* pointer = std::move(packet).release();
    mutate_address(pointer);
  }
  return box.value * uint64_t(2);
}
class CleanupPacket { mut uint64_t value; public:
  CleanupPacket() : value(9) {}
  uint64_t take() && { return std::move(this.value); }
  ~CleanupPacket() { unsafe { void* ignored = ordinary_allocator(uint64_t(16)); } }
};
uint64_t prepared_preserves(mut ScalarBox& box) {
  mut NumericPacket packet{uint64_t(9)};
  uint64_t value = std::move(packet).take();
  return box.value * uint64_t(2);
}
uint64_t prepared_argument_replaces(mut ScalarBox& box) {
  mut NumericPacket packet{uint64_t(9)};
  uint64_t value = std::move(packet).replace(box);
  return box.value * uint64_t(2);
}
uint64_t prepared_pointer(mut ScalarBox& box) {
  mut PointerPacket packet{};
  uint64_t value = std::move(packet).take();
  return box.value * uint64_t(2);
}
uint64_t prepared_cleanup(mut ScalarBox& box) {
  mut CleanupPacket packet{};
  uint64_t value = std::move(packet).take();
  return box.value * uint64_t(2);
}
enum ScalarChoice { value(uint64_t value), other(uint64_t value) };
uint64_t payload_preserves(mut ScalarBox& box) {
  mut ScalarChoice choice = ScalarChoice::value(uint64_t(7));
  switch (std::move(choice)) {
    case ScalarChoice::value(value): return box.value * uint64_t(2);
    case ScalarChoice::other(value): return box.value * uint64_t(2);
  }
}
uint64_t payload_replaces(mut ScalarBox& box) {
  mut ScalarChoice choice = ScalarChoice::value(uint64_t(7));
  switch (std::move(choice)) {
    case ScalarChoice::value(value):
      box.value = uint64_t(18446744073709551615);
      return box.value * uint64_t(2);
    case ScalarChoice::other(value):
      box.value = uint64_t(18446744073709551615);
      return box.value * uint64_t(2);
  }
}
uint64_t allocated_owner_preserves(mut ScalarBox& box) {
  mut std::detail::prefix_owner<uint64_t> storage{uint64_t(4)};
  return box.value * uint64_t(2);
}
uint64_t allocated_owner_synchronizes(mut ScalarBox& box) {
  mut std::detail::prefix_owner<uint64_t> storage{uint64_t(4)};
  std::atomic<uint64_t> signal{uint64_t(0)};
  uint64_t observed = signal.load(std::memory_order_acquire());
  return box.value * uint64_t(2);
}
uint64_t allocated_owner_opaque(mut ScalarBox& box) {
  mut std::detail::prefix_owner<uint64_t> storage{uint64_t(4)};
  unsafe { void* ignored = ordinary_allocator(uint64_t(16)); }
  return box.value * uint64_t(2);
}
uint64_t constructor_preserves(mut ScalarBox& box) {
  AllocatedShell storage{};
  return box.value * uint64_t(2);
}
uint64_t constructor_foreign(mut ScalarBox& box) {
  ForeignShell storage{};
  return box.value * uint64_t(2);
}
uint64_t constructor_replaces(mut ScalarBox& box) {
  ReplacingShell storage{box};
  return box.value * uint64_t(2);
}
int main() {
  mut ScalarBox first{}; uint64_t a = sealed_allocate(first);
  mut ScalarBox second{}; uint64_t b = foreign_allocate(second);
  mut ScalarBox third{}; int32_t c = status_overlap(third);
  mut ScalarBox layoutBox{}; uint64_t l = layout_preserves(layoutBox);
  mut ScalarBox transported{}; uint64_t t = transport_preserves(transported, nullptr);
  mut ScalarBox written{}; uint64_t w = transport_then_write(written, nullptr);
  mut ScalarBox seventh{}; uint64_t g = prepared_preserves(seventh);
  mut ScalarBox eighth{}; uint64_t h = prepared_argument_replaces(eighth);
  mut ScalarBox ninth{}; uint64_t i = prepared_pointer(ninth);
  mut ScalarBox tenth{}; uint64_t j = prepared_cleanup(tenth);
  mut ScalarBox pointerWrite{}; uint64_t pw = prepared_pointer_write(pointerWrite);
  mut ScalarBox pointerEscape{}; uint64_t pe = prepared_pointer_escape(pointerEscape);
  mut ScalarBox payload{}; uint64_t p = payload_preserves(payload);
  mut ScalarBox replacedPayload{}; uint64_t q = payload_replaces(replacedPayload);
  mut ScalarBox allocated{}; uint64_t ao = allocated_owner_preserves(allocated);
  mut ScalarBox synchronized{}; uint64_t as = allocated_owner_synchronizes(synchronized);
  mut ScalarBox opaque{}; uint64_t ax = allocated_owner_opaque(opaque);
  mut ScalarBox fourth{}; uint64_t d = constructor_preserves(fourth);
  mut ScalarBox fifth{}; uint64_t e = constructor_foreign(fifth);
  mut ScalarBox sixth{}; uint64_t f = constructor_replaces(sixth);
  return 0;
}
)"),
      processOptions);
  if (!process.canGenerateCode()) {
    for (const auto &diagnostic : process.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return 1;
  }
  const auto processAnalysis = analyzeFully(process.mir);
  const auto processProofs = [&](const std::string &name) {
    std::size_t count = 0;
    for (const auto &function : process.hir.functionInstances()) {
      if (!function.source || function.source->name().lexeme != name)
        continue;
      const auto *analysisBody = processAnalysis.find(
          {.kind = lang::MirBodyKind::Function, .owner = function.id});
      const auto *mir = process.mir.findFunctionInstance(function.id);
      if (!analysisBody || !mir)
        continue;
      for (const auto &proof : analysisBody->safety.proofs)
        for (const auto &block : mir->body.blocks)
          for (const auto &instruction : block.instructions)
            if (instruction.id == proof.instruction &&
                instruction.operation == lang::MirOperation::Multiply &&
                proof.discharge.family ==
                    lang::MirSafetyCheckFamily::ArithmeticOverflow)
              ++count;
    }
    return count;
  };
  if (!processAnalysis.converged || processProofs("sealed_allocate") != 1 ||
      processProofs("foreign_allocate") != 0 ||
      processProofs("status_overlap") != 0 ||
      processProofs("layout_preserves") != 1 ||
      processProofs("constructor_preserves") != 1 ||
      processProofs("allocated_owner_preserves") != 1 ||
      processProofs("allocated_owner_synchronizes") != 0 ||
      processProofs("allocated_owner_opaque") != 0 ||
      processProofs("constructor_foreign") != 0 ||
      processProofs("constructor_replaces") != 0 ||
      processProofs("prepared_preserves") != 1 ||
      processProofs("prepared_argument_replaces") != 0 ||
      processProofs("prepared_pointer") != 1 ||
      processProofs("prepared_pointer_write") != 0 ||
      processProofs("prepared_pointer_escape") != 0 ||
      processProofs("prepared_cleanup") != 0 ||
      processProofs("transport_preserves") != 1 ||
      processProofs("transport_then_write") != 0 ||
      processProofs("payload_preserves") != 2 ||
      processProofs("payload_replaces") != 0) {
    std::cerr << "process scalar profile: sealed="
              << processProofs("sealed_allocate")
              << " foreign=" << processProofs("foreign_allocate")
              << " owner=" << processProofs("allocated_owner_preserves")
              << " sync=" << processProofs("allocated_owner_synchronizes")
              << " opaque=" << processProofs("allocated_owner_opaque")
              << " pointer=" << processProofs("prepared_pointer")
              << " pointer-write=" << processProofs("prepared_pointer_write")
              << " pointer-escape=" << processProofs("prepared_pointer_escape")
              << " payload=" << processProofs("payload_preserves")
              << " payload-replaced=" << processProofs("payload_replaces")
              << " status=" << processProofs("status_overlap") << '\n';
    return 1;
  }
  std::ifstream concurrentFile(
      root / "fixtures/optimizer_prefix_receiver_concurrent.gti");
  std::string concurrentSource{std::istreambuf_iterator<char>(concurrentFile),
                               {}};
  std::ifstream queryFile(root / "fixtures/optimizer_prefix_query_probe.gti");
  std::string querySource{std::istreambuf_iterator<char>(queryFile), {}};
  const auto replaceText = [](std::string &text, const std::string &from,
                              const std::string &to) {
    const auto where = text.find(from);
    if (where == std::string::npos)
      return false;
    text.replace(where, from.size(), to);
    return true;
  };
  if (!replaceText(concurrentSource, "import std.prefix_query_probe;", "") ||
      !replaceText(querySource, "export module prefix_query_probe;", "") ||
      !replaceText(querySource, "export int repeated_alignment",
                   "int repeated_alignment") ||
      !replaceText(querySource, "\"detail/memory_capabilities.gti\"",
                   "\"../std/detail/memory_capabilities.gti\"")) {
    std::cerr << "repeated-observation fixture assembly changed\n";
    return 1;
  }
  const auto repeated = gti_test::analyzeTrustedPrivateMemoryFixture(
      "repeated-observations.gti", querySource + concurrentSource,
      processOptions);
  if (!repeated.canGenerateCode()) {
    for (const auto &diagnostic : repeated.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return 1;
  }
  const auto repeatedAnalysis = analyzeFully(repeated.mir);
  if (countDischarges(repeated, repeatedAnalysis,
                      "synchronized_receiver_postcondition") != 0) {
    std::cerr << "synchronizing receiver call synthesized an unproved "
                 "postcondition\n";
    return 1;
  }
  unsigned checkedAdds = 0;
  unsigned dischargedAdds = 0;
  bool atomicLoad = false, alignmentQuery = false;
  for (const auto &function : repeated.hir.functionInstances()) {
    const auto *mir = repeated.mir.findFunctionInstance(function.id);
    if (!mir)
      continue;
    for (const auto &block : mir->body.blocks)
      for (const auto &instruction : block.instructions) {
        atomicLoad |= instruction.synchronization.kind ==
                      lang::SynchronizationOperationKind::AtomicLoad;
        if (instruction.functionTarget)
          if (const auto *target = repeated.mir.findFunctionInstance(
                  *instruction.functionTarget))
            alignmentQuery |=
                target->processMemoryOperation ==
                lang::ProcessMemoryRuntimeOperation::AddressIsAligned;
        if (!function.source ||
            (function.source->name().lexeme != "repeated_atomic" &&
             function.source->name().lexeme != "repeated_alignment") ||
            instruction.operation != lang::MirOperation::Add)
          continue;
        const auto isMaximum = [&](const auto &self,
                                   const lang::MirOperand &operand,
                                   unsigned remaining) -> bool {
          if (!remaining)
            return false;
          if (operand.literal)
            if (const auto *value =
                    std::get_if<std::uint64_t>(&*operand.literal))
              return *value == 2147483647;
          if (operand.kind != lang::MirOperandKind::Value)
            return false;
          for (const auto &defBlock : mir->body.blocks)
            for (const auto &definition : defBlock.instructions)
              if (definition.result == operand.value) {
                if (definition.literal)
                  if (const auto *value =
                          std::get_if<std::uint64_t>(&*definition.literal))
                    return *value == 2147483647;
                if (definition.operands.size() == 1 &&
                    (definition.operation == lang::MirOperation::Convert ||
                     definition.operation == lang::MirOperation::Identity ||
                     definition.intrinsic ==
                         lang::IntrinsicKind::NumericAliasConversion ||
                     definition.intrinsic ==
                         lang::IntrinsicKind::NumericTypeParameterConversion))
                  return self(self, definition.operands.front(), remaining - 1);
              }
          return false;
        };
        if (instruction.operands.size() != 2 ||
            !isMaximum(isMaximum, instruction.operands.back(), 4))
          continue; // The loop's increment is unrelated to the observation.
        ++checkedAdds;
        if (const auto *summary = repeatedAnalysis.find(
                {.kind = lang::MirBodyKind::Function, .owner = function.id}))
          for (const auto &proof : summary->safety.proofs)
            dischargedAdds +=
                proof.instruction == instruction.id &&
                proof.discharge.family ==
                    lang::MirSafetyCheckFamily::ArithmeticOverflow;
      }
  }
  if (!repeatedAnalysis.converged || checkedAdds != 2 || dischargedAdds ||
      !atomicLoad || !alignmentQuery) {
    std::cerr << "repeated observation checks: adds=" << checkedAdds
              << " discharged=" << dischargedAdds << " atomic=" << atomicLoad
              << " query=" << alignmentQuery << '\n';
    return 1;
  }
  return 0;
}
