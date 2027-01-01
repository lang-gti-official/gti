#include "silent_lifecycle.h"

#include <algorithm>

namespace lang::mir_detail {

std::string_view silentLifecycle(const MirProgram &mir,
                                 const std::vector<MirStorageSummary> &rows,
                                 std::size_t id, HirClassInstanceId owner,
                                 const MirBody &body,
                                 const std::set<SymbolId> &constants) {
  const auto *type = mir.findClassInstance(owner);
  if (!id || id > rows.size() || !type || rows[id - 1].unknown)
    return "the globals it uses are not known";
  const auto &row = rows[id - 1];
  if (row.requiresClassInventory)
    return "it depends on every class that has an interface";
  if (row.requiresSourceForCallbackStorage)
    return "it depends on what a callback uses";
  if (type->traits.containsBorrowedState)
    return "its object can hold a borrow";
  if (type->unionLayout)
    return "its class is a union";
  if (!std::ranges::all_of(row.accesses, [&](const auto &access) {
        return access.access == AccessMode::ReadOnly &&
               !access.destructiveTransfer && constants.contains(access.symbol);
      }))
    return "it uses a global";
  if (std::ranges::any_of(body.blocks, [](const auto &block) {
        return std::ranges::any_of(
            block.instructions, [](const auto &instruction) {
              return instruction.functionPointerFunctionTarget ||
                     instruction.functionPointerLambdaTarget ||
                     instruction.nativeCallbackAdapter ||
                     instruction.threadTaskAdapter;
            });
      }))
    return "it forms a callback";
  return {};
}

std::string_view silentConstructor(const MirProgram &mir,
                                   const std::vector<MirStorageSummary> &rows,
                                   const MirConstructorInstance &constructor,
                                   const std::set<SymbolId> &constants) {
  if (constructor.dispatchState)
    return "it sets up virtual calls";
  if (std::ranges::any_of(constructor.parameterTypes, [](const auto &type) {
        return type.kind == SemanticType::Lambda ||
               type.kind == SemanticType::FunctionItem;
      }))
    return "it takes a lambda or function";
  // A constructor that stores a formal's text in a field, or builds a value
  // that can carry text (its copy and move included): a client verifies text
  // relays against its field initializers, so it stays a source body there.
  if (constructorStoresTextInputs(mir, constructor))
    return "it stores an argument's text";
  return silentLifecycle(mir, rows, constructor.id, constructor.owner,
                         constructor.body, constants);
}

std::string_view silentDestructor(const MirProgram &mir,
                                  const std::vector<MirStorageSummary> &rows,
                                  const MirDestructorInstance &destructor,
                                  const std::set<SymbolId> &constants) {
  if (destructor.dispatchState)
    return "it sets up virtual calls";
  return silentLifecycle(mir, rows, destructor.id, destructor.owner,
                         destructor.body, constants);
}

} // namespace lang::mir_detail
