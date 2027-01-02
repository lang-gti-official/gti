// Isolated cases overlap and a failing sibling still fails the run.
#include "../temporary_directory.h"
#include "unit_test.h"

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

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

// The shards of any number are all cases, each in one shard.
GTI_UNIT_TEST_OWN_ENGINE(unit_case_shards) {
  const auto run = [&](const std::string &arguments, int &status) {
    std::vector<std::string> lines;
    // The child is a runner again, and not this case.
    const std::string command = "env -u GTI_UNIT_TEST_CASE '" +
                                std::string(argv[0]) + "' " + arguments +
                                " 2>/dev/null";
    status = -1;
    FILE *output = popen(command.c_str(), "r");
    if (!output)
      return lines;
    std::string text;
    char buffer[4096];
    while (const auto count = fread(buffer, 1, sizeof buffer, output))
      text.append(buffer, count);
    status = pclose(output);
    for (std::size_t at = 0, end; (end = text.find('\n', at)) != text.npos;
         at = end + 1)
      lines.push_back(text.substr(at, end - at));
    return lines;
  };
  int status = 0;
  auto all = run("--list", status);
  std::ranges::sort(all);
  if (status != 0 || all.size() < 100)
    return 1;
  for (const int count : {1, 5, 7}) {
    std::vector<std::string> parts;
    for (int index = 1; index <= count; ++index) {
      const auto part = run("--list --shard " + std::to_string(index) + "/" +
                                std::to_string(count),
                            status);
      if (status != 0 || part.empty())
        return 2;
      parts.insert(parts.end(), part.begin(), part.end());
    }
    // Equal as sorted lists: none is missing and none is there twice.
    std::ranges::sort(parts);
    if (parts != all)
      return 3;
  }
  for (const char *wrong :
       {"0/5", "6/5", "1/0", "1", "1/", "/5", "-1/5", "1/5x", "a/5"}) {
    run(std::string("--list --shard ") + wrong, status);
    if (status == 0)
      return 4;
  }
  // One case is in one of two shards. The other has nothing to run, which is
  // no pass.
  int listed = 0, refused = 0;
  for (const char *part : {"1/2", "2/2"}) {
    const std::string one =
        std::string("--test unit_case_shards --shard ") + part;
    if (!run("--list " + one, status).empty())
      ++listed;
    else if (run(one, status); status != 0)
      ++refused;
  }
  return listed == 1 && refused == 1 ? 0 : 5;
}
