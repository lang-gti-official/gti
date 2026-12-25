// RFC 0021, LC-4: `raw_buffer` and `sparse_slots` own the elements behind their
// raw pointer, so the borrow check lets those elements take a shorter lifetime.
// That is sound only while nothing writes an element through a shared
// reference. This case reads the source of the two classes and pins that.
#include "gti/driver/native_toolchain.h"
#include "gti/lexer.h"
#include "gti/region_scheme.h"
#include "unit_test.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {

using Words = std::vector<std::string>;

std::string joined(const Words &words) {
  std::string text = " ";
  for (const std::string &word : words)
    text += word + " ";
  return text;
}

bool holds(const std::string &text, std::string_view words) {
  return text.find(words) != std::string::npos;
}

// The index after the bracket that closes the one at `open`.
std::size_t closed(const Words &words, std::size_t open) {
  const std::string opening = words[open];
  const std::string closing = opening == "(" ? ")" : "}";
  std::size_t depth = 0;
  for (std::size_t at = open; at < words.size(); ++at) {
    depth += words[at] == opening;
    if (words[at] == closing && --depth == 0)
      return at + 1;
  }
  return words.size();
}

// What is wrong with one member of the class `owner`; empty when nothing is.
std::string judged(const std::string &owner, const Words &member,
                   bool isPublic) {
  const auto body = std::ranges::find(member, "{");
  const Words head(member.begin(), body);
  const auto open = std::ranges::find(head, "(");
  if (open == head.end())
    return isPublic && holds(joined(head), " objects ")
               ? "the element pointer is not private"
               : "";
  const auto name = std::prev(open);
  // A constructor and the destructor have the object for themselves.
  if (*name == owner)
    return "";
  const std::size_t after =
      closed(head, static_cast<std::size_t>(open - head.begin()));
  if (after < head.size() && head[after] == "mut")
    return "";
  const std::string result = joined(Words(head.begin(), name));
  if (holds(result, " mut ") ||
      (holds(result, " T * ") && !holds(result, " const T * ")))
    return "read-only '" + *name + "' hands out write access";
  static constexpr std::array writers{
      "construct",  "initialize",       "destroy",        "relocate",
      "assume_mut", "borrow_owned_mut", "swap_allocation"};
  std::string text = joined(Words(body, member.end()));
  for (const std::string_view writer : writers)
    if (holds(text, " " + std::string(writer) + " ") ||
        holds(text, " " + std::string(writer) + "_"))
      return "read-only '" + *name + "' calls " + std::string(writer);
  // Only these two uses keep the pointer from becoming a way to write.
  for (const std::string_view use :
       {"return this . objects ;",
        "assume_ref ( this . objects + index , this )"})
    if (const auto at = text.find(use); at != std::string::npos)
      text.erase(at, use.size());
  return holds(text, " objects ")
             ? "read-only '" + *name + "' uses the element pointer"
             : "";
}

// The problems of the class `owner` in `source`, one line each.
std::string problems(const std::string &source, const std::string &owner) {
  lang::Lexer lexer;
  Words words;
  for (const lang::Token &token : lexer.scan(source, "memory_storage.gti"))
    words.push_back(token.lexeme);
  std::size_t at = 0;
  while (
      at + 2 < words.size() &&
      !(words[at] == "class" && words[at + 1] == owner && words[at + 2] == "<"))
    ++at;
  while (at < words.size() && words[at] != "{")
    ++at;
  if (at == words.size())
    return "no class '" + owner + "'\n";
  const std::size_t end = closed(words, at) - 1;
  std::string found;
  std::size_t methods = 0;
  bool isPublic = false;
  for (++at; at < end;) {
    if (words[at + 1] == ":" &&
        (words[at] == "public" || words[at] == "private")) {
      isPublic = words[at] == "public";
      at += 2;
      continue;
    }
    Words member;
    for (bool complete = false; !complete;) {
      if (words[at] == "{") {
        const std::size_t next = closed(words, at);
        member.insert(member.end(), words.begin() + std::ptrdiff_t(at),
                      words.begin() + std::ptrdiff_t(next));
        at = next;
        complete = true;
      } else {
        complete = words[at] == ";";
        member.push_back(words[at++]);
      }
    }
    methods += std::ranges::find(member, "(") != member.end();
    if (const std::string problem = judged(owner, member, isPublic);
        !problem.empty())
      found += owner + ": " + problem + "\n";
  }
  return methods < 5 ? found + owner + ": methods are missing\n" : found;
}

} // namespace

GTI_UNIT_TEST(storage_capability_reads) {
  const auto path =
      lang::driver::discoverToolchainLayout(argv[0]).standardLibrary.root /
      "std/detail/memory_storage.gti";
  std::ifstream input(path);
  const std::string source{std::istreambuf_iterator<char>(input), {}};
  int failures = 0;
  for (const std::string_view owner : lang::elementStorageClasses)
    if (const std::string found = problems(source, std::string(owner));
        !found.empty()) {
      std::cerr << found;
      ++failures;
    }
  // Each of these changes would let a shared reference write an element.
  struct Change {
    std::string owner, from, to, problem;
  };
  const std::vector<Change> changes{
      {"raw_buffer", "constexpr const T* address() {",
       "constexpr T* address() {", "'address' hands out write access"},
      {"raw_buffer", "uint64_t capacity() { return",
       "uint64_t capacity() { unsafe { std::destroy_at(this.objects); } return",
       "'capacity' calls destroy"},
      {"raw_buffer", "private:\n  mut T* objects", "  mut T* objects",
       "pointer is not private"},
      {"sparse_slots", "mut T& read_mut(uint64_t index) mut {",
       "mut T& read_mut(uint64_t index) {", "'read_mut' hands out write"},
      {"sparse_slots", "void destroy(uint64_t index) mut {",
       "void destroy(uint64_t index) {", "'destroy' calls destroy"},
      {"sparse_slots", "uint64_t capacity() { return",
       "T* first() { return this.objects; }\n  uint64_t capacity() { return",
       "'first' hands out write access"},
      {"sparse_slots", "uint64_t capacity() { return",
       "void set(T value) { unsafe { this.objects[0] = value; } }\n"
       "  uint64_t capacity() { return",
       "'set' uses the element pointer"},
  };
  for (const Change &change : changes) {
    std::string broken = source;
    const auto start = broken.find("class " + change.owner + "<");
    const auto at = broken.find(change.from, start);
    if (start == std::string::npos || at == std::string::npos) {
      std::cerr << "'" << change.from << "' is not in " << change.owner << "\n";
      ++failures;
      continue;
    }
    broken.replace(at, change.from.size(), change.to);
    if (const std::string found = problems(broken, change.owner);
        !holds(found, change.problem)) {
      std::cerr << "'" << change.to << "' is not refused: " << found << "\n";
      ++failures;
    }
  }
  return failures == 0 ? 0 : 1;
}
