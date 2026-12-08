#include "optimized_units.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SetVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/ProfDataUtils.h>
#include <llvm/Support/xxhash.h>

#include <algorithm>
#include <deque>
#include <stdexcept>
#include <tuple>

namespace lang::native_llvm {
namespace {

// Roughly what is left of a lowered body once its locals are in registers,
// apart from what only runs when it fails.
unsigned remainingWork(const llvm::Function &function) {
  unsigned count = 0;
  llvm::SmallPtrSet<const llvm::BasicBlock *, 32> seen;
  llvm::SmallVector<const llvm::BasicBlock *, 32> pending{
      &function.getEntryBlock()};
  while (!pending.empty()) {
    const auto *block = pending.pop_back_val();
    if (!seen.insert(block).second)
      continue;
    for (const auto &instruction : *block) {
      if (llvm::isa<llvm::AllocaInst, llvm::DbgInfoIntrinsic>(instruction))
        continue;
      if (const auto *intrinsic =
              llvm::dyn_cast<llvm::IntrinsicInst>(&instruction);
          intrinsic && intrinsic->isLifetimeStartOrEnd())
        continue;
      if (const auto *pointer = llvm::getLoadStorePointerOperand(&instruction);
          pointer && llvm::isa<llvm::AllocaInst>(pointer))
        continue;
      if (instruction.isTerminator() && instruction.getNumSuccessors() == 1)
        continue;
      ++count;
    }
    std::uint64_t likely = 0, unlikely = 0;
    const auto *end = block->getTerminator();
    const bool weighted = llvm::extractBranchWeights(*end, likely, unlikely);
    for (unsigned i = 0; i < end->getNumSuccessors(); ++i)
      if (!weighted ||
          (i == 0 ? likely : unlikely) * 100 >= (i == 0 ? unlikely : likely))
        pending.push_back(end->getSuccessor(i));
  }
  return count;
}

// A copy may do this much. A hot loop only keeps a container in registers when
// LLVM can see all that happens to it, which here includes growing it. Other
// code gets a quarter, and half as much is copied on its account.
constexpr unsigned sharedWork = 200;

bool availableValue(const llvm::GlobalVariable &global) {
  return global.isConstant() && global.hasDefinitiveInitializer() &&
         !global.isThreadLocal() && !global.hasSection() &&
         !global.getName().starts_with("gti.failure.") &&
         global.getDataLayout().getTypeAllocSize(global.getValueType()) <= 1024;
}

// The globals a definition refers to, in order, each once.
llvm::SmallVector<const llvm::GlobalValue *, 8>
references(const llvm::GlobalValue &value) {
  llvm::SetVector<const llvm::GlobalValue *,
                  llvm::SmallVector<const llvm::GlobalValue *, 8>>
      found;
  llvm::SmallPtrSet<const llvm::Constant *, 16> seen;
  llvm::SmallVector<const llvm::Constant *, 16> pending;
  const auto drain = [&] {
    while (!pending.empty()) {
      const auto *constant = pending.pop_back_val();
      if (const auto *global = llvm::dyn_cast<llvm::GlobalValue>(constant)) {
        found.insert(global);
        continue;
      }
      if (llvm::isa<llvm::ConstantData>(constant) ||
          !seen.insert(constant).second)
        continue;
      for (const auto &operand : llvm::reverse(constant->operands()))
        if (const auto *inner = llvm::dyn_cast<llvm::Constant>(operand))
          pending.push_back(inner);
    }
  };
  if (const auto *function = llvm::dyn_cast<llvm::Function>(&value)) {
    if (function->hasPersonalityFn())
      pending.push_back(function->getPersonalityFn());
    drain();
    for (const auto &block : *function)
      for (const auto &instruction : block)
        for (const auto &operand : instruction.operands())
          if (const auto *constant = llvm::dyn_cast<llvm::Constant>(operand)) {
            pending.push_back(constant);
            drain();
          }
  } else if (const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(&value);
             global && global->hasInitializer()) {
    pending.push_back(global->getInitializer());
    drain();
  }
  return found.takeVector();
}

constexpr llvm::StringLiteral failureArtifact = "gti.failure.artifact";

// Each place where a function names a source location that the program
// numbers, which is a number and then the table it belongs to.
void visitFailureSites(
    llvm::Function &function, const llvm::GlobalVariable *artifact,
    llvm::function_ref<void(llvm::CallBase &, unsigned, unsigned)> visit) {
  if (!artifact)
    return;
  for (auto &block : function)
    for (auto &instruction : block)
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
        for (unsigned i = 1; i < call->arg_size(); ++i)
          if (call->getArgOperand(i) == artifact)
            if (const auto *site = llvm::dyn_cast<llvm::ConstantInt>(
                    call->getArgOperand(i - 1));
                site && site->getBitWidth() == 32 && !site->isZero())
              visit(*call, i, static_cast<unsigned>(site->getZExtValue()));
}

// A name for each function the compiler generated, from what it does rather
// than from how many it generated before. Functions that do the same may be
// given each other's name.
void nameGeneratedFunctions(llvm::Module &module, UnitHomes home) {
  llvm::DenseMap<const llvm::GlobalValue *, std::uint64_t> digests;
  std::vector<llvm::Function *> generated;
  for (auto &function : module)
    if (!function.isDeclaration() && function.hasLocalLinkage() &&
        !home(function).unit) {
      generated.push_back(&function);
      digests[&function] = 0;
    }
  // Each round tells apart functions that differ one call further away.
  for (unsigned round = 0; round < 4; ++round) {
    auto next = digests;
    for (auto *function : generated) {
      llvm::SmallVector<std::uint64_t, 256> words;
      llvm::DenseMap<const llvm::Value *, unsigned> locals;
      const auto constant = [&](const auto &self,
                                const llvm::Constant *value) -> void {
        if (const auto *global = llvm::dyn_cast<llvm::GlobalValue>(value)) {
          const auto found = digests.find(global);
          words.push_back(found != digests.end()
                              ? found->second
                              : llvm::xxh3_64bits(global->getName()));
        } else if (const auto *number =
                       llvm::dyn_cast<llvm::ConstantInt>(value)) {
          words.push_back(number->getBitWidth());
          words.push_back(number->getValue().getRawData()[0]);
        } else {
          words.push_back(value->getValueID());
          for (const auto &operand : value->operands())
            if (const auto *inner = llvm::dyn_cast<llvm::Constant>(operand))
              self(self, inner);
        }
      };
      for (const auto &argument : function->args())
        locals.try_emplace(&argument, locals.size());
      for (const auto &block : *function) {
        locals.try_emplace(&block, locals.size());
        for (const auto &instruction : block)
          locals.try_emplace(&instruction, locals.size());
      }
      for (const auto &block : *function)
        for (const auto &instruction : block) {
          words.push_back(instruction.getOpcode());
          if (const auto *gep =
                  llvm::dyn_cast<llvm::GetElementPtrInst>(&instruction)) {
            if (const auto *structure = llvm::dyn_cast<llvm::StructType>(
                    gep->getSourceElementType());
                structure && structure->hasName())
              words.push_back(llvm::xxh3_64bits(structure->getName()));
          }
          for (const auto &operand : instruction.operands())
            if (const auto *value = llvm::dyn_cast<llvm::Constant>(operand))
              constant(constant, value);
            else
              words.push_back(locals.lookup(operand));
        }
      next[function] = llvm::xxh3_64bits(
          llvm::ArrayRef(reinterpret_cast<const std::uint8_t *>(words.data()),
                         words.size() * sizeof(words[0])));
    }
    digests = std::move(next);
  }
  llvm::DenseMap<std::uint64_t, unsigned> same;
  for (auto *function : generated) {
    const auto digest = digests.lookup(function);
    function->setName("gti.generated." + llvm::utohexstr(digest) + "." +
                      llvm::Twine(same[digest]++));
  }
}

} // namespace

OptimizedUnits::OptimizedUnits(llvm::Module &module, unsigned units,
                               UnitHomes home)
    : contents_(units) {
  struct Definition {
    std::optional<unsigned> owner; // Absent when only copies exist.
    bool priv = false;
    bool identity = false;
    bool shared = false;
    bool application = false;
    bool exported = false;
    unsigned work = 0;
    llvm::SmallVector<const llvm::GlobalValue *, 8> references;
  };
  llvm::MapVector<const llvm::GlobalValue *, Definition> definitions;
  for (auto &value : module.global_values()) {
    if (value.isDeclaration())
      continue;
    const auto place = home(value);
    Definition row{place.unit, value.hasLocalLinkage(), place.identity,
                   place.shared, place.application};
    if (const auto *function = llvm::dyn_cast<llvm::Function>(&value)) {
      row.work = remainingWork(*function);
      if (function->hasComdat() || function->hasPersonalityFn())
        row.work = ~0u;
      if (function->hasFnAttribute(llvm::Attribute::AlwaysInline))
        row.work = 0;
    }
    row.references = references(value);
    definitions.insert({&value, std::move(row)});
  }
  nameGeneratedFunctions(module, home);
  for (auto &value : module.global_values())
    if (!value.hasName())
      value.setName("gti.unnamed");
  for (const auto &[value, row] : definitions)
    if (row.priv)
      hidden_.insert(value->getName());
  // Generated code goes with what it was generated for.
  for (auto &[value, row] : definitions) {
    if (row.owner || !llvm::isa<llvm::Function>(value))
      continue;
    llvm::SmallPtrSet<const llvm::GlobalValue *, 16> seen{value};
    llvm::SmallVector<const llvm::GlobalValue *, 16> pending{value};
    std::optional<unsigned> best;
    while (!pending.empty())
      for (const auto *next :
           definitions.find(pending.pop_back_val())->second.references) {
        const auto found = definitions.find(next);
        if (found == definitions.end() || !llvm::isa<llvm::Function>(next) ||
            !seen.insert(next).second)
          continue;
        if (const auto unit = home(*next).unit)
          best = std::min(best.value_or(*unit), *unit);
        else
          pending.push_back(next);
      }
    row.owner = best;
    if (!row.owner && (row.identity || !row.priv))
      row.owner = 0;
  }
  std::vector<std::vector<const llvm::GlobalValue *>> owned(units);
  std::vector<char> application(units);
  for (const auto &[value, row] : definitions)
    if (row.owner) {
      owned.at(*row.owner).push_back(value);
      application[*row.owner] |= row.application;
    }
  // Source order, which an edit elsewhere does not change.
  const auto order = [](const llvm::GlobalValue *value) {
    llvm::StringRef path;
    unsigned long long start = 0;
    if (const auto *function = llvm::dyn_cast<llvm::Function>(value))
      if (const auto *source = function->getMetadata("gti.source")) {
        path = llvm::cast<llvm::MDString>(source->getOperand(0))->getString();
        (void)llvm::cast<llvm::MDString>(source->getOperand(1))
            ->getString()
            .getAsInteger(10, start);
      }
    return std::tuple(llvm::isa<llvm::Function>(value), path, start,
                      value->getName());
  };
  for (auto &unit : owned)
    std::ranges::sort(unit, {}, order);
  struct Held {
    Role role;
    unsigned limit;
  };
  std::vector<llvm::MapVector<const llvm::GlobalValue *, Held>> contents(units);
  for (unsigned unit = 0; unit < units; ++unit) {
    auto &held = contents[unit];
    std::deque<const llvm::GlobalValue *> pending;
    for (const auto *value : owned[unit]) {
      held.insert({value, {Role::Owned, sharedWork}});
      pending.push_back(value);
    }
    while (!pending.empty()) {
      const auto *value = pending.front();
      pending.pop_front();
      const auto limit = held.find(value)->second.limit;
      for (const auto *next : definitions.find(value)->second.references) {
        const auto found = definitions.find(next);
        if (found == definitions.end() || found->second.owner == unit)
          continue;
        const auto &target = found->second;
        if (target.application && !application[unit])
          continue;
        Held add{target.owner && (target.identity || !target.priv ||
                                  !llvm::isa<llvm::Function>(next) ||
                                  (application[unit] && !target.application &&
                                   !application[*target.owner]))
                     ? Role::Available
                     : Role::Copied,
                 limit};
        if (llvm::isa<llvm::Function>(next)) {
          if (target.owner && target.work > limit / (target.shared ? 1 : 4))
            continue;
          if (!target.shared)
            add.limit = limit / 2;
        } else if (target.owner &&
                   !availableValue(*llvm::cast<llvm::GlobalVariable>(next))) {
          continue;
        }
        const auto [at, added] = held.insert({next, add});
        if (!added) {
          if (at->second.limit >= add.limit)
            continue;
          at->second.limit = add.limit;
        }
        pending.push_back(next);
      }
    }
    for (const auto &[value, entry] : held)
      for (const auto *next : definitions.find(value)->second.references)
        if (const auto found = definitions.find(next);
            found != definitions.end() && found->second.owner &&
            found->second.owner != unit) {
          const auto copy = held.find(next);
          if (copy == held.end() || copy->second.role == Role::Available)
            found->second.exported = true;
        }
  }
  // An application that starts to use more of a library leaves it as it was.
  if (llvm::is_contained(application, 1))
    for (auto &[value, row] : definitions)
      if (row.owner && row.shared && !application[*row.owner] &&
          llvm::isa<llvm::Function>(value))
        row.exported = true;
  for (unsigned unit = 0; unit < units; ++unit) {
    auto &output = contents_[unit];
    output.application = application[unit];
    for (const auto &[value, entry] : contents[unit]) {
      const auto &row = definitions.find(value)->second;
      output.entries.push_back(
          {value->getName().str(), entry.role, row.priv && !row.exported});
      if (const auto *function = llvm::dyn_cast<llvm::Function>(value))
        output.instructions += function->getInstructionCount();
    }
  }
  // A unit numbers the source locations of its own failures, so that one more
  // of them elsewhere does not change it.
  auto *artifact = module.getNamedGlobal(failureArtifact);
  if (!artifact || !artifact->hasInitializer())
    return;
  auto *record =
      llvm::dyn_cast<llvm::ConstantStruct>(artifact->getInitializer());
  constexpr unsigned sitesField = 3, countField = 4;
  const auto *table =
      record
          ? llvm::dyn_cast<llvm::GlobalVariable>(record->getOperand(sitesField))
          : nullptr;
  if (!table || !table->hasInitializer())
    return;
  const auto *sites = table->getInitializer();
  for (unsigned unit = 0; unit < units; ++unit) {
    auto &numbers = contents_[unit].sites;
    std::vector<llvm::Constant *> rows;
    for (const auto &[value, entry] : contents[unit])
      if (const auto *function = llvm::dyn_cast<llvm::Function>(value))
        visitFailureSites(
            *const_cast<llvm::Function *>(function), artifact,
            [&](llvm::CallBase &, unsigned, unsigned site) {
              if (numbers.try_emplace(site, rows.size() + 1).second)
                rows.push_back(sites->getAggregateElement(site - 1));
            });
    if (rows.empty())
      continue;
    const auto add = [&](llvm::Constant *value, const llvm::Twine &name,
                         bool internal) {
      auto *global = new llvm::GlobalVariable(module, value->getType(), true,
                                              llvm::GlobalValue::PrivateLinkage,
                                              value, name);
      hidden_.insert(global->getName());
      contents_[0].entries.push_back(
          {global->getName().str(), Role::Owned, internal});
      return global;
    };
    auto *type = llvm::ArrayType::get(rows.front()->getType(), rows.size());
    llvm::SmallVector<llvm::Constant *, 8> fields;
    for (const auto &field : record->operands())
      fields.push_back(llvm::cast<llvm::Constant>(field));
    fields[sitesField] = add(llvm::ConstantArray::get(type, rows),
                             "gti.failure.sites." + llvm::Twine(unit), true);
    fields[countField] =
        llvm::ConstantInt::get(fields[countField]->getType(), rows.size());
    contents_[unit].artifact =
        add(llvm::ConstantStruct::get(record->getType(), fields),
            failureArtifact + "." + llvm::Twine(unit), false)
            ->getName()
            .str();
  }
}

std::unique_ptr<llvm::Module> OptimizedUnits::load(llvm::StringRef bitcode,
                                                   llvm::LLVMContext &context,
                                                   unsigned unit) const {
  auto loaded = llvm::getLazyBitcodeModule(
      llvm::MemoryBufferRef(bitcode, "unit"), context);
  if (!loaded)
    throw std::runtime_error(llvm::toString(loaded.takeError()));
  auto &part = **loaded;
  part.setSourceFileName("unit");
  llvm::DenseMap<const llvm::GlobalValue *, const Entry *> held;
  std::vector<llvm::GlobalValue *> order;
  for (const auto &entry : contents_[unit].entries) {
    auto *value = part.getNamedValue(entry.name);
    if (!value)
      throw std::logic_error("LLVM unit lost a definition");
    held.try_emplace(value, &entry);
    order.push_back(value);
  }
  for (auto &value : part.global_values()) {
    const auto found = held.find(&value);
    if (found == held.end()) {
      if (value.isDeclaration())
        continue;
      if (auto *function = llvm::dyn_cast<llvm::Function>(&value)) {
        function->deleteBody();
      } else if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(&value)) {
        global->setInitializer(nullptr);
        global->setLinkage(llvm::GlobalValue::ExternalLinkage);
        global->clearMetadata();
      }
      if (auto *object = llvm::dyn_cast<llvm::GlobalObject>(&value))
        object->setComdat(nullptr);
    } else if (auto error = value.materialize()) {
      throw std::runtime_error(llvm::toString(std::move(error)));
    }
  }
  if (auto error = part.materializeAll())
    throw std::runtime_error(llvm::toString(std::move(error)));
  if (const auto &own = contents_[unit]; !own.sites.empty()) {
    auto *artifact = part.getNamedGlobal(own.artifact);
    for (auto *value : order)
      if (auto *function = llvm::dyn_cast<llvm::Function>(value))
        visitFailureSites(
            *function, part.getNamedGlobal(failureArtifact),
            [&](llvm::CallBase &call, unsigned argument, unsigned site) {
              call.setArgOperand(
                  argument - 1, llvm::ConstantInt::get(
                                    call.getArgOperand(argument - 1)->getType(),
                                    own.sites.lookup(site)));
              call.setArgOperand(argument, artifact);
            });
  }
  auto &functions = part.getFunctionList();
  unsigned copies = 0;
  for (auto *value : order) {
    const auto &entry = *held.lookup(value);
    if (entry.role == Role::Copied || entry.internal) {
      value->setLinkage(llvm::GlobalValue::InternalLinkage);
      value->setVisibility(llvm::GlobalValue::DefaultVisibility);
      value->setDSOLocal(true);
    }
    if (entry.role == Role::Available)
      value->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
    else if (value->hasLocalLinkage() && !entry.internal &&
             entry.role == Role::Owned)
      value->setLinkage(llvm::GlobalValue::ExternalLinkage);
    if (auto *function = llvm::dyn_cast<llvm::Function>(value)) {
      function->setMetadata("gti.source", nullptr);
      functions.splice(functions.end(), functions, function->getIterator());
    }
  }
  llvm::SmallVector<llvm::GlobalValue *, 64> unused;
  llvm::SmallVector<llvm::Function *, 64> declared;
  for (auto &value : part.global_values()) {
    if (!value.hasLocalLinkage() && hidden_.contains(value.getName())) {
      value.setVisibility(llvm::GlobalValue::HiddenVisibility);
      value.setDSOLocal(true);
    }
    if (!value.isDeclaration())
      continue;
    value.removeDeadConstantUsers();
    if (value.use_empty())
      unused.push_back(&value);
    else if (auto *function = llvm::dyn_cast<llvm::Function>(&value)) {
      function->setMetadata("gti.source", nullptr);
      declared.push_back(function);
    }
  }
  for (auto *value : unused)
    value->eraseFromParent();
  std::ranges::sort(declared, {}, [](const auto *v) { return v->getName(); });
  for (auto *function : declared)
    functions.splice(functions.end(), functions, function->getIterator());
  // Numbering that starts over in each unit keeps names the program numbers
  // as a whole out of it.
  for (auto *value : order)
    if (held.lookup(value)->role == Role::Copied)
      value->setName("gti.copy." + std::to_string(copies++));
  llvm::SmallVector<llvm::GlobalVariable *, 64> globals;
  for (auto &global : part.globals())
    globals.push_back(&global);
  std::ranges::sort(globals, {}, [](const auto *v) { return v->getName(); });
  for (auto *global : globals) {
    global->removeFromParent();
    part.insertGlobalVariable(global);
  }
  return std::move(*loaded);
}

