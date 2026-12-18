#include "mir_lowering_schedule.h"
#include "gti/mir_effects.h"
#include "mir_carrier_flow.h"

#include <algorithm>
#include <map>
#include <ranges>

namespace lang::mir_detail {
namespace {
using Kind = MirBodyKind;
using Index = std::size_t;

struct Node {
  MirBodyAddress address;
  const HirBody *source;
  std::vector<Index> callees;
  std::vector<Index> callers;
};

// Iterative Kosaraju. A long chain of user functions must not consume the
// host stack. Finishing on the reverse graph gives callee-first components.
std::vector<LoweringLevel> order(const std::vector<Node> &nodes) {
  std::vector<Index> finish;
  std::vector<bool> seen(nodes.size());
  std::vector<std::pair<Index, Index>> stack;
  for (Index root = 0; root < nodes.size(); ++root) {
    if (seen[root])
      continue;
    seen[root] = true;
    stack.emplace_back(root, 0);
    while (!stack.empty()) {
      auto &[id, next] = stack.back();
      const auto &edges = nodes[id].callers;
      if (next == edges.size()) {
        finish.push_back(id);
        stack.pop_back();
      } else {
        const auto child = edges[next++];
        if (!seen[child]) {
          seen[child] = true;
          stack.emplace_back(child, 0);
        }
      }
    }
  }
  std::vector<LoweringLevel> result;
  std::vector<Index> level(nodes.size());
  std::vector<Index> members;
  for (auto root : finish | std::views::reverse) {
    if (!seen[root])
      continue;
    members.assign(1, root);
    seen[root] = false;
    Index depth = 0;
    bool cycle = false;
    for (Index i = 0; i < members.size(); ++i) {
      auto id = members[i];
      for (auto callee : nodes[id].callees) {
        if (seen[callee]) {
          seen[callee] = false;
          members.push_back(callee);
        } else if (level[callee]) {
          depth = std::max(depth, level[callee]);
        } else {
          cycle = true;
        }
      }
    }
    if (result.size() <= depth)
      result.resize(depth + 1);
    auto &out = cycle || members.size() > 1
                    ? result[depth].cycles.emplace_back()
                    : result[depth].singletons;
    for (auto id : members) {
      level[id] = depth + 1;
      out.push_back(nodes[id].address);
    }
  }
  return result;
}
} // namespace

std::vector<LoweringLevel> loweringSchedule(const HirProgram &source,
                                            const MirProgram &signatures) {
  std::vector<Node> nodes;
  using Key = std::pair<Kind, Index>;
  std::map<Key, Index> ids;
  auto add = [&](Kind kind, Index owner, const HirBody &body) {
    ids.emplace(Key{kind, owner}, nodes.size());
    nodes.push_back({{kind, owner}, &body, {}, {}});
  };
  for (const auto &cl : source.classInstances()) {
    add(Kind::FieldInitializers, cl.id, cl.fieldInitializers);
    add(Kind::StaticFieldInitializers, cl.id, cl.staticFieldInitializers);
  }
  for (const auto &fn : source.functionInstances())
    add(Kind::Function, fn.id, fn.body);
  for (const auto &ctor : source.constructorInstances())
    add(Kind::Constructor, ctor.id, ctor.body);
  for (const auto &dtor : source.destructorInstances())
    add(Kind::Destructor, dtor.id, dtor.body);
  for (const auto &lambda : source.lambdaInstances())
    add(Kind::Lambda, lambda.id, lambda.body);
  MirCarrierAnalysis analysis(signatures);
  MirCarrierAnalysisScope scope(analysis);
  // Bodies name few distinct value types; derive each cleanup once.
  MirCleanupRecipes recipes(signatures);
  for (Index id = 0; id < nodes.size(); ++id) {
    auto &node = nodes[id];
    auto edge = [&](Kind kind, Index target) {
      auto it = ids.find({kind, target});
      if (it != ids.end())
        node.callees.push_back(it->second);
    };
    auto type = [&](const SemanticType &value) {
      const SemanticType *t = &value;
      while ((t->kind == SemanticType::Array ||
              t->kind == SemanticType::Reference) &&
             t->arguments.size() == 1)
        t = &t->arguments.front();
      if (t->kind == SemanticType::Class) {
        if (auto *cl =
                findMirClassByType(signatures, *t, MirClassTypeMatch::Unique)) {
          if (cl->destructor)
            edge(Kind::Destructor, *cl->destructor);
          const auto &owner = source.classInstances()[cl->id - 1];
          if (!owner.fieldInitializers.values.empty())
            edge(Kind::FieldInitializers, cl->id);
          if (!owner.staticFieldInitializers.values.empty())
            edge(Kind::StaticFieldInitializers, cl->id);
        }
      }
      // Cleanup may reach a destructor through any aggregate, including
      // payload enums, closure captures and nested owners. Ask the same
      // recipe used by verification rather than filtering the outer kind.
      if (const auto &cleanup = recipes(*t))
        for (auto target : mirDropDestructorTargets(*cleanup))
          edge(Kind::Destructor, target);
    };
    for (const auto &value : node.source->values) {
      if (value.functionTarget)
        edge(Kind::Function, *value.functionTarget);
      if (value.constructorTarget)
        edge(Kind::Constructor, *value.constructorTarget);
      if (value.lambdaTarget)
        edge(Kind::Lambda, *value.lambdaTarget);
      if (value.functionPointerFunctionTarget)
        edge(Kind::Function, *value.functionPointerFunctionTarget);
      if (value.functionPointerLambdaTarget)
        edge(Kind::Lambda, *value.functionPointerLambdaTarget);
      if (value.intrinsic != IntrinsicKind::None) {
        // Element removal invokes the destructor of the stored value,
        // even when the pointer or optional storage itself has no drop.
        if ((value.intrinsic == IntrinsicKind::ObjectDestroy ||
             value.intrinsic == IntrinsicKind::OptionalStorageReset) &&
            !value.operands.empty()) {
          if (const auto *input =
                  node.source->findValue(value.operands.front())) {
            const auto &parameter = input->info.type;
            const auto &storage = parameter.kind == SemanticType::Reference &&
                                          parameter.arguments.size() == 1
                                      ? parameter.arguments.front()
                                      : parameter;
            if (storage.arguments.size() == 1)
              type(storage.arguments.front());
          }
        }
        type(value.info.type);
        for (auto operand : value.operands)
          if (const auto *input = node.source->findValue(operand))
            type(input->info.type);
      }
    }
    for (const auto &drop : node.source->dropObligations) {
      if (drop.dropType.destructor)
        edge(Kind::Destructor, *drop.dropType.destructor);
      type(drop.dropType.type);
    }
    if (node.address.kind == Kind::Constructor) {
      const auto &ctor = source.constructorInstances()[node.address.owner - 1];
      edge(Kind::FieldInitializers, ctor.owner);
      edge(Kind::StaticFieldInitializers, ctor.owner);
      for (const auto &init : ctor.initializers)
        if (init.constructorTarget)
          edge(Kind::Constructor, *init.constructorTarget);
    }
    std::sort(node.callees.begin(), node.callees.end());
    node.callees.erase(std::unique(node.callees.begin(), node.callees.end()),
                       node.callees.end());
    for (auto callee : node.callees)
      nodes[callee].callers.push_back(id);
  }
  return order(nodes);
}
} // namespace lang::mir_detail
