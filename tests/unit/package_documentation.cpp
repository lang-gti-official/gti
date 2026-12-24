#include "gti/driver/package_documentation.h"
#include "unit_test.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

class TemporaryPackage {
public:
  TemporaryPackage()
      : root(std::filesystem::temp_directory_path() /
             ("gti-package-doc-" +
              std::to_string(std::chrono::steady_clock::now()
                                 .time_since_epoch()
                                 .count()))) {
    std::filesystem::create_directories(root / "src");
    write("gti.toml", "manifest-version = 1\n[package]\n"
                      "name = \"sample\"\nversion = \"1.2.3\"\n"
                      "[modules]\napi = \"src/api.gti\"\n");
    write("src/api.gti", "export module api;\n"
                         "/// Visible documentation.\n"
                         "export int visible() { return 1; }\n"
                         "int hidden() { return 2; }\n");
  }
  ~TemporaryPackage() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
  void write(std::string_view relative, std::string_view contents) const {
    std::ofstream output(root / relative, std::ios::binary);
    output << contents;
    if (!output)
      throw std::runtime_error("Could not write package documentation fixture");
  }
  std::filesystem::path root;
};

bool hasName(const lang::DocumentationIndex &index, std::string_view name) {
  for (const auto &declaration : index.declarations)
    if (declaration.name == name)
      return true;
  return false;
}

} // namespace

GTI_UNIT_TEST(package_documentation) {
  const auto stdlibJson =
      lang::serializeDocumentationIndexJson(lang::DocumentationIndex{});
  if (stdlibJson.find("packageName") != std::string::npos ||
      stdlibJson.find("packageVersion") != std::string::npos)
    throw std::runtime_error("Package fields changed standard-library JSON");
  const TemporaryPackage package;
  const auto publicIndex =
      lang::driver::documentPackage(package.root, false, true);
  if (publicIndex.packageName != "sample" ||
      publicIndex.packageVersion != "1.2.3" ||
      !hasName(publicIndex, "visible") || hasName(publicIndex, "hidden"))
    throw std::runtime_error("Package projection lost export visibility");
  const auto json = lang::serializeDocumentationIndexJson(publicIndex);
  if (json.find("\"packageName\": \"sample\"") == std::string::npos ||
      json.find(package.root.string()) != std::string::npos)
    throw std::runtime_error("Package JSON lost metadata or leaked a path");
  const auto privateIndex =
      lang::driver::documentPackage(package.root, true, true);
  if (!hasName(privateIndex, "hidden"))
    throw std::runtime_error("Private package declarations were omitted");
  return 0;
}
