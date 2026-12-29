// Direct async ramps retain typed input occurrences independently of summaries.
#include "../../src/compiler/mir_verification_queries.h"
#include "../native_check_test_support.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <filesystem>
#include <limits>
#include <set>
#include <string>

GTI_UNIT_TEST(mir_async_task_retention_contract) {
  using namespace lang;
  using namespace lang::mir_detail;
  int failures = 0;
  std::set<std::string> seen;
  std::size_t lambdas = 0;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &hir,
                           const MirProgram &mir) {
    for (const auto &lambda : mir.lambdaInstances()) {
      const bool mutableCapture =
          lambda.parameterTypes ==
          std::vector<SemanticType>(4, SemanticType::Int32);
      if (!lambda.body.async ||
          (!mutableCapture &&
           lambda.parameterTypes !=
               std::vector<SemanticType>(3, SemanticType::Int32)))
        continue;
      ++lambdas;
      const auto contract = describeAsyncTaskContract(mir, lambda);
      if (!contract || contract->inputs.size() != 1) {
        ++failures;
        continue;
      }
      failures +=
          contract->callee != MirBodyAddress{MirBodyKind::Lambda, lambda.id};
      failures +=
          contract->inputs.front().source != AsyncTaskInput::Source::Receiver;
      const AccessMode expectedAccess =
          mutableCapture ? AccessMode::Mutable : AccessMode::ReadOnly;
      failures += contract->inputs.front().access != expectedAccess;
      failures += contract->inputs.front().type !=
                  SemanticType::referenceTo(lambda.type, expectedAccess);
      MirLambdaInstance damaged = lambda;
      damaged.returnBorrowOrigin = BorrowOriginKind::Global;
      failures += describeAsyncTaskContract(mir, damaged) != contract;
      damaged.body.async = false;
      failures += describeAsyncTaskContract(mir, damaged).has_value();
      damaged = lambda;
      damaged.type = SemanticType::Int32;
      failures += describeAsyncTaskContract(mir, damaged).has_value();
      damaged = lambda;
      for (const auto &other : mir.lambdaInstances())
        if (other.id != lambda.id && other.body.async &&
            other.parameterTypes == lambda.parameterTypes) {
          damaged.type = other.type;
          failures += describeAsyncTaskContract(mir, damaged).has_value();
          break;
        }
      damaged = lambda;
      damaged.capability = CallableInvocationCapability::Once;
      failures += describeAsyncTaskContract(mir, damaged).has_value();
      // Canonical Once also refuses: not just a canonical-shape mismatch.
      MirProgram malformed = mir;
      auto *malformedLambda =
          const_cast<MirLambdaInstance *>(malformed.findLambda(lambda.id));
      malformedLambda->type = SemanticType::Int32;
      failures +=
          describeAsyncTaskContract(malformed, *malformedLambda).has_value();
      *malformedLambda = lambda;
      ++malformedLambda->type.lambdaCaptureCount;
      failures +=
          describeAsyncTaskContract(malformed, *malformedLambda).has_value();
      *malformedLambda = lambda;
      auto &badType = malformedLambda->type;
      badType.lambdaParameterCount = std::numeric_limits<std::uint64_t>::max();
      badType.lambdaCaptureCount = badType.arguments.size();
      failures += badType.hasLambdaShape();
      failures +=
          describeAsyncTaskContract(malformed, *malformedLambda).has_value();
      failures += asyncTaskRetainedParameters(
                      malformed, {SemanticType::referenceTo(badType)})
                      .has_value();
      *malformedLambda = lambda;
      if (malformedLambda->captureTypes.empty()) {
        ++failures;
        continue;
      }
      malformedLambda->captureTypes.front() = SemanticType::Bool;
      failures +=
          describeAsyncTaskContract(malformed, *malformedLambda).has_value();
      MirProgram once = mir;
      auto *onceLambda =
          const_cast<MirLambdaInstance *>(once.findLambda(lambda.id));
      onceLambda->capability = CallableInvocationCapability::Once;
      failures += describeAsyncTaskContract(once, *onceLambda).has_value();
      MirProgram mutableProgram = mir;
      auto *mutableLambda =
          const_cast<MirLambdaInstance *>(mutableProgram.findLambda(lambda.id));
      mutableLambda->capability = CallableInvocationCapability::Mutable;
      const auto mutableContract =
          describeAsyncTaskContract(mutableProgram, *mutableLambda);
      failures += !mutableContract || mutableContract->inputs.size() != 1 ||
                  mutableContract->inputs.front().access != AccessMode::Mutable;
    }
    // These exercise the type validator independently of canonical rejection.
    for (const auto &bad : std::vector<SemanticType>{
             SemanticType::Unknown, SemanticType::Void,
             SemanticType::concreteTypePack(1, {SemanticType::Int32}),
             SemanticType{SemanticType::FunctionSignature,
                          {SemanticType::Int32}},
             SemanticType{
                 SemanticType::Reference,
                 {SemanticType::concreteTypePack(1, {SemanticType::Int32})}},
             SemanticType::referenceTo(SemanticType::Unknown,
                                       AccessMode::ReadOnly),
             SemanticType{SemanticType::RawPointer, {SemanticType::Unknown}},
             SemanticType{SemanticType::Reference, {}},
             SemanticType{SemanticType::RawPointer,
                          {SemanticType::referenceTo(SemanticType::Unknown,
                                                     AccessMode::ReadOnly)}}})
      failures += asyncTaskRetainedParameters(mir, {bad}).has_value();
    // Repeated complete shapes share validation; observation budgets fail
    // closed.
    const auto repeated = asyncTaskRetainedParameters(
        mir, std::vector<SemanticType>(
                 200, SemanticType::referenceTo(SemanticType::Int32)));
    failures += !repeated || repeated->size() != 200;
    failures += asyncTaskRetainedParameters(
                    mir, std::vector<SemanticType>(4097, SemanticType::Int32))
                    .has_value();
    for (const auto &source : hir.functionInstances()) {
      if (!source.source)
        continue;
      const std::string name = source.source->name().lexeme;
      if (name != "empty_task" && name != "retain_inputs" &&
          name != "read_member" && name != "write_member" && name != "ordinary")
        continue;
      seen.insert(name);
      const auto *function = mir.findFunctionInstance(source.id);
      if (!function) {
        ++failures;
        continue;
      }
      const auto contract = describeAsyncTaskContract(mir, *function);
      if (name == "ordinary") {
        failures += contract.has_value();
        continue;
      }
      if (!contract) {
        ++failures;
        continue;
      }
      failures +=
          contract->callee != MirBodyAddress{MirBodyKind::Function, source.id};
      failures += contract->taskType != function->returnType;
      failures += contract->resultType != SemanticType::Int32;
      failures += describeAsyncTaskContract(mir, *function) != contract;
      if (name == "empty_task") {
        failures += !contract->inputs.empty();
      } else if (name == "retain_inputs") {
        if (contract->inputs.size() != 5 ||
            function->parameterTypes.size() != 6) {
          ++failures;
          continue;
        }
        for (std::size_t i = 0; i < 5; ++i) {
          const auto &input = contract->inputs[i];
          failures += input.source != AsyncTaskInput::Source::Parameter;
          failures += input.parameter != i + 1;
          failures += input.type != function->parameterTypes[i + 1];
          if (i < 2) {
            failures += input.retention != AsyncTaskInput::Retention::Reference;
            failures += input.access !=
                        (i == 0 ? AccessMode::ReadOnly : AccessMode::Mutable);
          } else {
            failures +=
                input.retention != AsyncTaskInput::Retention::ValueDependencies;
            failures += input.access.has_value();
          }
        }
        // A damaged summary cannot erase an independently derived input.
        MirFunctionInstance damaged = *function;
        damaged.returnBorrowParameters.clear();
        damaged.returnBorrowOrigin = BorrowOriginKind::Global;
        failures += describeAsyncTaskContract(mir, damaged) != contract;
        // Missing type evidence is refusal, not a known empty input list.
        damaged.parameterTypes[1] = SemanticType::Unknown;
        failures += describeAsyncTaskContract(mir, damaged).has_value();
      } else {
        if (contract->inputs.size() != 1) {
          ++failures;
          continue;
        }
        const auto &input = contract->inputs.front();
        failures += input.source != AsyncTaskInput::Source::Receiver;
        failures += input.retention != AsyncTaskInput::Retention::Reference;
        failures +=
            input.access != (name == "read_member" ? AccessMode::ReadOnly
                                                   : AccessMode::Mutable);
        MirFunctionInstance consuming = *function;
        consuming.receiverMutability = ReceiverMutability::Consuming;
        failures += describeAsyncTaskContract(mir, consuming).has_value();
        consuming = *function;
        consuming.staticMember = true;
        failures += describeAsyncTaskContract(mir, consuming).has_value();
        consuming = *function;
        if (!function->owner) {
          ++failures;
          continue;
        }
        MirProgram invalidOwner = mir;
        auto *owner = const_cast<MirClassInstance *>(
            invalidOwner.findClassInstance(*function->owner));
        if (!owner) {
          ++failures;
          continue;
        }
        owner->type = SemanticType::Int32;
        failures +=
            describeAsyncTaskContract(invalidOwner, *function).has_value();
        consuming.owner.reset();
        failures += describeAsyncTaskContract(mir, consuming).has_value();
      }
      MirFunctionInstance damaged = *function;
      damaged.id = 0;
      failures += describeAsyncTaskContract(mir, damaged).has_value();
      damaged = *function;
      damaged.returnType = SemanticType::Int32;
      failures += describeAsyncTaskContract(mir, damaged).has_value();
      damaged = *function;
      damaged.body.async = false;
      failures += describeAsyncTaskContract(mir, damaged).has_value();
      // Mutate the canonical snapshot too, to isolate frame coherence checks.
      MirProgram changed = mir;
      auto *row = const_cast<MirFunctionInstance *>(
          changed.findFunctionInstance(function->id));
      row->body.asyncResume = !row->async.has_value();
      failures += describeAsyncTaskContract(changed, *row).has_value();
      row->body.asyncResume = true;
      row->async = MirAsyncFunction{.resultType = SemanticType::Bool};
      failures += describeAsyncTaskContract(changed, *row).has_value();
      row->body.returnType = SemanticType::Unknown;
      row->async->resultType = SemanticType::Unknown;
      row->returnType.arguments = {SemanticType::Unknown};
      failures += describeAsyncTaskContract(changed, *row).has_value();
      *row = *function;
      row->body.kind = MirBodyKind::Lambda;
      failures += describeAsyncTaskContract(changed, *row).has_value();
    }
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result = gti_test::analyzeAdmitted(
      options, std::filesystem::current_path() / "async-retention.gti", R"gti(
import std.string_view;
import std.async;
struct View { int32_t& value; View(int32_t& value) : value(value) {} };
struct Mixed {
  int32_t& shared;
  mut int32_t& exclusive;
  Mixed(int32_t& shared, mut int32_t& exclusive)
      : shared(shared), exclusive(exclusive) {}
};
async int32_t empty_task(int32_t scalar) { return scalar; }
async int32_t retain_inputs(int32_t scalar, int32_t& shared,
                            mut int32_t& exclusive, View view,
                            std::string_view text, Mixed mixed) {
  exclusive += scalar;
  return shared + view.value;
}
class Counter {
  mut int32_t value = 0;
public:
  Counter() = default;
  async int32_t read_member() { return this.value; }
  async int32_t write_member() mut { this.value += 1; return this.value; }
};
async int32_t lambda_source(int32_t n) {
  auto f = async [n](int32_t a, int32_t b, int32_t c) -> int32_t {
    return n + a + b + c;
  };
  auto pending = f(1, 2, 3);
  return await pending;
}
async int32_t second_lambda_source(int32_t n) {
  auto f = async [n](int32_t a, int32_t b, int32_t c) -> int32_t {
    return n - a - b - c;
  };
  auto pending = f(1, 2, 3);
  return await pending;
}
async int32_t mutable_lambda_source(int32_t n) {
  mut int32_t total = n;
  mut auto f = async [mut &total](int32_t a, int32_t b, int32_t c, int32_t d) -> int32_t {
    total += a + b + c + d;
    return total;
  };
  auto pending = f(1, 2, 3, 4);
  return await pending;
}
int32_t ordinary() { return 0; }
int main() { return 0; }
)gti",
      {root / "prelude.gti"}, {}, {root});
  for (const auto &diagnostic : result.diagnostics)
    failures += diagnostic.severity == DiagnosticSeverity::Error;
  failures += lambdas != 3;
  failures +=
      seen != std::set<std::string>{"empty_task", "retain_inputs",
                                    "read_member", "write_member", "ordinary"};
  return failures;
}
