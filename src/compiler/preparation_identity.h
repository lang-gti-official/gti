#pragma once

// Identities of bodies for the preparation census (trace only). An identity
// names the source declaration where one exists, plus a structural hash of
// the instance's type arguments and owner type, so equal instances lowered
// in different closures of one analysis have equal identities.

#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/preparation_census.h"

#include <string>

namespace lang::prep {

inline std::string ownerTypeHash(const HirProgram &program,
                                 std::size_t owner,
                                 std::vector<SemanticType> types) {
  if (owner && owner <= program.classInstances().size())
    types.push_back(program.classInstances()[owner - 1].type);
  return hex(typesHash(types));
}

inline std::string hirBodyIdentity(const HirProgram &program,
                                   MirBodyKind kind, std::size_t owner) {
  if (!enabled())
    return {};
  switch (kind) {
  case MirBodyKind::Function:
    if (owner && owner <= program.functionInstances().size()) {
      const auto &f = program.functionInstances()[owner - 1];
      const std::string where =
          f.source ? at(f.source->name().source.text(),
                        f.source->name().position)
                   : "decl" + std::to_string(f.declaration);
      return "fn " + where + "#" +
             ownerTypeHash(program, f.owner.value_or(0), f.typeArguments);
    }
    break;
  case MirBodyKind::Constructor:
    if (owner && owner <= program.constructorInstances().size()) {
      const auto &c = program.constructorInstances()[owner - 1];
      return "ctor " + std::to_string(c.declaration) +
             (c.generatedDefault ? "g" : "") + "#" +
             ownerTypeHash(program, c.owner, c.typeArguments);
    }
    break;
  case MirBodyKind::Destructor:
    if (owner && owner <= program.destructorInstances().size()) {
      const auto &d = program.destructorInstances()[owner - 1];
      return "dtor#" + ownerTypeHash(program, d.owner, {});
    }
    break;
  case MirBodyKind::Lambda:
    if (owner && owner <= program.lambdaInstances().size()) {
      const auto &l = program.lambdaInstances()[owner - 1];
      return "lambda " + std::to_string(l.declaration) + "#" +
             hex(typesHash({l.type}));
    }
    break;
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    return "fields" + std::to_string(static_cast<int>(kind)) + "#" +
           ownerTypeHash(program, owner, {});
  default:
    break;
  }
  return "kind" + std::to_string(static_cast<int>(kind)) + ":" +
         std::to_string(owner);
}

inline std::string mirBodyIdentity(const MirProgram *program,
                                   MirBodyKind kind, std::size_t owner) {
  if (!enabled())
    return {};
  if (program && kind == MirBodyKind::Function && owner &&
      owner <= program->functionInstances().size()) {
    const auto &f = program->functionInstances()[owner - 1];
    auto types = f.typeArguments;
    if (f.owner && *f.owner <= program->classInstances().size())
      types.push_back(program->classInstances()[*f.owner - 1].type);
    return "fn d" + std::to_string(f.declaration) + "#" +
           hex(typesHash(types));
  }
  if (program && kind == MirBodyKind::Constructor && owner &&
      owner <= program->constructorInstances().size()) {
    const auto &c = program->constructorInstances()[owner - 1];
    auto types = c.typeArguments;
    if (c.owner && c.owner <= program->classInstances().size())
      types.push_back(program->classInstances()[c.owner - 1].type);
    return "ctor#" + hex(typesHash(types));
  }
  if (program && kind == MirBodyKind::Destructor && owner &&
      owner <= program->destructorInstances().size()) {
    const auto &d = program->destructorInstances()[owner - 1];
    if (d.owner && d.owner <= program->classInstances().size())
      return "dtor#" + hex(typesHash({program->classInstances()[d.owner - 1].type}));
  }
  if (program && kind == MirBodyKind::Lambda && owner &&
      owner <= program->lambdaInstances().size())
    return "lambda " + std::to_string(program->lambdaInstances()[owner - 1].declaration) +
           "#" + hex(typesHash({program->lambdaInstances()[owner - 1].type}));
  return "kind" + std::to_string(static_cast<int>(kind)) + ":" +
         std::to_string(owner);
}

} // namespace lang::prep
