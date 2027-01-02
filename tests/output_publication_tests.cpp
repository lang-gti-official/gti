#include "gti/driver/output_publication.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

#ifndef _WIN32
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using namespace lang;
using namespace lang::driver;

void expect(bool condition, std::string_view explanation,
            std::string_view detail = {}) {
  if (!condition) {
    std::cerr << explanation;
    if (!detail.empty())
      std::cerr << ": " << detail;
    std::cerr << '\n';
    std::exit(1);
  }
}

void testNames() {
  for (const auto &name :
       {"/escape", "../escape", "ok/../escape", "trailing/", "double//slash",
        "bad\\slash", "C:drive", "file.", "input name", "NUL.json",
        "dev/com1.txt", "dev/PRN", ".GTI-OUTPUTS", "CURRENT", "executable"}) {
    const std::array<std::string, 1> names{name};
    expect(validateTrackedOutputNames(names).has_value(),
           "accepted unsafe path", name);
  }
  for (const auto &second :
       {"Folder/a", "folder/a", "folder/b", "Folder/a/b", "Folder", "FOLDER"}) {
    const std::array<std::string, 2> names{"Folder/a", second};
    expect(validateTrackedOutputNames(names).has_value(),
           "accepted conflicting paths", second);
  }
  const std::array<std::string, 4> valid{
      "Folder/a", "Folder/b", "Folder/nested/a.txt", "output-2.0.json"};
  expect(!validateTrackedOutputNames(valid), "rejected portable paths");
  const std::array<std::string, 1> deep{"a/b/c/d/e/f/g/h/i/j/k/l/m/n/o/p/q/r"};
  expect(validateTrackedOutputNames(deep).has_value(),
         "accepted an unbounded directory depth");
  const std::array<std::string, 1> large{std::string(241, 'a')};
  expect(validateTrackedOutputNames(large).has_value(),
         "accepted oversize path");
}

#ifndef _WIN32
void writeFile(const fs::path &path, std::string_view contents, mode_t mode) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(contents.data(), contents.size());
  output.close();
  expect(bool(output) && chmod(path.c_str(), mode) == 0, "cannot write fixture",
         path.string());
}

bool hasPending(const fs::path &directory) {
  return std::ranges::any_of(
      fs::directory_iterator(directory), [](const auto &entry) {
        return entry.path().filename().string().starts_with("pending-");
      });
}

int childStatus(pid_t child) {
  int status = 0;
  expect(child > 0 && waitpid(child, &status, 0) == child,
         "cannot wait for child");
  return status;
}

