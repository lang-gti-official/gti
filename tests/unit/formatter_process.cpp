// Formatter subprocesses receive exact input bytes and reject oversized output.
#include "gti/driver/process.h"
#include "unit_test.h"
#include <chrono>
#include <iostream>
#include <string>

GTI_UNIT_TEST(formatter_process_input_and_limit) {
#if defined(_WIN32)
  return 77;
#else
  using namespace lang::driver;
  const std::string input("a\0b", 3);
  const auto echo = [&](std::size_t limit) {
    return invokeProcess({"/bin/cat"}, {.captureSuccessfulOutput = true,
                                        .timeout = std::chrono::seconds(5),
                                        .standardInput = input,
                                        .captureLimit = limit});
  };
  const auto exact = echo(input.size());
  if (!exact.succeeded() || exact.output != input) {
    std::cerr << "formatter input changed during capture\n";
    return 1;
  }
  const auto large = echo(input.size() - 1);
  if (large.succeeded() || !large.driverDiagnostic || !large.output.empty()) {
    std::cerr
        << "oversized formatter output must fail without a partial result\n";
    return 1;
  }
  return 0;
#endif
}