std::string OptimizedUnits::facts(const llvm::Module &unit) {
  llvm::Module found("facts", unit.getContext());
  for (const auto &function : unit)
    if (!function.isDeclaration() && !function.hasLocalLinkage() &&
        !function.hasAvailableExternallyLinkage())
      llvm::Function::Create(function.getFunctionType(),
                             llvm::GlobalValue::ExternalLinkage,
                             function.getName(), found)
          ->setAttributes(function.getAttributes());
  std::string bitcode;
  llvm::raw_string_ostream stream(bitcode);
  llvm::WriteBitcodeToFile(found, stream);
  return bitcode;
}

void OptimizedUnits::addFacts(llvm::Module &unit,
                              llvm::ArrayRef<llvm::StringRef> facts) {
  // Whether and how to inline a function is for the unit that does so.
  const auto add = [&](const auto &apply, llvm::AttributeSet attributes) {
    for (const auto attribute : attributes)
      if (!attribute.isStringAttribute() && !attribute.isTypeAttribute() &&
          !llvm::is_contained({llvm::Attribute::AlwaysInline,
                               llvm::Attribute::NoInline,
                               llvm::Attribute::InlineHint,
                               llvm::Attribute::OptimizeNone,
                               llvm::Attribute::OptimizeForSize,
                               llvm::Attribute::MinSize},
                              attribute.getKindAsEnum()))
        apply(attribute);
  };
  for (const auto bitcode : facts) {
    if (bitcode.empty())
      continue; // Another application unit.
    auto found = llvm::parseBitcodeFile(
        llvm::MemoryBufferRef(bitcode, "facts"), unit.getContext());
    if (!found)
      throw std::runtime_error(llvm::toString(found.takeError()));
    for (const auto &fact : **found) {
      auto *function = unit.getFunction(fact.getName());
      if (!function || function->hasLocalLinkage() ||
          (!function->isDeclaration() &&
           !function->hasAvailableExternallyLinkage()) ||
          function->getFunctionType() != fact.getFunctionType())
        continue;
      const auto &attributes = fact.getAttributes();
      add([&](auto attribute) { function->addFnAttr(attribute); },
          attributes.getFnAttrs());
      add([&](auto attribute) { function->addRetAttr(attribute); },
          attributes.getRetAttrs());
      for (unsigned i = 0; i < fact.arg_size(); ++i)
        add([&](auto attribute) { function->addParamAttr(i, attribute); },
            attributes.getParamAttrs(i));
    }
  }
}

} // namespace lang::native_llvm
