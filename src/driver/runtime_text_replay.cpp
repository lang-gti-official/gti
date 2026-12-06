#include "runtime_text_replay.h"
#include "compilation_pipeline.h"
#include "gti/llvm_backend.h"
#include "gti/runtime_text_literals.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <unordered_map>

namespace lang::driver::detail {
namespace {

constexpr std::size_t maxPlanBytes = 16 * 1024 * 1024;
constexpr std::size_t maxEntries = 65536;

void writeNumber(std::string &out, std::size_t value) {
  out += std::to_string(value);
  out += '\n';
}

void writeString(std::string &out, std::string_view value) {
  writeNumber(out, value.size());
  out += value;
}

class Decoder {
public:
  explicit Decoder(std::string_view input) : input(input) {}
  bool number(std::size_t &value) {
    const auto end = input.find('\n');
    if (end == std::string_view::npos || end == 0)
      return false;
    const auto *start = input.data();
    const auto parsed = std::from_chars(start, start + end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != start + end)
      return false;
    input.remove_prefix(end + 1);
    return true;
  }
  bool string(std::string &out) {
    std::size_t length = 0;
    if (!number(length) || length > input.size())
      return false;
    out.assign(input.substr(0, length));
    input.remove_prefix(length);
    return true;
  }
  bool empty() const { return input.empty(); }

private:
  std::string_view input;
};

} // namespace

std::string encodeRuntimeTextReceipt(std::string_view fingerprint,
                                     const LlvmRuntimeTextPlan &plan) {
  if ((plan.sites.empty() && plan.bodies.inputs.empty()) ||
      plan.sites.size() > maxEntries ||
      plan.bodies.inputs.size() > maxEntries ||
      plan.fixedText.size() > maxEntries ||
      plan.sites.size() != plan.emittedSites.size())
    return {};
  std::string out;
  writeString(out, fingerprint);
  writeNumber(out, plan.sites.size());
  for (std::size_t i = 0; i < plan.sites.size(); ++i) {
    const auto &site = plan.sites[i];
    if (site.source.size() > maxPlanBytes || site.bytes.size() > maxPlanBytes)
      return {};
    writeString(out, site.source);
    writeNumber(out, site.quoteOffset);
    writeString(out, site.bytes);
    writeNumber(out, plan.emittedSites[i] ? 1 : 0);
    writeNumber(out, site.allowsResize ? 1 : 0);
    if (out.size() > maxPlanBytes)
      return {};
  }
  writeNumber(out, plan.fixedText.size());
  for (const auto &fixed : plan.fixedText) {
    if (fixed.size() > maxPlanBytes)
      return {};
    writeString(out, fixed);
    if (out.size() > maxPlanBytes)
      return {};
  }
  writeNumber(out, plan.bodies.inputs.size());
  for (const auto &input : plan.bodies.inputs) {
    writeString(out, input.source);
    writeNumber(out, input.owner);
    writeNumber(out, input.offset);
    writeString(out, input.spelling);
    writeNumber(out, input.type);
    writeNumber(out, input.allowsResize);
    writeNumber(out, input.function.has_value());
    if (input.function) {
      writeString(out, input.function->effects);
      writeNumber(out, input.function->parameters.size());
      for (const auto &param : input.function->parameters) {
        writeString(out, param.name);
        writeNumber(out, param.type);
        writeNumber(out, param.writable);
      }
    }
    if (out.size() > maxPlanBytes)
      return {};
  }
  writeNumber(out, plan.bodies.units.size());
  for (const auto &unit : plan.bodies.units) {
    writeNumber(out, unit.inputs.size());
    for (auto input : unit.inputs)
      writeNumber(out, input);
    if (out.size() > maxRuntimeTextRecordBytes ||
        unit.bitcode.size() > maxRuntimeTextRecordBytes - out.size())
      return {};
    writeString(out, unit.bitcode);
  }
  return out;
}

std::optional<RuntimeTextReceipt>
decodeRuntimeTextReceipt(std::string_view bytes) {
  if (bytes.size() > maxRuntimeTextRecordBytes)
    return std::nullopt;
  RuntimeTextReceipt receipt;
  Decoder decoder(bytes);
  std::size_t count = 0;
  if (!decoder.string(receipt.sourceFingerprint) ||
      receipt.sourceFingerprint.size() != 64 || !decoder.number(count) ||
      count > maxEntries)
    return std::nullopt;
  for (std::size_t i = 0; i < count; ++i) {
    RuntimeTextLiteral site;
    std::size_t emitted = 0, resize = 0;
    if (!decoder.string(site.source) || site.source.empty() ||
        !decoder.number(site.quoteOffset) || !decoder.string(site.bytes) ||
        !isPlainRuntimeText(site.bytes) || !decoder.number(emitted) ||
        emitted > 1 || !decoder.number(resize) || resize > 1)
      return std::nullopt;
    site.allowsResize = resize != 0;
    receipt.plan.sites.push_back(std::move(site));
    receipt.plan.emittedSites.push_back(emitted != 0);
  }
  if (!decoder.number(count) || count > maxEntries)
    return std::nullopt;
  for (std::size_t i = 0; i < count; ++i) {
    std::string fixed;
    if (!decoder.string(fixed))
      return std::nullopt;
    receipt.plan.fixedText.push_back(std::move(fixed));
  }
  if (!decoder.number(count) || count > maxEntries ||
      (!count && receipt.plan.sites.empty()))
    return std::nullopt;
  auto &queries = receipt.plan.bodies;
  for (std::size_t i = 0; i < count; ++i) {
    BodyQueryInput input;
    std::size_t type = 0, resize = 0;
    if (!decoder.string(input.source) || input.source.empty() ||
        !decoder.number(input.owner) || !input.owner ||
        !decoder.number(input.offset) || !decoder.string(input.spelling) ||
        !decoder.number(type) || type > SemanticType::Bool ||
        !decoder.number(resize) || resize > 1)
      return std::nullopt;
    input.type = static_cast<SemanticType::Kind>(type);
    input.allowsResize = resize;
    std::size_t function = 0;
    if (!decoder.number(function) || function > 1)
      return std::nullopt;
    if (function) {
      auto &contract = input.function.emplace();
      std::size_t arity;
      if ((input.type != SemanticType::Int32 &&
           input.type != SemanticType::Bool) ||
          !decoder.string(contract.effects) || !decoder.number(arity) ||
          arity > 32)
        return std::nullopt;
      for (std::size_t j = 0; j < arity; ++j) {
        std::string name;
        std::size_t kind, writable;
        if (!decoder.string(name) || name.empty() || !decoder.number(kind) ||
            (kind != SemanticType::Int32 && kind != SemanticType::Bool) ||
            !decoder.number(writable) || writable > 1)
          return std::nullopt;
        contract.parameters.push_back({std::move(name),
                                       static_cast<SemanticType::Kind>(kind),
                                       writable != 0});
      }
    } else if (!checkedBodyInputValue(input.type, input.spelling))
      return std::nullopt;
    queries.inputs.push_back(std::move(input));
  }
  if (!decoder.number(count) || count > maxLlvmCodegenUnits)
    return std::nullopt;
  queries.units.resize(count);
  for (auto &unit : queries.units) {
    std::size_t uses = 0;
    if (!decoder.number(uses) || uses > maxEntries)
      return std::nullopt;
    for (std::size_t i = 0; i < uses; ++i) {
      std::size_t index;
      if (!decoder.number(index) || index >= queries.inputs.size())
        return std::nullopt;
      unit.inputs.push_back(index);
    }
    if (!decoder.string(unit.bitcode) ||
        unit.bitcode.empty() != unit.inputs.empty())
      return std::nullopt;
  }
  if (!decoder.empty())
    return std::nullopt;
  return receipt;
}

bool checkChangedBodies(const CompilationRequest &request,
                        LlvmBodyQueries &queries) {
  for (std::size_t i = 0; i < queries.inputs.size(); ++i) {
    const auto &input = queries.inputs[i];
    auto &replacement = queries.replacements[i];
    if (!replacement || !input.function)
      continue;
    // A complete, closed lookup environment. The entry only makes the
    // definition reachable for ordinary executable admission and lowering.
    const auto &contract = *input.function;
    std::string source = input.type == SemanticType::Bool ? "bool " : "int ";
    source += "checked_body(";
    std::string call = "checked_body(";
    for (std::size_t j = 0; j < contract.parameters.size(); ++j) {
      const auto &param = contract.parameters[j];
      if (j) {
        source += ", ";
        call += ", ";
      }
      if (param.writable)
        source += "mut ";
      source += param.type == SemanticType::Bool ? "bool " : "int ";
      source += param.name;
      call += param.type == SemanticType::Bool ? "false" : "0";
    }
    source += ") " + replacement->source + "\nint main() { return " + call;
    source += input.type == SemanticType::Bool ? ") ? 1 : 0; }" : "); }";
    FrontendOptions options{.target = request.target(),
                            .limits = request.compileLimits(),
                            .toolingOccurrences = false,
                            .requireEntryPoint = true,
                            .requireFunctionDefinitions = true};
    auto checked =
        Frontend(options).analyze(request.entry(), std::move(source));
    if (!checked.canGenerateCode() || !checked.diagnostics.empty() ||
        checked.hadSuppressedDiagnostics)
      return false;
    LlvmBackendOptions codegen;
    for (const auto &fn : checked.mir.functionInstances()) {
      const auto *decl = checked.semantics.findFunction(fn.declaration);
      if (!decl || decl->qualifiedName != "checked_body")
        continue;
      if (codegen.captureBody || fn.returnType != input.type ||
          fn.parameterTypes.size() != contract.parameters.size() ||
          scalarBodyEffects(fn) != contract.effects)
        return false;
      for (std::size_t j = 0; j < fn.parameterTypes.size(); ++j)
        if (fn.parameterTypes[j] != contract.parameters[j].type)
          return false;
      codegen.captureBody = fn.id;
    }
    if (!codegen.captureBody)
      return false;
    LlvmBackend backend(codegen);
    auto result =
        generateArtifact(request, std::move(checked), backend, nullptr);
    if (!result.succeeded() || !result.artifact ||
        !result.diagnostics.empty() || result.artifact->extension != ".bc" ||
        result.artifact->contents.empty())
      return false;
    replacement->bitcode = std::move(result.artifact->contents);
  }
  return true;
}

bool matchRuntimeTextSources(const RuntimeTextInputs &inputs,
                             const SourceManager &sources,
                             std::string_view fingerprint,
                             LlvmRuntimeTextPlan &plan, bool replay) {
  if (plan.sites.size() != plan.emittedSites.size())
    return false;
  struct Slot {
    std::size_t offset;
    std::size_t index;
    bool quoted;
  };
  std::unordered_map<std::string_view, std::vector<Slot>> bySource;
  for (std::size_t i = 0; i < plan.sites.size(); ++i)
    bySource[plan.sites[i].source].push_back(
        {plan.sites[i].quoteOffset, i, true});
  auto &queries = plan.bodies;
  queries.replacements.assign(queries.inputs.size(), std::nullopt);
  std::vector<bool> emitted(queries.inputs.size());
  for (const auto &unit : queries.units)
    for (auto index : unit.inputs)
      emitted.at(index) = true;
  for (std::size_t i = 0; i < queries.inputs.size(); ++i) {
    const auto &input = queries.inputs[i];
    if (emitted[i])
      bySource[input.source].push_back({input.offset, i, false});
  }
  auto materials = inputs.materials;
  bool changed = false;
  bool hasLocalSite = false;
  for (auto &unit : materials.units) {
    if (unit.id >= inputs.pathsById.size() ||
        unit.id >= inputs.localById.size())
      return false;
    const auto &name = inputs.pathsById[unit.id];
    auto it = bySource.find(name);
    if (it == bySource.end())
      continue;
    const auto *source = sources.find(name);
    if (!source)
      return false;
    const std::string_view current(*source);
    auto &slots = it->second;
    std::ranges::sort(slots, {}, &Slot::offset);
    std::size_t oldEnd = 0, currentEnd = 0;
    Sha256 original;
    for (auto [offset, slot, quoted] : slots) {
      if (offset < oldEnd || offset - oldEnd >= current.size() - currentEnd)
        return false;
      const auto quote = currentEnd + (offset - oldEnd);
      if (!quoted) {
        auto &input = queries.inputs[slot];
        const auto suffix = current.substr(quote);
        std::string_view token;
        LlvmBodyQueries::Replacement replacement;
        if (input.function) {
          if (suffix.starts_with(input.spelling)) {
            token = suffix.substr(0, input.spelling.size());
          } else {
            const auto length = closedBodyLength(*input.function, suffix);
            if (!length)
              return false;
            token = suffix.substr(0, *length);
            if (std::ranges::count(token, '\n') !=
                    std::ranges::count(input.spelling, '\n') ||
                (!input.allowsResize &&
                 token.rfind('\n') != input.spelling.rfind('\n')) ||
                token.find('\r') != std::string_view::npos)
              return false;
          }
        } else {
          const auto end = suffix.find_first_not_of(
              input.type == SemanticType::Bool ? "abcdefghijklmnopqrstuvwxyz"
                                               : "0123456789");
          token = suffix.substr(0, end);
          const auto checked = checkedBodyInputValue(input.type, token);
          if (!checked)
            return false;
          replacement.value = *checked;
        }
        hasLocalSite |= inputs.localById[unit.id];
        if (token != input.spelling) {
          if (!replay || !inputs.localById[unit.id] ||
              (!input.allowsResize && token.size() != input.spelling.size()))
            return false;
          replacement.source = token;
          queries.replacements[slot] = std::move(replacement);
          changed = true;
        }
        original.update(current.substr(currentEnd, quote - currentEnd));
        original.update(input.spelling);
        oldEnd = offset + input.spelling.size();
        currentEnd = quote + token.size();
        if (replay)
          input.offset = quote;
        continue;
      }
      auto &site = plan.sites[slot];
      if (offset >
          std::numeric_limits<std::size_t>::max() - site.bytes.size() - 2)
        return false;
      if (current[quote] != '"')
        return false;
      const auto close = current.find('"', quote + 1);
      if (close == std::string_view::npos)
        return false;
      const auto text = current.substr(quote + 1, close - quote - 1);
      if (!isPlainRuntimeText(text))
        return false;
      const bool allowed = inputs.localById[unit.id] && plan.emittedSites[slot];
      hasLocalSite |= allowed;
      if (text != site.bytes) {
        if (!replay || !allowed ||
            (!site.allowsResize && text.size() != site.bytes.size()))
          return false;
        changed = true;
      }
      original.update(current.substr(currentEnd, quote - currentEnd + 1));
      original.update(site.bytes);
      original.update("\"");
      oldEnd = site.quoteOffset + site.bytes.size() + 2;
      currentEnd = close + 1;
      if (replay) {
        site.quoteOffset = quote;
        site.bytes.assign(text);
      }
    }
    const auto tail = current.substr(currentEnd);
    if (tail.size() > std::numeric_limits<std::size_t>::max() - oldEnd)
      return false;
    original.update(tail);
    unit.sha256 = original.finishHex();
    unit.bytes = oldEnd + tail.size();
    bySource.erase(it);
  }
  return bySource.empty() && hasLocalSite && (!replay || changed) &&
         buildSourceMaterialsSha256(materials) == fingerprint;
}

} // namespace lang::driver::detail