void testStorage() {
  std::string temporary =
      (fs::canonical(fs::temp_directory_path()) / "gti-published-XXXXXX")
          .string();
  expect(mkdtemp(temporary.data()) != nullptr,
         "cannot create publication test root");
  struct Cleanup {
    fs::path root;
    ~Cleanup() { fs::remove_all(root); }
  } directory{temporary};

  const auto output = directory.root / "target";
  const auto linked = directory.root / "linked";
  const auto secondLinked = directory.root / "second-linked";
  writeFile(linked, "executable first version", 0700);
  writeFile(secondLinked, std::string(8192, 'b'), 0700);
  std::string error;
  const TrackedOutputPlan plan{std::string(64, 'a'), "effective", "toolchain"};
  const TrackedOutputPlan parallelPlan{std::string(64, 'b'), "other",
                                       "toolchain"};
  std::vector<TrackedOutputProducerIdentity> producers{
      {"second", "producer-v2", "public-v2", {}},
      {"first",
       "producer-v1",
       "public-v1",
       {{"data/b", "input-b"}, {"data/a", "input-a"}}}};
  const auto payload = std::string("binary\0bytes", 12);
  std::vector<TrackedOutputFile> files{{"nested/result.bin", "first", payload},
                                       {"empty.txt", "second", ""}};
  const std::vector<TrackedOutputEntry> declared{{"nested/result.bin", "first"},
                                                 {"empty.txt", "second"}};

  expect(!readTrackedOutputPublication(output, plan.key, error) &&
             !fs::exists(output),
         "read-only lookup created a build directory");
  const auto first =
      publishTrackedOutputs(output, plan, linked, producers, files, error);
  expect(bool(first) && !first->cacheHit, "cannot publish first generation",
         error);
  expect(first->files.front().name == "empty.txt" &&
             first->producers.front().owner == "first" &&
             first->producers.front().inputs.front().name == "data/a",
         "publication record ordering depends on input order");
  expect(fs::is_regular_file(first->executablePath(output)),
         "publication is missing the linked executable");
  expect(readTrackedOutput(output, plan.key, "nested/result.bin", error) ==
             payload,
         "binary bytes did not round-trip", error);
  expect(readTrackedOutput(output, plan.key, "empty.txt", error) == "",
         "empty bytes did not round-trip", error);
  expect(!readTrackedOutput(output, plan.key, "../linked", error),
         "lookup accepted traversal");
  expect(!readTrackedOutput(output, plan.key, "missing.txt", error),
         "lookup returned an undeclared file");

  const auto cached =
      matchTrackedOutputPublication(output, plan, linked, producers, declared);
  expect(cached && cached->cacheHit && cached->generation == first->generation,
         "verified generation did not match the cache");
  expect(!matchTrackedOutputPublication(output, plan, secondLinked, producers,
                                        declared),
         "cache ignored changed executable bytes");

  std::ranges::reverse(producers);
  std::ranges::reverse(producers.front().inputs);
  std::ranges::reverse(files);
  const auto reordered =
      publishTrackedOutputs(output, plan, linked, producers, files, error);
  expect(reordered && reordered->cacheHit &&
             reordered->generation == first->generation,
         "reordered results caused a new generation", error);
  auto newProducers = producers;
  newProducers.front().inputs.front().digest = "changed-input";
  expect(!matchTrackedOutputPublication(output, plan, linked, newProducers,
                                        declared),
         "cache ignored a changed tracked input");
  auto changedPlan = plan;
  changedPlan.effectivePlan = "different-plan";
  expect(!matchTrackedOutputPublication(output, changedPlan, linked, producers,
                                        declared),
         "cache ignored the effective plan");

  const auto planDirectory = first->generationDirectory(output).parent_path();
  const auto interrupted = fork();
  if (interrupted == 0) {
    const rlimit limit{1024, 1024};
    const rlimit noCore{0, 0};
    if (signal(SIGXFSZ, SIG_DFL) == SIG_ERR ||
        setrlimit(RLIMIT_FSIZE, &limit) || setrlimit(RLIMIT_CORE, &noCore))
      _exit(2);
    (void)publishTrackedOutputs(output, plan, secondLinked, producers, files,
                                error);
    _exit(3);
  }
  const auto interruptedStatus = childStatus(interrupted);
  expect(WIFSIGNALED(interruptedStatus) &&
             WTERMSIG(interruptedStatus) == SIGXFSZ,
         "fixture did not interrupt a staged file write");
  expect(hasPending(planDirectory), "interruption did not leave staged data");
  const auto afterInterruption =
      readTrackedOutputPublication(output, plan.key, error);
  expect(afterInterruption &&
             afterInterruption->generation == first->generation,
         "interrupted write changed the current publication", error);
  const auto afterCleanup =
      publishTrackedOutputs(output, plan, linked, producers, files, error);
  expect(afterCleanup && afterCleanup->cacheHit && !hasPending(planDirectory),
         "next publisher did not clean interrupted staging", error);

  const auto savedFile =
      first->generationDirectory(output) / "data" / "empty.txt";
  fs::remove(savedFile);
  fs::create_symlink(linked, savedFile);
  expect(!readTrackedOutputPublication(output, plan.key, error),
         "read followed a generated file symlink");
  expect(
      !matchTrackedOutputPublication(output, plan, linked, producers, declared),
      "cache reused a symlink");
  const auto restored =
      publishTrackedOutputs(output, plan, linked, producers, files, error);
  expect(restored && !restored->cacheHit &&
             restored->generation != first->generation,
         "corrupt generation was not regenerated", error);
  const auto corruptFile =
      restored->generationDirectory(output) / "data" / "nested" / "result.bin";
  chmod(corruptFile.c_str(), 0600);
  writeFile(corruptFile, std::string(payload.size(), 'x'), 0400);
  expect(!readTrackedOutput(output, plan.key, "empty.txt", error),
         "lookup ignored same-length corruption elsewhere in the generation");
  const auto restoredAgain =
      publishTrackedOutputs(output, plan, linked, producers, files, error);
  expect(restoredAgain && !restoredAgain->cacheHit,
         "same-length corruption was not repaired", error);

  const auto outside = directory.root / "outside";
  fs::create_directory(outside);
  const auto escape = directory.root / "escape";
  fs::create_directory(escape);
  fs::create_directory_symlink(outside, escape / ".gti-outputs");
  expect(
      !publishTrackedOutputs(escape, plan, linked, producers, files, error) &&
          fs::is_empty(outside),
      "publication escaped through a store-directory symlink");

  // Model an abandoned transaction with a substituted symlink inside it. Its
  // cleanup must only unlink the symlink and leave the destination untouched.
  const std::string nonce(32, '0');
  const auto abandoned = planDirectory / ("generation-" + nonce);
  fs::create_directory(abandoned);
  chmod(abandoned.c_str(), 0700);
  writeFile(outside / "keep", "still here", 0600);
  fs::create_directory_symlink(outside, abandoned / "data");
  writeFile(planDirectory / ("pending-" + nonce), "", 0600);
  const auto recovered =
      publishTrackedOutputs(output, plan, linked, producers, files, error);
  expect(recovered && recovered->cacheHit && !fs::exists(abandoned) &&
             fs::is_regular_file(outside / "keep"),
         "cleanup of an abandoned generation escaped its directory", error);

  const auto failLink = directory.root / "symlink-executable";
  fs::create_symlink(secondLinked, failLink);
  expect(!publishTrackedOutputs(output, plan, failLink, newProducers, files,
                                error),
         "publication followed a linked executable symlink");
  const auto afterFailure =
      readTrackedOutputPublication(output, plan.key, error);
  expect(!hasPending(planDirectory) && afterFailure &&
             afterFailure->generation == restoredAgain->generation,
         "failed publication changed the current generation or left staging",
         error);

  unsigned callbacks = 0;
  const auto rejectReport = [&](const TrackedOutputPublication &publication,
                                std::string &error) {
    ++callbacks;
    expect(fs::is_regular_file(publication.executablePath(output)) &&
               publication.cacheHit == (callbacks == 2),
           "callback did not see the complete proposed publication");
    error = "sidecar write failed";
    return false;
  };
  expect(!publishTrackedOutputs(output, plan, secondLinked, newProducers, files,
                                error, rejectReport) &&
             error == "sidecar write failed",
         "sidecar failure did not abort a staged publication", error);
  expect(!publishTrackedOutputs(output, plan, linked, producers, files, error,
                                rejectReport) &&
             error == "sidecar write failed",
         "sidecar failure did not abort a reused publication", error);
  const auto afterReport =
      readTrackedOutputPublication(output, plan.key, error);
  expect(callbacks == 2 && afterReport && !hasPending(planDirectory) &&
             afterReport->generation == restoredAgain->generation,
         "sidecar failure changed the current generation or left staging",
         error);

  const auto publishInChild = [&](const TrackedOutputPlan &target,
                                  std::string bytes) {
    const auto child = fork();
    if (child == 0) {
      auto childFiles = files;
      childFiles.back().bytes = std::move(bytes);
      const auto publication = publishTrackedOutputs(
          output, target, secondLinked, producers, childFiles, error);
      if (!publication)
        std::cerr << error << '\n';
      _exit(publication ? 0 : 1);
    }
    return child;
  };
  const auto writerA = publishInChild(plan, "new a");
  const auto writerB = publishInChild(plan, "new b");
  const auto otherTarget = publishInChild(parallelPlan, "other plan");
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    const auto during =
        readTrackedOutput(output, plan.key, "nested/result.bin", error);
    expect(during &&
               (*during == payload || *during == "new a" || *during == "new b"),
           "concurrent reader saw an incomplete generation", error);
  }
  expect(childStatus(writerA) == 0 && childStatus(writerB) == 0 &&
             childStatus(otherTarget) == 0,
         "concurrent publishers failed");
  expect(readTrackedOutput(output, parallelPlan.key, "nested/result.bin",
                           error) == "other plan",
         "independent target was overwritten", error);
  expect(!hasPending(planDirectory) &&
             fs::exists(restoredAgain->executablePath(output)),
         "writers discarded a successful old generation or left staging");
}
#endif // _WIN32

} // namespace

int main() {
  testNames();
#ifndef _WIN32
  testStorage();
#endif
}
