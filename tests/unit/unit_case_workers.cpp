// Isolated cases overlap and a failing sibling still fails the run.
#include "../temporary_directory.h"
#include "unit_test.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

GTI_UNIT_TEST_OWN_ENGINE(unit_case_workers) {
  constexpr auto marker = "GTI_UNIT_WORKER_TEST";
  if (const char *directory = std::getenv(marker)) {
    // Neither case can pass the barrier in a serial run.
    const std::filesystem::path root(directory);
    const bool first = std::filesystem::create_directory(root / "first");
    if (!first && !std::filesystem::create_directory(root / "second"))
      return 3;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!std::filesystem::exists(root / "second")) {
      if (std::chrono::steady_clock::now() >= deadline)
        return 4;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return first ? 0 : 42;
  }

  gti_test::TemporaryDirectory directory;
  int output[2];
  if (pipe(output) != 0)
    return 1;
  const auto child = fork();
  if (child == 0) {
    close(output[0]);
    dup2(output[1], STDOUT_FILENO);
    close(output[1]);
    unsetenv("GTI_UNIT_TEST_CASE");
    setenv(marker, directory.root().c_str(), 1);
    setenv("GTI_TEST_TIME_SCALE", "1", 1);
    execl(argv[0], argv[0], "--jobs", "2", "--timeout", "5", "--test",
          "unit_case_workers", "--test", "unit_case_workers",
          static_cast<char *>(nullptr));
    _exit(2);
  }
  close(output[1]);
  std::string log;
  char buffer[1024];
  while (true) {
    const auto count = read(output[0], buffer, sizeof buffer);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      break;
    log.append(buffer, static_cast<std::size_t>(count));
  }
  close(output[0]);
  if (child < 0)
    return 1;
  int status = 0;
  pid_t result;
  do {
    result = waitpid(child, &status, 0);
  } while (result < 0 && errno == EINTR);
  return !(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 1 &&
           log.contains("exit status 42") &&
           log.contains("RESULT fail: 1 passed, 1 failed, 0 skipped"));
}
