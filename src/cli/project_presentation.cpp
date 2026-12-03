#include "project_presentation.h"

#include "gti/backend.h"
#include "gti/target.h"

#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

namespace lang::cli {
namespace {

std::string jsonEscape(std::string_view value) {
  std::ostringstream output;
  for (const unsigned char character : value) {
    switch (character) {
    case '"':
      output << "\\\"";
      break;
    case '\\':
      output << "\\\\";
      break;
    case '\b':
      output << "\\b";
      break;
    case '\f':
      output << "\\f";
      break;
    case '\n':
      output << "\\n";
      break;
    case '\r':
      output << "\\r";
      break;
    case '\t':
      output << "\\t";
      break;
    default:
      if (character < 0x20U) {
        output << "\\u" << std::hex << std::setw(4) << std::setfill('0')
               << static_cast<int>(character) << std::dec;
      } else {
        output << static_cast<char>(character);
      }
      break;
    }
  }
  return output.str();
}

void writeJsonString(std::ostream &stream, std::string_view value) {
  stream << '"' << jsonEscape(value) << '"';
}

void writeJsonStrings(std::ostream &stream,
                      const std::vector<std::string> &values) {
  stream << '[';
  for (std::size_t index = 0; index < values.size(); ++index) {
    if (index != 0) {
      stream << ", ";
    }
    writeJsonString(stream, values[index]);
  }
  stream << ']';
}

void writeJsonPaths(std::ostream &stream,
                    const std::vector<std::filesystem::path> &paths) {
  stream << '[';
  for (std::size_t index = 0; index < paths.size(); ++index) {
    if (index != 0) {
      stream << ", ";
    }
    writeJsonString(stream, paths[index].string());
  }
  stream << ']';
}

void writeBuildScriptDeclaration(
    std::ostream &stream,
    const std::optional<driver::ProjectBuildScript> &script) {
  if (!script) {
    stream << "null";
    return;
  }
  stream << "{\"command\": ";
  writeJsonStrings(stream, script->command);
  stream << ", \"source\": ";
  if (script->declaredSource) {
    writeJsonString(stream, *script->declaredSource);
  } else {
    stream << "null";
  }
  stream << ", \"inputs\": ";
  writeJsonStrings(stream, script->declaredInputs);
  stream << '}';
}

void writeBuildScriptPlans(
    std::ostream &stream, const std::vector<driver::BuildScriptPlan> &scripts) {
  stream << '[';
  for (std::size_t index = 0; index < scripts.size(); ++index) {
    if (index != 0) {
      stream << ", ";
    }
    stream << "{\"package\": ";
    writeJsonString(stream, scripts[index].packageIdentity);
    stream << ", \"command\": ";
    writeJsonStrings(stream, scripts[index].command);
    stream << ", \"source\": ";
    if (scripts[index].source) {
      writeJsonString(stream, scripts[index].source->string());
    } else {
      stream << "null";
    }
    stream << ", \"inputs\": ";
    writeJsonPaths(stream, scripts[index].inputs);
    stream << ", \"outputDirectory\": ";
    writeJsonString(stream, scripts[index].outputDirectory.string());
    stream << '}';
  }
  stream << ']';
}

std::string_view nativeLinkOperandKindName(driver::NativeLinkOperandKind kind) {
  switch (kind) {
  case driver::NativeLinkOperandKind::File:
    return "file";
  case driver::NativeLinkOperandKind::Library:
    return "library";
  case driver::NativeLinkOperandKind::Framework:
    return "framework";
  }
  return "file";
}

std::string_view
packageMembershipName(driver::ProjectPackageMembership membership) {
  switch (membership) {
  case driver::ProjectPackageMembership::Root:
    return "root";
  case driver::ProjectPackageMembership::Member:
    return "member";
  case driver::ProjectPackageMembership::Dependency:
    return "dependency";
  }
  return "dependency";
}

void writeOrderedLinkOperands(
    std::ostream &stream,
    const std::vector<driver::NativeLinkOperand> &operands) {
  stream << '[';
  for (std::size_t index = 0; index < operands.size(); ++index) {
    if (index != 0) {
      stream << ", ";
    }
    stream << "{\"kind\": ";
    writeJsonString(stream, nativeLinkOperandKindName(operands[index].kind));
    stream << ", \"value\": ";
    writeJsonString(stream, operands[index].value);
    stream << '}';
  }
  stream << ']';
}

void writeNativeInputs(std::ostream &stream,
                       const driver::NativeInputs &inputs) {
  stream << "{\"includeDirectories\": ";
  writeJsonPaths(stream, inputs.includeDirectories);
  stream << ", \"cSources\": ";
  writeJsonPaths(stream, inputs.cSources);
  stream << ", \"cStandard\": ";
  writeJsonString(stream, driver::cStandardName(inputs.cStandard.value_or(
                              driver::CStandard::C17)));
  stream << ", \"cCompileArguments\": ";
  writeJsonStrings(stream, inputs.cCompilerArguments);
  stream << ", \"cppSources\": ";
  writeJsonPaths(stream, inputs.cppSources);
  stream << ", \"compileArguments\": ";
  writeJsonStrings(stream, inputs.compilerArguments);
  stream << ", \"libraryDirectories\": ";
  writeJsonPaths(stream, inputs.libraryDirectories);
  stream << ", \"linkFiles\": ";
  writeJsonPaths(stream, inputs.libraryFiles);
  stream << ", \"libraries\": ";
  writeJsonStrings(stream, inputs.libraries);
  stream << ", \"frameworks\": ";
  writeJsonStrings(stream, inputs.frameworks);
  stream << ", \"orderedLinkOperands\": ";
  writeOrderedLinkOperands(stream, inputs.orderedLinkOperands);
  stream << ", \"linkArguments\": ";
  writeJsonStrings(stream, inputs.linkerArguments);
  stream << ", \"rawArguments\": ";
  writeJsonStrings(stream, inputs.trailingArguments);
  stream << ", \"dependencyNative\": [";
  for (std::size_t index = 0; index < inputs.dependencyGroups.size(); ++index) {
    const driver::NativeDependencyGroup &group = inputs.dependencyGroups[index];
    if (index != 0) {
      stream << ", ";
    }
    stream << "{\"package\": ";
    writeJsonString(stream, group.packageIdentity);
    stream << ", \"includeDirectories\": ";
    writeJsonPaths(stream, group.includeDirectories);
    stream << ", \"cSources\": ";
    writeJsonPaths(stream, group.cSources);
    stream << ", \"cStandard\": ";
    writeJsonString(stream, driver::cStandardName(group.cStandard));
    stream << ", \"cMacroDefinitions\": ";
    writeJsonStrings(stream, group.cMacroDefinitions);
    stream << ", \"cppSources\": ";
    writeJsonPaths(stream, group.cppSources);
    stream << ", \"cppMacroDefinitions\": ";
    writeJsonStrings(stream, group.cppMacroDefinitions);
    stream << ", \"libraryDirectories\": ";
    writeJsonPaths(stream, group.libraryDirectories);
    stream << ", \"linkOperands\": ";
    writeOrderedLinkOperands(stream, group.linkOperands);
    stream << '}';
  }
  stream << "]}";
}

const driver::ProjectBuildPlan *
findMetadataPlan(const driver::ProjectMetadata &metadata,
                 std::string_view target, std::string_view profile) {
  const auto found = std::find_if(
      metadata.plans().begin(), metadata.plans().end(),
      [target, profile](const driver::ProjectBuildPlan &plan) {
        return plan.targetName() == target && plan.profileName() == profile;
      });
  return found == metadata.plans().end() ? nullptr : &*found;
}

} // namespace

int optimizationNumber(OptimizationLevel optimization) {
  switch (optimization) {
  case OptimizationLevel::O0:
    return 0;
  case OptimizationLevel::O1:
    return 1;
  case OptimizationLevel::O2:
    return 2;
  case OptimizationLevel::O3:
    return 3;
  }
  return 0;
}

std::string_view cppStandardName(CppStandard standard) {
  return standard == CppStandard::Cpp23 ? "c++23" : "c++20";
}

static void
writePackagePublicationMetadata(std::ostream &stream,
                                const driver::ProjectPackage &package) {
  for (const auto &[name, value] :
       {std::pair{"description", &package.description},
        std::pair{"license", &package.license},
        std::pair{"licenseFile", &package.licenseFile}}) {
    stream << ", ";
    writeJsonString(stream, name);
    stream << ": ";
    if (*value) {
      writeJsonString(stream, **value);
    } else {
      stream << "null";
    }
  }
}

void writeProjectMetadata(std::ostream &stream,
                          const driver::ProjectMetadata &metadata) {
  const driver::ProjectManifest &manifest = metadata.manifest();
  const TargetInfo &target = metadata.target();
  stream << "{\n  \"schemaVersion\": " << projectMetadataSchemaVersion
         << ",\n  \"manifestVersion\": " << driver::currentManifestVersion
         << ",\n  \"manifest\": ";
  writeJsonString(stream, manifest.path().string());
  stream << ",\n  \"package\": {\n    \"name\": ";
  writeJsonString(stream, manifest.package().name);
  stream << ",\n    \"version\": ";
  writeJsonString(stream, manifest.package().version);
  writePackagePublicationMetadata(stream, manifest.package());
  stream << ",\n    \"root\": ";
  writeJsonString(stream, manifest.packageRoot().string());
  stream << ",\n    \"sourceRoot\": ";
  writeJsonString(stream, manifest.package().sourceRoot.string());
  stream << ",\n    \"buildScript\": ";
  writeBuildScriptDeclaration(stream, manifest.package().buildScript);
  stream << "\n  },\n  \"build\": {\n    \"allowBuildScripts\": ";
  writeJsonStrings(stream, manifest.build().allowedBuildScripts);
  stream << "\n  },\n  \"workspace\": {\n    \"root\": ";
  writeJsonString(stream, metadata.workspace().root().string());
  stream << ",\n    \"declared\": "
         << (metadata.workspace().declared() ? "true" : "false")
         << ",\n    \"selectedPackage\": ";
  writeJsonString(stream, manifest.package().name);
  stream << ",\n    \"packages\": [";
  const std::vector<driver::ResolvedProjectPackage> &packages =
      metadata.workspace().packages();
  for (std::size_t packageIndex = 0; packageIndex < packages.size();
       ++packageIndex) {
    const driver::ResolvedProjectPackage &package = packages[packageIndex];
    stream << (packageIndex == 0 ? "\n" : ",\n") << "      {\"name\": ";
    writeJsonString(stream, package.manifest.package().name);
    stream << ", \"version\": ";
    writeJsonString(stream, package.manifest.package().version);
    writePackagePublicationMetadata(stream, package.manifest.package());
    stream << ", \"identity\": ";
    writeJsonString(stream, package.identity());
    stream << ", \"membership\": ";
    writeJsonString(stream, packageMembershipName(package.membership));
    stream << ", \"source\": ";
    if (const std::optional<std::string> source = package.sourceIdentity()) {
      writeJsonString(stream, *source);
    } else {
      writeJsonString(stream, "path");
    }
    stream << ", \"root\": ";
    writeJsonString(stream, package.manifest.packageRoot().string());
    stream << ", \"manifest\": ";
    writeJsonString(stream, package.manifest.path().string());
    stream << ", \"sourceRoot\": ";
    writeJsonString(stream, package.manifest.package().sourceRoot.string());
    stream << ", \"buildScript\": ";
    writeBuildScriptDeclaration(stream, package.manifest.package().buildScript);
    stream << ", \"dependencies\": [";
    for (std::size_t dependencyIndex = 0;
         dependencyIndex < package.dependencies.size(); ++dependencyIndex) {
      const driver::ResolvedProjectDependency &dependency =
          package.dependencies[dependencyIndex];
      if (dependencyIndex != 0) {
        stream << ", ";
      }
      stream << "{\"alias\": ";
      writeJsonString(stream, dependency.alias);
      stream << ", \"package\": ";
      writeJsonString(stream, dependency.targetIdentity);
      stream << '}';
    }
    stream << "]}";
  }
  if (!packages.empty()) {
    stream << '\n';
  }
  stream << "    ]\n  },\n  \"target\": {\n    \"triple\": ";
  writeJsonString(stream, driver::targetTriple(target));
  stream << ",\n    \"arch\": ";
  writeJsonString(stream, target.arch);
  stream << ",\n    \"vendor\": ";
  writeJsonString(stream, target.vendor);
  stream << ",\n    \"os\": ";
  writeJsonString(stream, target.os);
  stream << "\n  },\n  \"profiles\": [";

  for (std::size_t index = 0; index < manifest.profiles().size(); ++index) {
    const driver::ProjectProfile &profile = manifest.profiles()[index];
    stream << (index == 0 ? "\n" : ",\n") << "    {\"name\": ";
    writeJsonString(stream, profile.name);
    stream << ", \"optimization\": " << optimizationNumber(profile.optimization)
           << ", \"cppStandard\": ";
    writeJsonString(stream, cppStandardName(profile.cppStandard));
    stream << ", \"backend\": ";
    writeJsonString(stream,
                    backendKindName(profile.backend.value_or(
                        profile.keepCpp ? BackendKind::Cpp
                                        : defaultBackend(TargetInfo::host()))));
    stream << ", \"executionProfile\": ";
    writeJsonString(stream, executionProfileName(profile.executionProfile));
    stream << ", \"rawPointerAudit\": ";
    writeJsonString(stream, rawPointerAuditModeName(profile.rawPointerAudit));
    stream << ", \"disabledWarnings\": ";
    writeJsonStrings(stream, profile.warningPolicy.disabledGroups());
    stream << ", \"dependencyWarnings\": "
           << (profile.dependencyWarnings ? "true" : "false");
    stream << ", \"keepCpp\": " << (profile.keepCpp ? "true" : "false")
           << ", \"debugInfo\": " << (profile.debugInfo ? "true" : "false")
           << '}';
  }
  if (!manifest.profiles().empty()) {
    stream << '\n';
  }
  stream << "  ],\n  \"targets\": [";

  for (std::size_t targetIndex = 0; targetIndex < manifest.targets().size();
       ++targetIndex) {
    const driver::ProjectTarget &projectTarget =
        manifest.targets()[targetIndex];
    stream << (targetIndex == 0 ? "\n" : ",\n") << "    {\n      \"name\": ";
    writeJsonString(stream, projectTarget.name);
    stream << ",\n      \"kind\": ";
    writeJsonString(stream, driver::projectTargetKindName(projectTarget.kind));
    stream << ",\n      \"root\": ";
    writeJsonString(stream, projectTarget.root.string());
    if (projectTarget.kind == driver::ProjectTargetKind::CompiledLibrary) {
      stream << ",\n      \"functions\": [";
      for (std::size_t index = 0;
           index < projectTarget.compiledFunctions.size(); ++index) {
        if (index)
          stream << ", ";
        writeJsonString(stream, projectTarget.compiledFunctions[index]);
      }
      stream << "]";
    }
    if (!projectTarget.compiledDependencies.empty()) {
      stream << ",\n      \"compiledDependencies\": [";
      for (std::size_t index = 0;
           index < projectTarget.compiledDependencies.size(); ++index) {
        if (index)
          stream << ", ";
        const auto &dependency = projectTarget.compiledDependencies[index];
        stream << "{\"target\": ";
        writeJsonString(stream, dependency.target);
        if (dependency.packageAlias) {
          stream << ", \"package\": ";
          writeJsonString(stream, *dependency.packageAlias);
        }
        stream << ", \"interface\": ";
        writeJsonString(stream, dependency.interfacePath.string());
        stream << "}";
      }
      stream << "]";
    }
    const auto compiledImports = driver::normalizeCompiledLibraryImports(
        projectTarget.compiledImport, projectTarget.compiledImports);
    const auto writeCompiledImport = [&](const auto &input) {
      stream << "{\"package\": ";
      writeJsonString(stream, input.package);
      stream << ", \"target\": ";
      writeJsonString(stream, input.target);
      stream << ", \"path\": ";
      writeJsonString(stream, input.artifact.string());
      stream << ", \"interface\": ";
      writeJsonString(stream, input.interfacePath.string());
      stream << "}";
    };
    if (!compiledImports.empty()) {
      if (compiledImports.size() == 1) {
        stream << ",\n      \"compiledLibrary\": ";
        writeCompiledImport(compiledImports.front());
      }
      stream << ",\n      \"compiledLibraries\": [";
      for (std::size_t index = 0; index < compiledImports.size(); ++index) {
        if (index != 0)
          stream << ", ";
        writeCompiledImport(compiledImports[index]);
      }
      stream << "]";
    }

    stream << ",\n      \"outputs\": [";
    for (std::size_t profileIndex = 0;
         profileIndex < manifest.profiles().size(); ++profileIndex) {
      const driver::ProjectProfile &profile = manifest.profiles()[profileIndex];
      const driver::ProjectBuildPlan *plan =
          findMetadataPlan(metadata, projectTarget.name, profile.name);
      stream << (profileIndex == 0 ? "\n" : ",\n") << "        {\"profile\": ";
      writeJsonString(stream, profile.name);
      stream << ", \"executable\": ";
      writeJsonString(stream, plan == nullptr ? std::string_view{}
                                              : plan->output().string());
      stream << ", \"generatedCpp\": ";
      writeJsonString(stream,
                      plan == nullptr || plan->backend() != BackendKind::Cpp
                          ? std::string_view{}
                          : plan->generatedSource().string());
      stream << ", \"backend\": ";
      writeJsonString(stream, plan == nullptr
                                  ? std::string_view{}
                                  : backendKindName(plan->backend()));
      stream << ", \"generatedArtifact\": ";
      writeJsonString(stream, plan == nullptr
                                  ? std::string_view{}
                                  : plan->generatedSource().string());
      stream << ", \"defines\": ";
      if (plan == nullptr) {
        writeJsonStrings(stream, {});
      } else {
        writeJsonStrings(stream, plan->configurationFlags());
      }
      stream << ", \"debugInfo\": "
             << (plan != nullptr && plan->debugInfo() ? "true" : "false");
      stream << ", \"rawPointerAudit\": ";
      writeJsonString(stream, rawPointerAuditModeName(
                                  plan != nullptr ? plan->rawPointerAudit()
                                                  : RawPointerAuditMode::Off));
      stream << ", \"dependencyWarnings\": "
             << (plan == nullptr || plan->packageWarnings().dependencyWarnings()
                     ? "true"
                     : "false");
      stream << ", \"native\": ";
      if (plan == nullptr) {
        writeNativeInputs(stream, {});
      } else {
        writeNativeInputs(stream, plan->nativeInputs());
      }
      stream << ", \"buildScripts\": ";
      if (plan == nullptr) {
        writeBuildScriptPlans(stream, {});
      } else {
        writeBuildScriptPlans(stream, plan->buildScripts());
      }
      stream << '}';
    }
    if (!manifest.profiles().empty()) {
      stream << '\n';
    }
    stream << "      ]\n    }";
  }
  if (!manifest.targets().empty()) {
    stream << '\n';
  }
  stream << "  ]\n}\n";
}

} // namespace lang::cli
