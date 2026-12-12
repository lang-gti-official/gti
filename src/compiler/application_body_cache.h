#pragma once

#include "gti/constant_evaluator.h"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace lang {

class FrontendCache;

// A successful int return tree. No syntax, symbols, locations, type variables
// or diagnostic objects survive the request. Non-integer results never enter.
struct ApplicationExpression {
  std::optional<ConstantInteger> constant;
  bool contextual = false;
};
using ApplicationAnswer = std::vector<ApplicationExpression>;

struct ApplicationGeneration {
  std::string context;
  std::map<std::string, ApplicationAnswer> answers;
  std::size_t estimatedBytes = 0;
};

// One semantic attempt owns pending answers. Readers hold an immutable
// generation for the duration of the attempt, including during eviction.
class ApplicationBodyRequest {
public:
  ApplicationBodyRequest(FrontendCache &, std::string context);
  const ApplicationAnswer *lookup(const std::string &key) const;
  void stage(std::string key, ApplicationAnswer answer);
  void publish();

private:
  FrontendCache &cache;
  std::uint64_t ticket;
  std::shared_ptr<const ApplicationGeneration> previous;
  ApplicationGeneration pending;
};
} // namespace lang
