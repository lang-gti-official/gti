// Erased references (RFC 0021): what is read through a restored reference, and
// which types cannot be restored because a borrow could be stored in them.
//
// In the programs, `bad` functions would read freed memory if they compiled and
// ran, and `good` ones would not. A program is stopped by whichever of its
// functions is not accepted: a `bad` one that is accepted calls such a
// function. Some `good` ones are stopped as well, because the check cannot tell
// them apart.
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace lang;

constexpr RegionVerdict accepted = RegionVerdict::Accepted;
constexpr RegionVerdict rejected = RegionVerdict::Rejected;
constexpr RegionVerdict unsupported = RegionVerdict::Unsupported;
constexpr std::string_view reason =
    "a restored object whose borrows a store could replace";

RegionCheckReport judge(const std::string &source, bool threads,
                        std::vector<Diagnostic> &diagnostics) {
  RegionCheckReport report;
  FrontendOptions options;
  if (threads) {
    options.target = TargetInfo::host();
    options.target.executionProfile = ExecutionProfile::Concurrent;
    options.target.runtimeCapabilities.threads = true;
  }
  // Today's compiler refuses many of them for reasons that this check replaces.
  options.overlook = [](const Diagnostic &error) {
    return error.code == "GTI-S2127" || error.code == "GTI-S2017" ||
           error.code == "GTI-S2045";
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  diagnostics = Frontend(options)
                    .analyze(std::filesystem::current_path() / "erased.gti",
                             source, {root / "prelude.gti"}, {}, {root})
                    .diagnostics;
  return report;
}

// The verdicts of all instances of each function, and the functions that
// restore what they may not.
int check(const std::string &source,
          const std::map<std::string_view, std::set<RegionVerdict>> &expected,
          const std::set<std::string_view> &restoring, bool threads = false) {
  std::vector<Diagnostic> diagnostics;
  const RegionCheckReport report = judge(source, threads, diagnostics);
  int failures = 0;
  const auto fail = [&](std::string_view function, std::string_view why) {
    std::cerr << function << ": " << why << '\n';
    ++failures;
  };
  if (report.bodies.empty()) {
    fail("the program", "has no MIR");
    for (const Diagnostic &diagnostic : diagnostics)
      std::cerr << "  " << diagnostic.message << '\n';
    return failures;
  }
  if (const std::string wrong = regionInternalErrors(report); !wrong.empty())
    fail("the check", wrong);
  std::map<std::string_view, std::set<RegionVerdict>> found;
  std::set<std::string_view> stopped;
  for (const RegionBodyReport &body : report.bodies) {
    found[body.name].insert(body.verdict);
    if (body.unsupported.contains(std::string(reason)))
      stopped.insert(body.name);
  }
  for (const auto &[function, verdicts] : expected)
    if (found[function] != verdicts) {
      fail(function, "unexpected verdict");
      for (const RegionBodyReport &body : report.bodies)
        if (body.name == function)
          std::cerr << formatRegionReport({{body}}, true);
    }
  for (const std::string_view function : restoring)
    if (!stopped.contains(function))
      fail(function, "may restore a type that can hold a borrow");
  return failures;
}

// A program that the compiler cannot build yet: it reports `code`, or leaves a
// body without all its instructions. When it can, the test fails, so that
// somebody gives the program the verdicts it needs.
int waits(const std::string &source, std::string_view code) {
  std::vector<Diagnostic> diagnostics;
  const RegionCheckReport report = judge(source, false, diagnostics);
  if (std::ranges::any_of(report.bodies,
                          [](const RegionBodyReport &body) {
                            return body.unsupported.contains(
                                "a body that was not lowered completely");
                          }) ||
      (report.bodies.empty() &&
       std::ranges::any_of(diagnostics, [&](const Diagnostic &diagnostic) {
         return diagnostic.code == code;
       })))
    return 0;
  std::cerr
      << "is judged now and needs verdicts, or stops for another reason\n";
  for (const Diagnostic &diagnostic : diagnostics)
    std::cerr << "  " << diagnostic.code << ' ' << diagnostic.message << '\n';
  return 1;
}
} // namespace

GTI_UNIT_TEST(region_erased_storing_inside) {
  return check(R"gti(import std.memory;
import std.string;
import std.vector;
import std.ref_cell;
import std.mutex;
import std.utility;
using Texts = std::vector<std::string_view>;
using Cell = std::ref_cell<std::string_view>;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  uint64_t size() { return this.text.size(); }
};
class Holder<lifetime a> { public: mut std::string_view<a> text; Holder(std::string_view<a> text) : text(text) {} };
unsafe mut Writer<a>& restore_writer<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
class Any<lifetime s> {
  std::erased_object&<s> object;
public:
  Any<T>(T&<s> target) : object(std::erase_ref(target)) {}
  T&<s> as<T>() { unsafe { return std::restore_ref<T>(this.object); } }
};
void copy_in<lifetime a>(mut Holder<a>& from, mut std::erased_object&<a> object) {
  unsafe { restore_writer(object).put(from.text); }
}
uint64_t bad_other_object_shows() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut Holder<_> holder{text.view()};
    mut std::erased_object& object = std::erase_mut(writer);
    copy_in(holder, object); }
  return writer.size();
}
uint64_t good_other_object_shows() {
  std::string text{"text"}; mut Writer<_> writer{"none"};
  { mut Holder<_> holder{text.view()};
    mut std::erased_object& object = std::erase_mut(writer);
    copy_in(holder, object); }
  return writer.size();
}
void put_in<lifetime a>(mut std::erased_object&<a> object, std::string_view<a> text) {
  unsafe { restore_writer(object).put(text); }
}
uint64_t bad_store_inside() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); put_in(object, text.view()); }
  return writer.size();
}
uint64_t good_store_inside() {
  std::string text{"text"}; mut Writer<_> writer{"none"};
  { mut std::erased_object& object = std::erase_mut(writer); put_in(object, text.view()); }
  return writer.size();
}
void put_in_b3<lifetime a>(mut std::erased_object&<a> object, std::string_view<a> text) {
  unsafe { std::restore_mut<Writer<a>>(object).put(text); }
}
uint64_t bad_store_inside_b3() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); put_in_b3(object, text.view()); }
  return writer.size();
}
uint64_t bad_block_in_main_scope() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    unsafe { restore_writer(object).put(text.view()); } }
  return writer.size();
}
uint64_t put_and_size<lifetime a>(mut std::erased_object&<a> object, std::string_view<a> text) {
  unsafe { mut Writer<a>& w = restore_writer(object); w.put(text); return w.size(); }
}
uint64_t bad_put_and_size() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); uint64_t n = put_and_size(object, text.view()); }
  return writer.size();
}
void use(mut Writer& w, std::string_view text) { w.put(text); }
void put_in_b6<lifetime a>(mut std::erased_object&<a> object, std::string_view<a> text) {
  unsafe { use(restore_writer(object), text); }
}
uint64_t bad_passes_on() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); put_in_b6(object, text.view()); }
  return writer.size();
}
unsafe mut std::vector<std::string_view<a>>& restore_list<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void push_in(mut std::erased_object& object, std::string_view text) { unsafe { restore_list(object).push_back(text); } }
uint64_t bad_push_in() {
  mut Texts list{};
  { std::string text{"a text that is long enough for the heap"}; mut std::erased_object& object = std::erase_mut(list); push_in(object, text.view()); }
  return list[0u64].size();
}
unsafe Cell& restore_cell(std::erased_object& object) { unsafe { return std::restore_ref<Cell>(object); } }
unsafe std::ref_cell<std::string_view<a>>&<a> restore_cell_written<lifetime a>(std::erased_object&<a> object) { unsafe { return std::restore_ref<std::ref_cell<std::string_view<a>>>(object); } }
void swap_in(std::erased_object& object, std::string_view text) { unsafe { std::string_view old = restore_cell_written(object).replace(text); } }
uint64_t bad_swap_in() {
  Cell cell{"none"};
  { std::string text{"text"}; std::erased_object& object = std::erase_ref(cell); swap_in(object, text.view()); }
  return cell.replace("x").size();
}
class Sink<lifetime s> {
  mut std::erased_object&<s> object;
public:
  Sink(mut Writer&<s> w) : object(std::erase_mut(w)) {}
  void put(std::string_view<s> text) mut { unsafe { restore_writer(this.object).put(text); } }
};
uint64_t bad_method() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut Sink<_> sink{writer}; sink.put(text.view()); }
  return writer.size();
}
uint64_t good_method() {
  std::string text{"text"}; mut Writer<_> writer{"none"};
  { mut Sink<_> sink{writer}; sink.put(text.view()); }
  return writer.size();
}
class Late<lifetime s> {
  mut std::erased_object&<s> object;
  std::string_view<s> text;
public:
  Late(mut Writer&<s> w, std::string_view<s> text) : object(std::erase_mut(w)), text(text) {}
  ~Late() { unsafe { restore_writer(this.object).put(this.text); } }
};
uint64_t bad_destructor() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; Late<_> late{writer, text.view()}; }
  return writer.size();
}
uint64_t bad_closure() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    mut auto go = [mut &object, &text]() -> void { unsafe { restore_writer(object).put(text.view()); } };
    go(); }
  return writer.size();
}
void run<F>(F f, mut std::erased_object& object, std::string_view text) { f(object, text); }
uint64_t bad_generic_callable() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); run(put_in, object, text.view()); }
  return writer.size();
}
interface Putter { void put(mut std::erased_object& object, std::string_view text); };
class Real : public Putter { public: Real() {} void put(mut std::erased_object& object, std::string_view text) override { unsafe { restore_writer(object).put(text); } } };
void through(Putter& p, mut std::erased_object& object, std::string_view text) { p.put(object, text); }
uint64_t bad_interface() {
  mut Writer<_> writer{"none"}; Real real{};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); through(real, object, text.view()); }
  return writer.size();
}
void outer<lifetime a>(mut std::erased_object&<a> object, std::string_view<a> text) { put_in(object, text); }
void outer2(mut std::erased_object& object, std::string_view text) { put_in(object, text); }
uint64_t bad_two_levels() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); outer(object, text.view()); }
  return writer.size();
}
uint64_t bad_two_levels_unwritten() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); outer2(object, text.view()); }
  return writer.size();
}
int main() { return 0; }
)gti",
               {{"Late::destructor", {unsupported}},
                {"Real::put", {unsupported}},
                {"Sink::put", {unsupported}},
                {"bad_block_in_main_scope", {unsupported}},
                {"bad_closure", {unsupported}},
                {"bad_destructor", {accepted}},
                {"bad_generic_callable", {accepted}},
                {"bad_interface", {unsupported}},
                {"bad_method", {unsupported}},
                {"bad_other_object_shows", {unsupported}},
                {"bad_passes_on", {accepted}},
                {"bad_push_in", {unsupported}},
                {"bad_put_and_size", {accepted}},
                {"bad_store_inside", {accepted}},
                {"bad_store_inside_b3", {accepted}},
                {"bad_swap_in", {unsupported}},
                {"bad_two_levels", {accepted}},
                {"bad_two_levels_unwritten", {accepted}},
                {"copy_in", {unsupported}},
                {"good_method", {unsupported}},
                {"good_other_object_shows", {unsupported}},
                {"good_store_inside", {accepted}},
                {"push_in", {unsupported}},
                {"put_and_size", {unsupported}},
                {"put_in", {unsupported}},
                {"put_in_b3", {unsupported}},
                {"put_in_b6", {unsupported}},
                {"restore_cell", {unsupported}},
                {"restore_cell_written", {unsupported}},
                {"restore_list", {unsupported}},
                {"restore_writer", {unsupported}},
                {"swap_in", {unsupported}},
                {"through", {unsupported}}},
               {});
}

GTI_UNIT_TEST(region_erased_other_places_to_store) {
  return check(R"gti(import std.memory;
import std.string;
import std.vector;
import std.ref_cell;
import std.mutex;
import std.utility;
using Texts = std::vector<std::string_view>;
using Cell = std::ref_cell<std::string_view>;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  uint64_t size() { return this.text.size(); }
};
class Holder<lifetime a> { public: mut std::string_view<a> text; Holder(std::string_view<a> text) : text(text) {} };
unsafe mut Writer<a>& restore_writer<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
class Any<lifetime s> {
  std::erased_object&<s> object;
public:
  Any<T>(T&<s> target) : object(std::erase_ref(target)) {}
  T&<s> as<T>() { unsafe { return std::restore_ref<T>(this.object); } }
};
void put_in_b2(mut std::erased_object& object, std::string_view text) {
  unsafe { restore_writer(object).put(text); }
}
uint64_t bad_store_inside() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); put_in_b2(object, text.view()); }
  return writer.size();
}
std::string_view<static> bad_restore_static(Texts& list) {
  std::erased_object& object = std::erase_ref(list);
  unsafe { return std::restore_ref<std::vector<std::string_view<static>>>(object)[0u64]; }
}
std::string_view<a> bad_restore_named<lifetime a, lifetime b>(std::vector<std::string_view<b>>&<b> list, std::string_view<a> other) {
  std::erased_object& object = std::erase_ref(list);
  unsafe { return std::restore_ref<std::vector<std::string_view<a>>>(object)[0u64]; }
}
uint64_t bad_any_static() {
  mut Texts list{};
  { std::string text{"text"}; list.push_back(text.view()); }
  Any<_> any{list};
  std::string_view<static> view = any.as<std::vector<std::string_view<static>>>()[0u64];
  return view.size();
}
std::string_view bad_any_out() {
  std::string text{"text"}; mut Texts list{}; list.push_back(text.view());
  Any<_> any{list};
  return any.as<Texts>()[0u64];
}
std::string_view<static> restore_static(Texts& list) {
  std::erased_object& object = std::erase_ref(list);
  unsafe { return std::restore_ref<std::vector<std::string_view<static>>>(object)[0u64]; }
}
uint64_t bad_static_caller() {
  mut std::string_view<static> out = "none";
  { std::string text{"text"}; mut Texts list{}; list.push_back(text.view()); out = restore_static(list); }
  return out.size();
}
uint64_t good_static_caller() { mut Texts list{}; list.push_back("text"); return restore_static(list).size(); }
uint64_t bad_cell_in_list() {
  mut std::vector<Cell> cells{}; cells.push_back(Cell("none"));
  { std::string text{"text"}; Any<_> any{cells}; std::string_view old = any.as<std::vector<Cell>>()[0u64].replace(text.view()); }
  return cells[0u64].replace("x").size();
}
class Wrap<lifetime a> { public: std::ref_cell<std::string_view<a>> cell; Wrap(std::string_view<a> t) : cell(std::ref_cell<std::string_view<a>>(t)) {} };
uint64_t bad_cell_in_class() {
  Wrap<_> wrap{"none"};
  { std::string text{"text"}; Any<_> any{wrap}; std::string_view old = any.as<Wrap>().cell.replace(text.view()); }
  return wrap.cell.replace("x").size();
}
class Link<lifetime r, lifetime a> { public: std::ref_cell<std::string_view<a>>&<r> cell; Link(std::ref_cell<std::string_view<a>>&<r> cell) : cell(cell) {} };
uint64_t bad_cell_behind_reference() {
  Cell cell{"none"}; Link<_, _> link{cell};
  { std::string text{"text"}; Any<_> any{link}; std::string_view old = any.as<Link>().cell.replace(text.view()); }
  return cell.replace("x").size();
}
uint64_t bad_cell_in_unique() {
  std::unique_ptr<Cell> cell = std::make_unique<Cell>("none");
  { std::string text{"text"}; Any<_> any{cell}; std::string_view old = any.as<std::unique_ptr<Cell>>()->replace(text.view()); }
  return cell->replace("x").size();
}
class Mixed<lifetime a, lifetime b> { public: std::string_view<a> fixed; std::ref_cell<std::string_view<b>> cell; Mixed(std::string_view<a> f, std::string_view<b> t) : fixed(f), cell(std::ref_cell<std::string_view<b>>(t)) {} };
Mixed<a, b>&<s> view_mixed<lifetime s, lifetime a, lifetime b>(std::erased_object&<s> object, Mixed<a, b>& witness) {
  unsafe { return std::restore_ref<Mixed<a, b>>(object); }
}
uint64_t bad_mixed_store() {
  Mixed<_, _> mixed{"fixed", "none"};
  { std::string text{"text"}; Any<_> any{mixed}; std::string_view old = any.as<Mixed>().cell.replace(text.view()); }
  return mixed.cell.replace("x").size();
}
uint64_t good_mixed_read() {
  std::string text{"text"};
  Mixed<_, _> mixed{text.view(), "none"};
  Any<_> any{mixed};
  return any.as<Mixed>().fixed.size();
}
class Sink<lifetime s> {
  mut std::erased_object&<s> object;
public:
  Sink(mut Writer&<s> w) : object(std::erase_mut(w)) {}
  void put(std::string_view<s> text) mut { unsafe { std::restore_mut<Writer<s>>(this.object).put(text); } }
};
class Folded<lifetime s> {
  mut std::erased_object&<s> object;
public:
  Folded(mut Writer<s>&<s> w) : object(std::erase_mut(w)) {}
  void put(std::string_view<s> text) mut { unsafe { std::restore_mut<Writer<s>>(this.object).put(text); } }
};
uint64_t bad_direct_in_class() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut Sink<_> sink{writer}; sink.put(text.view()); }
  return writer.size();
}
uint64_t bad_folded() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut Folded<_> sink{writer}; sink.put(text.view()); }
  return writer.size();
}
unsafe mut T&<a> restore_any<lifetime a, T>(mut std::erased_object&<a> object) {
  unsafe { return std::restore_mut<T>(object); }
}
uint64_t bad_unsafe_generic() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    unsafe { restore_any<Writer<_>>(object).put(text.view()); } }
  return writer.size();
}
uint64_t bad_unsafe_generic_list() {
  mut Texts list{};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(list);
    unsafe { restore_any<Texts>(object).push_back(text.view()); } }
  return list[0u64].size();
}
unsafe mut Writer& restore_writer_elided<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer>(object); return restored; }
}
uint64_t trusted_short_store() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"};
    mut std::erased_object& object = std::erase_mut(writer);
    unsafe { restore_writer_elided(object).put(text.view()); } }
  return writer.size();
}
uint64_t good_store() {
  std::string text{"text"};
  mut Writer<_> writer{"none"};
  { mut std::erased_object& object = std::erase_mut(writer);
    unsafe { restore_writer_elided(object).put(text.view()); } }
  return writer.size();
}
unsafe mut T& as<T>(mut std::erased_object& object) { unsafe { return std::restore_mut<T>(object); } }
unsafe void put_into<T>(mut std::erased_object& object, T next) { unsafe { std::restore_mut<T>(object) = next; } }
unsafe void put_like<T>(mut std::erased_object& object, T next, mut T& like) { unsafe { std::restore_mut<T>(object) = next; } }
uint64_t bad_generic_result() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    unsafe { as<Writer<_>>(object).put(text.view()); } }
  return writer.size();
}
uint64_t bad_generic_value() {
  mut std::string_view kept = "none";
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(kept);
    unsafe { put_into<std::string_view>(object, text.view()); } }
  return kept.size();
}
uint64_t bad_restored_as_other() {
  mut std::string_view kept = "none";
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(kept);
    unsafe { as<Writer<_>>(object).put(text.view()); } }
  return kept.size();
}
class Pair<lifetime a, lifetime b> {
  mut std::string_view<a> first;
  mut std::string_view<b> second;
public:
  Pair(std::string_view<a> first, std::string_view<b> second) : first(first), second(second) {}
  void put(std::string_view<b> next) mut { this.second = next; }
  uint64_t two() { return this.second.size(); }
};
unsafe mut Pair<a, _>& bad_half_written<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { return std::restore_mut<Pair<a, _>>(object); }
}
uint64_t bad_half_caller() {
  mut Pair<_, _> pair{"one", "none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(pair);
    unsafe { bad_half_written(object).put(text.view()); } }
  return pair.two();
}
struct Holds<lifetime a> { std::ref_cell<std::string_view<a>> cell; };
struct Refers<lifetime a, lifetime c> { std::ref_cell<std::string_view<a>>&<c> cell; Refers(std::ref_cell<std::string_view<a>>&<c> cell) : cell(cell) {} };
uint64_t bad_through_reference() {
  Cell cell{"none"};
  Refers<_, _> refers{cell};
  { std::string text{"text"}; std::erased_object& object = std::erase_ref(refers);
    unsafe { std::string_view old = std::restore_ref<Refers<_, _>>(object).cell.replace(text.view()); } }
  return cell.replace("x").size();
}
uint64_t bad_in_list() {
  mut std::vector<Cell> list{}; list.push_back(Cell("none"));
  { std::string text{"text"}; std::erased_object& object = std::erase_ref(list);
    unsafe { std::string_view old = std::restore_ref<std::vector<Cell>>(object)[0u64].replace(text.view()); } }
  return list[0u64].replace("x").size();
}
int main() { return 0; }
)gti",
               {{"Any::as", {accepted, unsupported}},
                {"Folded::put", {unsupported}},
                {"Sink::put", {unsupported}},
                {"as", {unsupported}},
                {"bad_any_out", {rejected}},
                {"bad_any_static", {rejected}},
                {"bad_cell_behind_reference", {unsupported}},
                {"bad_cell_in_class", {unsupported}},
                {"bad_cell_in_list", {unsupported}},
                {"bad_cell_in_unique", {unsupported}},
                {"bad_direct_in_class", {unsupported}},
                {"bad_folded", {rejected}},
                {"bad_generic_result", {unsupported}},
                {"bad_generic_value", {unsupported}},
                {"bad_half_caller", {unsupported}},
                {"bad_half_written", {unsupported}},
                {"bad_in_list", {unsupported}},
                {"bad_mixed_store", {unsupported}},
                {"bad_restore_static", {accepted}},
                {"bad_restored_as_other", {unsupported}},
                {"bad_static_caller", {rejected}},
                {"bad_store_inside", {unsupported}},
                {"bad_through_reference", {unsupported}},
                {"bad_unsafe_generic", {unsupported}},
                {"bad_unsafe_generic_list", {unsupported}},
                {"good_mixed_read", {unsupported}},
                {"good_static_caller", {rejected}},
                {"good_store", {unsupported}},
                {"put_in_b2", {unsupported}},
                {"put_into", {unsupported}},
                {"restore_any", {unsupported}},
                {"restore_writer", {unsupported}},
                {"restore_writer_elided", {unsupported}},
                {"trusted_short_store", {unsupported}},
                {"view_mixed", {unsupported}}},
               {});
}

GTI_UNIT_TEST(region_erased_a_mutex) {
  return check(R"gti(import std.memory;
import std.string;
import std.vector;
import std.ref_cell;
import std.mutex;
import std.utility;
using Texts = std::vector<std::string_view>;
using Cell = std::ref_cell<std::string_view>;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  uint64_t size() { return this.text.size(); }
};
class Holder<lifetime a> { public: mut std::string_view<a> text; Holder(std::string_view<a> text) : text(text) {} };
unsafe mut Writer<a>& restore_writer<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
class Any<lifetime s> {
  std::erased_object&<s> object;
public:
  Any<T>(T&<s> target) : object(std::erase_ref(target)) {}
  T&<s> as<T>() { unsafe { return std::restore_ref<T>(this.object); } }
};
uint64_t bad_mutex() {
  std::mutex<std::string_view> m{"none"};
  { std::string text{"text"}; Any<_> any{m}; mut auto guard = any.as<std::mutex<std::string_view>>().lock(); guard.get() = text.view(); }
  mut auto guard = m.lock();
  return guard.get().size();
}
int main() { return 0; }
)gti",
               {{"Any::as", {unsupported}},
                {"bad_mutex", {unsupported}},
                {"restore_writer", {unsupported}}},
               {}, true);
}

GTI_UNIT_TEST(region_erased_literals_and_names) {
  return check(R"gti(import std.memory;
import std.string;
import std.vector;
import std.utility;
import std.functional;
import std.span;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  uint64_t size() { return this.text.size(); }
};
class Keeps<lifetime s> {
  mut std::erased_object&<s> object;
public:
  Keeps(mut Writer<_>&<s> writer) : object(std::erase_mut(writer)) {}
  void put<lifetime t>(std::string_view<t> text) mut { unsafe { std::restore_mut<Writer<_>>(this.object).put(text); } }
};
class KeepsNamed<lifetime s, lifetime a> {
  mut std::erased_object&<s> object;
public:
  KeepsNamed(mut Writer<a>&<s> writer) : object(std::erase_mut(writer)) {}
  void put(std::string_view<a> text) mut requires outlives<s, a> { unsafe { std::restore_mut<Writer<a>>(this.object).put(text); } }
};
uint64_t bad_class_store() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut Keeps<_> keeps{writer}; keeps.put(text.view()); }
  return writer.size();
}
uint64_t bad_named_store() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut KeepsNamed<_, _> keeps{writer}; keeps.put(text.view()); }
  return writer.size();
}
uint64_t good_named_store() {
  std::string text{"text"};
  mut Writer<_> writer{"none"};
  { mut KeepsNamed<_, _> keeps{writer}; keeps.put(text.view()); }
  return writer.size();
}
using Texts = std::vector<std::string_view>;
std::string_view first(Texts& list) {
  std::erased_object& object = std::erase_ref(list);
  unsafe { return std::restore_ref<Texts>(object)[0u64]; }
}
uint64_t good_literal_list() { mut Texts list{}; list.push_back("text"); return first(list).size(); }
class Box<lifetime s> {
public:
  mut std::erased_object&<s> object;
  Box(mut std::erased_object&<s> object) : object(object) {}
};
unsafe mut Writer<a>& restore_writer_nested<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { return std::restore_mut<Writer<a>>(object); }
}
uint64_t bad_nested_direct() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"};
    mut Box<_> box{std::erase_mut(writer)};
    mut std::erased_object& outer = std::erase_mut(box);
    unsafe { mut Box<_>& inner = std::restore_mut<Box<_>>(outer);
      std::restore_mut<Writer<_>>(inner.object).put(text.view()); } }
  return writer.size();
}
class Pair<lifetime a, lifetime b> {
  mut std::string_view<a> first;
  mut std::string_view<b> second;
public:
  Pair(std::string_view<a> first, std::string_view<b> second) : first(first), second(second) {}
  void put(std::string_view<b> next) mut { this.second = next; }
  uint64_t one() { return this.first.size(); }
  uint64_t two() { return this.second.size(); }
};
unsafe mut Pair<a, b>& both<lifetime a, lifetime b>(mut std::erased_object&<a> object)
    requires outlives<a, b> {
  unsafe { return std::restore_mut<Pair<a, b>>(object); }
}
unsafe mut Pair<a, _>& bad_half_written<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { return std::restore_mut<Pair<a, _>>(object); }
}
Pair<_, _>& restore_shared(std::erased_object& object) {
  unsafe { return std::restore_ref<Pair<_, _>>(object); }
}
uint64_t bad_second_ended() {
  std::string long_text{"long"};
  mut Pair<_, _> pair{long_text.view(), "none"};
  { std::string text{"text"}; pair.put(text.view()); }
  std::erased_object& again = std::erase_ref(pair);
  return restore_shared(again).one();
}
uint64_t trusted_second_ended() {
  mut Pair<_, _> pair{"one", "none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(pair);
    unsafe { both(object).put(text.view()); } }
  return pair.two();
}
class Cell<lifetime a> {
  mut int&<a> value;
public:
  Cell(mut int&<a> value) : value(value) {}
  int read() { return this.value; }
  void add(int amount) mut { this.value += amount; }
};
unsafe Cell& relay_read(std::erased_object& object) {
  unsafe { Cell& cell = std::restore_ref<Cell>(object); return cell; }
}
unsafe mut Cell<a>&<e> relay_mut<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Cell<a>& cell = std::restore_mut<Cell<a>>(object); return cell; }
}
unsafe mut Writer<a>& restore_writer_leak<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { return std::restore_mut<Writer<a>>(object); }
}
unsafe mut Writer& bad_unwritten(mut std::erased_object& object) {
  unsafe { return std::restore_mut<Writer>(object); }
}
mut Writer<a>& safe_written<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { return restore_writer_leak(object); }
}
mut Writer& safe_unwritten(mut std::erased_object& object) {
  unsafe { return restore_writer_leak(object); }
}
mut Writer<a>& safe_direct<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { return std::restore_mut<Writer<a>>(object); }
}
unsafe mut Writer<b>& good_relay<lifetime b>(mut std::erased_object&<b> object) {
  unsafe { return restore_writer_leak(object); }
}
uint64_t bad_through_written() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    safe_written(object).put(text.view()); }
  return writer.size();
}
uint64_t bad_through_unwritten() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    safe_unwritten(object).put(text.view()); }
  return writer.size();
}
uint64_t bad_through_direct() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    safe_direct(object).put(text.view()); }
  return writer.size();
}
uint64_t good_through_relay() {
  mut Writer<_> writer{"none"};
  { mut std::erased_object& object = std::erase_mut(writer);
    unsafe { good_relay(object).put("text"); } }
  return writer.size();
}
class Slot<lifetime a> { public: mut std::string_view<a> text; Slot() : text("") {} };
uint64_t bad_through_pointer() {
  mut Slot<_> slot{};
  std::function_ptr<void(mut Slot<_>&, std::string_view)> put{[](mut Slot<_>& to, std::string_view text) -> void { to.text = text; }};
  { std::string text{"text"}; put(slot, text.view()); }
  return slot.text.size();
}
std::vector<int> made() { mut std::vector<int> list{}; list.push_back(1); return list; }
int bad_temporary() {
  std::span<int> view = made().as_span();
  return view[0u64];
}
int bad_ended() {
  mut std::vector<int> other{}; other.push_back(1);
  mut std::span<int> view = other.as_span();
  { mut std::vector<int> list{}; list.push_back(2); view = list.as_span(); }
  return view[0u64];
}
int bad_grown() {
  mut std::vector<int> list{}; list.push_back(1);
  std::span<int> view = list.as_span();
  list.push_back(2);
  return view[0u64];
}
uint64_t bad_text_ended() {
  mut std::vector<std::string_view> list{};
  { std::string text{"text"}; list.push_back(text.view()); }
  std::span<std::string_view> view = list.as_span();
  return view[0u64].size();
}
uint64_t bad_text_changed() {
  mut std::string text{"text"};
  mut std::vector<std::string_view> list{}; list.push_back(text.view());
  std::span<std::string_view> view = list.as_span();
  text.clear();
  return view[0u64].size();
}
uint64_t bad_text_copied_out() {
  mut std::string text{"text"};
  mut std::string_view copy = "";
  { mut std::vector<std::string_view> list{}; list.push_back(text.view());
    std::span<std::string_view> view = list.as_span(); copy = view[0u64]; }
  text.clear();
  return copy.size();
}
uint64_t good() {
  std::string text{"text"};
  mut std::vector<std::string_view> list{}; list.push_back(text.view());
  std::span<std::string_view> view = list.as_span();
  std::string_view copy = view[0u64];
  return copy.size() + view.size();
}
uint64_t good_copy_outlives_list() {
  std::string text{"text"};
  mut std::string_view copy = "";
  { mut std::vector<std::string_view> list{}; list.push_back(text.view());
    std::span<std::string_view> view = list.as_span(); copy = view[0u64]; }
  return copy.size();
}
int good_grown_after() {
  mut std::vector<int> list{}; list.push_back(1);
  { std::span<int> view = list.as_span(); if (view[0u64] != 1) { return 1; } }
  list.push_back(2);
  return int(list.size());
}
uint64_t bad_kept() {
  mut std::vector<std::string_view> list{};
  { std::string text{"text"};
    mut auto keep = [mut &list](std::string_view value) -> void { list.push_back(value); };
    mut std::function_ref<void(std::string_view) mut> call{keep};
    call(text.view()); }
  return list[0u64].size();
}
int good_thunk() {
  mut int kept = 1;
  mut auto keep = [mut &kept](int value) -> int { kept = value; return kept; };
  { mut std::function_ref<int(int) mut> call{keep}; if (call(2) != 2) { return 1; } }
  return kept;
}
unsafe mut Writer<a>& restore_writer<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
uint64_t trusted_short_store_writer() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"};
    mut std::erased_object& object = std::erase_mut(writer);
    unsafe { restore_writer(object).put(text.view()); } }
  return writer.size();
}
uint64_t good_store_writer() {
  std::string text{"text"};
  mut Writer<_> writer{"none"};
  { mut std::erased_object& object = std::erase_mut(writer);
    unsafe { restore_writer(object).put(text.view()); } }
  return writer.size();
}
class Counted<T> { int count; public: Counted(int count) : count(count) {} };
class Empty<T> { public: Empty() {} };
class Typed<lifetime s, T> {
  mut std::erased_object&<s> object;
public:
  Typed(mut T&<s> target) : object(std::erase_mut(target)) {}
};
void want_counted<lifetime a>(Counted<std::string_view<a>>& value, mut std::string_view<a>& exact) {}
void bad_counted<lifetime a>(Counted<std::string_view<static>>& value, mut std::string_view<a>& exact) { want_counted(value, exact); }
void want_empty<lifetime a>(Empty<std::string_view<a>>& value, mut std::string_view<a>& exact) {}
void good_empty<lifetime a>(Empty<std::string_view<static>>& value, mut std::string_view<a>& exact) { want_empty(value, exact); }
void want_typed<lifetime a>(Typed<_, std::string_view<a>>& value, mut std::string_view<a>& exact) {}
void bad_typed<lifetime a>(Typed<_, std::string_view<static>>& value, mut std::string_view<a>& exact) { want_typed(value, exact); }
void want_mutable_span<lifetime a>(std::mutable_span<std::string_view<a>>& value, mut std::string_view<a>& exact) {}
void bad_mutable_span<lifetime a>(std::mutable_span<std::string_view<static>>& value, mut std::string_view<a>& exact) { want_mutable_span(value, exact); }
void want_span<lifetime a>(std::span<std::string_view<a>>& value, mut std::string_view<a>& exact) {}
void good_span<lifetime a>(std::span<std::string_view<static>>& value, mut std::string_view<a>& exact) { want_span(value, exact); }
void want_function_ref<lifetime a>(std::function_ref<void(std::string_view<a>)>& value, mut std::string_view<a>& exact) {}
void bad_function_ref<lifetime a>(std::function_ref<void(std::string_view<static>)>& value, mut std::string_view<a>& exact) { want_function_ref(value, exact); }
void want_function_ref_result<lifetime a>(std::function_ref<std::string_view<a>()>& value, mut std::string_view<a>& exact) {}
// A reference to a callable object retains its exact output signature.
// This is not a new adapted function pointer with a shortened result lifetime.
void bad_function_ref_result<lifetime a>(std::function_ref<std::string_view<static>()>& value, mut std::string_view<a>& exact) { want_function_ref_result(value, exact); }
void good_function_ref_result_exact<lifetime a>(std::function_ref<std::string_view<a>()>& value, mut std::string_view<a>& exact) { want_function_ref_result(value, exact); }
int main() { return 0; }
)gti",
               {{"Keeps::put", {unsupported}},
                {"KeepsNamed::put", {unsupported}},
                {"bad_class_store", {unsupported}},
                {"bad_counted", {rejected}},
                {"bad_ended", {rejected}},
                {"bad_function_ref", {rejected}},
                {"bad_grown", {rejected}},
                {"bad_half_written", {unsupported}},
                {"bad_kept", {unsupported}},
                {"bad_mutable_span", {rejected}},
                {"bad_named_store", {rejected}},
                {"bad_nested_direct", {unsupported}},
                {"bad_second_ended", {rejected}},
                {"bad_temporary", {rejected}},
                {"bad_text_changed", {rejected}},
                {"bad_text_copied_out", {rejected}},
                {"bad_text_ended", {rejected}},
                {"bad_through_direct", {unsupported}},
                {"bad_through_pointer", {rejected}},
                {"bad_through_unwritten", {unsupported}},
                {"bad_through_written", {unsupported}},
                {"bad_typed", {rejected}},
                {"bad_unwritten", {unsupported}},
                {"both", {unsupported}},
                {"good", {accepted}},
                {"good_copy_outlives_list", {accepted}},
                {"good_empty", {accepted}},
                {"bad_function_ref_result", {rejected}},
                {"good_function_ref_result_exact", {accepted}},
                {"good_grown_after", {accepted}},
                {"good_literal_list", {accepted}},
                {"good_named_store", {rejected}},
                {"good_relay", {unsupported}},
                {"good_span", {accepted}},
                {"good_store_writer", {unsupported}},
                {"good_through_relay", {unsupported}},
                {"good_thunk", {accepted}},
                {"relay_mut", {unsupported}},
                {"restore_writer", {unsupported}},
                {"restore_writer_leak", {unsupported}},
                {"restore_writer_nested", {unsupported}},
                {"safe_direct", {unsupported}},
                {"safe_unwritten", {unsupported}},
                {"safe_written", {unsupported}},
                {"trusted_second_ended", {unsupported}},
                {"trusted_short_store_writer", {unsupported}},
                {"want_function_ref", {accepted}},
                {"want_function_ref_result", {accepted}}},
               {});
}

GTI_UNIT_TEST(region_erased_each_instance) {
  return check(R"gti(import std.memory;
import std.ref_cell;
import std.string;
import std.vector;
struct Writer<lifetime a> {
  mut int&<a> value;
  Writer(mut int&<a> source) : value(source) {}
  void increment() mut { this.value += 1; }
};
unsafe mut Writer<a>&<e> restore_writer_b20<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe {
    mut Writer<a>& restored = std::restore_mut<Writer<a>>(object);
    return restored;
  }
}
struct Reader {
  int& value;
  Reader(int& source) : value(source) {}
  int read() { return this.value; }
};
unsafe Reader& restore_reader(std::erased_object& object) {
  unsafe { Reader& restored = std::restore_ref<Reader>(object); return restored; }
}
unsafe mut Writer<a>&<e> restore_writer_named1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut Writer<a>& restore_writer<lifetime a>(mut std::erased_object&<a> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
using Cell = std::ref_cell<std::string_view>;
void store_mut<T>(mut T& target, T value) {
  mut std::erased_object& object = std::erase_mut(target);
  unsafe { mut T& restored = std::restore_mut<T>(object); restored = value; }
}
bool same_ref<T>(T& target) {
  std::erased_object& object = std::erase_ref(target);
  unsafe { T& restored = std::restore_ref<T>(object); T& again = restored; }
  return true;
}
int good_int() { mut int number = 1; store_mut<int>(number, 2); return number; }
uint64_t bad_text() {
  mut std::string_view kept = "none";
  { std::string text{"text"}; store_mut<std::string_view>(kept, text.view()); }
  return kept.size();
}
bool good_read_text() { std::string_view text = "text"; return same_ref<std::string_view>(text); }
bool good_cell() { Cell cell{"none"}; return same_ref<Cell>(cell); }
int main() { return 0; }
)gti",
               {{"good_cell", {accepted}},
                {"bad_text", {rejected}},
                {"good_int", {accepted}},
                {"good_read_text", {accepted}},
                {"restore_writer", {unsupported}},
                {"restore_writer_b20", {unsupported}},
                {"restore_writer_named1", {unsupported}},
                {"same_ref", {accepted}},
                {"store_mut", {accepted, unsupported}}},
               {});
}

GTI_UNIT_TEST(region_erased_parameters_that_erase) {
  return check(R"gti(import std.memory;
import std.string;
import std.vector;
import std.ref_cell;
import std.mutex;
import std.utility;
using Texts = std::vector<std::string_view>;
using Cell = std::ref_cell<std::string_view>;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  uint64_t size() { return this.text.size(); }
  std::string_view<a> text_of() { return this.text; }
};
class Holder<lifetime a> { public: mut std::string_view<a> text; Holder(std::string_view<a> text) : text(text) {} };
unsafe mut Writer<a>&<e> restore_writer_p10<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
class Any<lifetime s> {
  std::erased_object&<s> object;
public:
  Any<T>(T&<s> target) : object(std::erase_ref(target)) {}
  T&<s> as<T>() { unsafe { return std::restore_ref<T>(this.object); } }
};
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p10<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store(mut std::unique_ptr<Writer>& w, std::string_view text) { mut std::erased_object& object = std::erase_mut(*w); unsafe { restore_writer_p10(object).put(text); } }
uint64_t bad_caller() { mut std::unique_ptr<Writer<_>> w = std::make_unique<Writer<_>>("none"); { std::string text{"text"}; store(w, text.view()); } return w->size(); }
unsafe mut Writer<a>&<e> restore_writer_p1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_p1(mut Writer& w, std::string_view text) { mut std::erased_object& object = std::erase_mut(w); unsafe { restore_writer_p1(object).put(text); } }
uint64_t bad_caller_p1() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_p1(writer, text.view()); } return writer.size(); }
uint64_t good_caller() { std::string text{"text"}; mut Writer<_> writer{"none"}; store_p1(writer, text.view()); return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_p2<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p2<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_p2<lifetime a>(mut Writer<a>& w, std::string_view<a> text) { mut std::erased_object& object = std::erase_mut(w); unsafe { restore_writer_p2(object).put(text); } }
uint64_t bad_caller_p2() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_p2(writer, text.view()); } return writer.size(); }
uint64_t good_caller_p2() { std::string text{"text"}; mut Writer<_> writer{"none"}; store_p2(writer, text.view()); return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_p3<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p3<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_p3(mut Writer& w, std::string_view text) { unsafe { restore_writer_p3(std::erase_mut(w)).put(text); } }
uint64_t bad_caller_p3() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_p3(writer, text.view()); } return writer.size(); }
uint64_t good_caller_p3() { std::string text{"text"}; mut Writer<_> writer{"none"}; store_p3(writer, text.view()); return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_p4<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p4<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_p4(mut Writer& w, std::string_view text) { mut Writer& again = w; mut std::erased_object& object = std::erase_mut(again); unsafe { restore_writer_p4(object).put(text); } }
uint64_t bad_caller_p4() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_p4(writer, text.view()); } return writer.size(); }
uint64_t good_caller_p4() { std::string text{"text"}; mut Writer<_> writer{"none"}; store_p4(writer, text.view()); return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_p5<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p5<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
mut Writer& same(mut Writer& w) { return w; }
void store_p5(mut Writer& w, std::string_view text) { mut std::erased_object& object = std::erase_mut(same(w)); unsafe { restore_writer_p5(object).put(text); } }
uint64_t bad_caller_p5() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_p5(writer, text.view()); } return writer.size(); }
uint64_t good_caller_p5() { std::string text{"text"}; mut Writer<_> writer{"none"}; store_p5(writer, text.view()); return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_p6<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p6<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
class Keeper<lifetime a> { public: mut Writer<a> writer; Keeper(std::string_view<a> t) : writer(Writer<a>(t)) {}
  void store(std::string_view text) mut { mut std::erased_object& object = std::erase_mut(this.writer); unsafe { restore_writer_p6(object).put(text); } } };
uint64_t bad_caller_p6() { mut Keeper<_> k{"none"}; { std::string text{"text"}; k.store(text.view()); } return k.writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_p8<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p8<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_p8(mut std::vector<Writer>& ws, std::string_view text) { mut std::erased_object& object = std::erase_mut(ws[0u64]); unsafe { restore_writer_p8(object).put(text); } }
uint64_t bad_caller_p8() { mut std::vector<Writer<_>> ws{}; ws.push_back(Writer<_>("none")); { std::string text{"text"}; store_p8(ws, text.view()); } return ws[0u64].size(); }
unsafe mut Writer<a>&<e> restore_writer_p9<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p9<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_p9(mut std::vector<Writer>& ws, std::string_view text) { for (mut auto& w : ws) { mut std::erased_object& object = std::erase_mut(w); unsafe { restore_writer_p9(object).put(text); } } }
uint64_t bad_caller_p9() { mut std::vector<Writer<_>> ws{}; ws.push_back(Writer<_>("none")); { std::string text{"text"}; store_p9(ws, text.view()); } return ws[0u64].size(); }
unsafe mut Writer<a>&<e> restore_writer_q1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_q1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
class Outer<lifetime a> { public: mut std::vector<std::string_view<a>>&<a> inner; Outer(mut std::vector<std::string_view<a>>&<a> inner) : inner(inner) {} };
unsafe mut Outer<a>& restore_outer<lifetime a>(mut std::erased_object&<a> object) { unsafe { return std::restore_mut<Outer<a>>(object); } }
void store_q1(mut Texts& list, std::string_view text) { mut Outer<_> outer{list}; mut std::erased_object& object = std::erase_mut(outer); unsafe { restore_outer(object).inner.push_back(text); } }
uint64_t bad_caller_q1() { mut Texts list{}; { std::string text{"text"}; store_q1(list, text.view()); } return list[0u64].size(); }
unsafe mut Writer<a>&<e> restore_writer_q3<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_q3<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_q3(mut Writer& w, std::string_view text) { mut Writer<_> local{"none"}; mut std::erased_object& object = std::erase_mut(local); unsafe { restore_writer_q3(object).put(text); } w.put(local.text_of()); }
uint64_t bad_caller_q3() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_q3(writer, text.view()); } return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_r1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_r1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_r1(mut std::erased_object& given, std::string_view text) { mut Writer<_> local{"none"}; mut std::erased_object& mine = std::erase_mut(local); unsafe { restore_writer_r1(given).put(text); } }
uint64_t bad_caller_r1() { mut Writer<_> writer{"none"}; { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer); store_r1(object, text.view()); } return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_r4<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_r4<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
class Sink<lifetime s> { public: mut std::erased_object&<s> object; Sink(mut Writer&<s> w) : object(std::erase_mut(w)) {} };
void store_r4(mut Writer& w, std::string_view text) { mut Sink<_> sink{w}; unsafe { restore_writer_r4(sink.object).put(text); } }
uint64_t bad_caller_r4() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_r4(writer, text.view()); } return writer.size(); }
uint64_t bad_local_sink() { mut Writer<_> writer{"none"}; { std::string text{"text"}; mut Sink<_> sink{writer}; unsafe { restore_writer_r4(sink.object).put(text.view()); } } return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_r5<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_r5<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
mut std::erased_object& wrap(mut Writer& w) { return std::erase_mut(w); }
uint64_t bad_helper() { mut Writer<_> writer{"none"}; { std::string text{"text"}; unsafe { restore_writer_r5(wrap(writer)).put(text.view()); } } return writer.size(); }
int main() { return 0; }
)gti",
               {{"Keeper::store", {unsupported}},
                {"bad_caller", {unsupported}},
                {"bad_caller_p1", {unsupported}},
                {"bad_caller_p2", {rejected}},
                {"bad_caller_p3", {unsupported}},
                {"bad_caller_p4", {unsupported}},
                {"bad_caller_p5", {unsupported}},
                {"bad_caller_p6", {unsupported}},
                {"bad_caller_p8", {unsupported}},
                {"bad_caller_p9", {unsupported}},
                {"bad_caller_q1", {rejected}},
                {"bad_caller_q3", {unsupported}},
                {"bad_caller_r1", {unsupported}},
                {"bad_caller_r4", {unsupported}},
                {"bad_helper", {unsupported}},
                {"bad_local_sink", {unsupported}},
                {"good_caller", {unsupported}},
                {"good_caller_p2", {unsupported}},
                {"good_caller_p3", {unsupported}},
                {"good_caller_p4", {unsupported}},
                {"good_caller_p5", {unsupported}},
                {"restore_list_p1", {unsupported}},
                {"restore_list_p10", {unsupported}},
                {"restore_list_p2", {unsupported}},
                {"restore_list_p3", {unsupported}},
                {"restore_list_p4", {unsupported}},
                {"restore_list_p5", {unsupported}},
                {"restore_list_p6", {unsupported}},
                {"restore_list_p8", {unsupported}},
                {"restore_list_p9", {unsupported}},
                {"restore_list_q1", {unsupported}},
                {"restore_list_q3", {unsupported}},
                {"restore_list_r1", {unsupported}},
                {"restore_list_r4", {unsupported}},
                {"restore_list_r5", {unsupported}},
                {"restore_outer", {unsupported}},
                {"restore_writer_p1", {unsupported}},
                {"restore_writer_p10", {unsupported}},
                {"restore_writer_p2", {unsupported}},
                {"restore_writer_p3", {unsupported}},
                {"restore_writer_p4", {unsupported}},
                {"restore_writer_p5", {unsupported}},
                {"restore_writer_p6", {unsupported}},
                {"restore_writer_p8", {unsupported}},
                {"restore_writer_p9", {unsupported}},
                {"restore_writer_q1", {unsupported}},
                {"restore_writer_q3", {unsupported}},
                {"restore_writer_r1", {unsupported}},
                {"restore_writer_r4", {unsupported}},
                {"restore_writer_r5", {unsupported}},
                {"same", {rejected}},
                {"store", {unsupported}},
                {"store_p1", {unsupported}},
                {"store_p2", {unsupported}},
                {"store_p3", {unsupported}},
                {"store_p4", {unsupported}},
                {"store_p5", {unsupported}},
                {"store_p8", {unsupported}},
                {"store_p9", {unsupported}},
                {"store_q1", {unsupported}},
                {"store_q3", {unsupported}},
                {"store_r1", {unsupported}},
                {"store_r4", {unsupported}}},
               {});
}

GTI_UNIT_TEST(region_erased_objects_that_escape) {
  return check(R"gti(import std.memory;
import std.string;
import std.vector;
import std.ref_cell;
import std.mutex;
import std.utility;
using Texts = std::vector<std::string_view>;
using Cell = std::ref_cell<std::string_view>;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  uint64_t size() { return this.text.size(); }
  std::string_view<a> text_of() { return this.text; }
};
class Holder<lifetime a> { public: mut std::string_view<a> text; Holder(std::string_view<a> text) : text(text) {} };
unsafe mut Writer<a>&<e> restore_writer_p7<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
class Any<lifetime s> {
  std::erased_object&<s> object;
public:
  Any<T>(T&<s> target) : object(std::erase_ref(target)) {}
  T&<s> as<T>() { unsafe { return std::restore_ref<T>(this.object); } }
};
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_p7<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
class Keeper<lifetime a> { public: mut Writer<a> writer; Keeper(std::string_view<a> t) : writer(Writer<a>(t)) {} };
void store_p7(mut Keeper& k, std::string_view text) { mut std::erased_object& object = std::erase_mut(k.writer); unsafe { restore_writer_p7(object).put(text); } }
uint64_t bad_caller_p7() { mut Keeper<_> k{"none"}; { std::string text{"text"}; store_p7(k, text.view()); } return k.writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_q2<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_q2<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
class Outer<lifetime r, lifetime a> { public: mut std::vector<std::string_view<a>>&<r> inner; Outer(mut std::vector<std::string_view<a>>&<r> inner) : inner(inner) {} };
unsafe mut Outer<a, a>& restore_outer_q2<lifetime a>(mut std::erased_object&<a> object) { unsafe { return std::restore_mut<Outer<a, a>>(object); } }
void store_q2(mut Texts& list, std::string_view text) { mut Outer<_, _> outer{list}; mut std::erased_object& object = std::erase_mut(outer); unsafe { restore_outer_q2(object).inner.push_back(text); } }
uint64_t bad_caller_q2() { mut Texts list{}; { std::string text{"text"}; store_q2(list, text.view()); } return list[0u64].size(); }
unsafe mut Writer<a>&<e> restore_writer_r6<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_r6<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
mut Writer<static> global_writer{"none"};
void store_r6(std::string_view text) { mut std::erased_object& object = std::erase_mut(global_writer); unsafe { restore_writer_r6(object).put(text); } }
uint64_t bad_caller_r6() { { std::string text{"text"}; store_r6(text.view()); } return global_writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_r7<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_r7<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
std::string_view local_then_out(std::string_view text) { mut Writer<_> local{"none"}; { mut std::erased_object& object = std::erase_mut(local); unsafe { restore_writer_r7(object).put(text); } } return local.text_of(); }
std::string_view<static> bad_widen(std::string_view text) { mut Writer<static> local{"none"}; { mut std::erased_object& object = std::erase_mut(local); unsafe { restore_writer_r7(object).put(text); } } return local.text_of(); }
uint64_t bad_caller_r7() { mut std::string_view<static> out = "none"; { std::string text{"text"}; out = bad_widen(text.view()); } return out.size(); }
unsafe mut Writer<a>&<e> restore_writer_s1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_s1<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
class Sink<lifetime s> { public: mut std::erased_object&<s> object; Sink(mut Writer&<s> w) : object(std::erase_mut(w)) {} mut std::erased_object& get() mut { return this.object; } };
void store_s1(mut Sink& sink, std::string_view text) { unsafe { restore_writer_s1(sink.object).put(text); } }
uint64_t bad_caller_s1() { mut Writer<_> writer{"none"}; { std::string text{"text"}; mut Sink<_> sink{writer}; store_s1(sink, text.view()); } return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_s2<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_s2<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_s2(mut Sink& sink, std::string_view text) { unsafe { restore_writer_s2(sink.get()).put(text); } }
uint64_t bad_caller_s2() { mut Writer<_> writer{"none"}; { std::string text{"text"}; mut Sink<_> sink{writer}; store_s2(sink, text.view()); } return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_s3<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_s3<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_s3(mut Sink sink, std::string_view text) { unsafe { restore_writer_s3(sink.object).put(text); } }
uint64_t bad_caller_s3() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_s3(Sink<_>(writer), text.view()); } return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_s4<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_s4<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_s4(mut Writer& w, std::string_view text) { mut Sink<_> sink{w}; mut std::erased_object& object = sink.get(); unsafe { restore_writer_s4(object).put(text); } }
uint64_t bad_caller_s4() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_s4(writer, text.view()); } return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_s5<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_s5<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
mut std::erased_object& wrap(mut Writer& w) { return std::erase_mut(w); }
void store_s5(mut Writer& w, std::string_view text) { unsafe { restore_writer_s5(wrap(w)).put(text); } }
uint64_t bad_caller_s5() { mut Writer<_> writer{"none"}; { std::string text{"text"}; store_s5(writer, text.view()); } return writer.size(); }
unsafe mut Writer<a>&<e> restore_writer_s6<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_s6<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_s6(Writer w0, mut std::vector<std::string_view>& out, std::string_view text) { mut Writer<_> w = std::move(w0); mut std::erased_object& object = std::erase_mut(w); unsafe { restore_writer_s6(object).put(text); } out.push_back(w.text_of()); }
uint64_t bad_caller_s6() { mut Texts out{}; { std::string text{"text"}; store_s6(Writer<_>("none"), out, text.view()); } return out[0u64].size(); }
unsafe mut Writer<a>&<e> restore_writer_s7<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_s7<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
void store_s7(mut Texts& out, std::string_view text) { mut Texts local{}; { mut std::erased_object& object = std::erase_mut(local); unsafe { restore_list_s7(object).push_back(text); } } out.push_back(local[0u64]); }
uint64_t bad_caller_s7() { mut Texts out{}; { std::string text{"text"}; store_s7(out, text.view()); } return out[0u64].size(); }
unsafe mut Writer<a>&<e> restore_writer_s8<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { mut Writer<a>& restored = std::restore_mut<Writer<a>>(object); return restored; }
}
unsafe mut std::vector<std::string_view<a>>&<e> restore_list_s8<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<std::vector<std::string_view<a>>>(object); }
}
Writer<static> make(std::string_view text) { mut Writer<static> local{"none"}; { mut std::erased_object& object = std::erase_mut(local); unsafe { restore_writer_s8(object).put(text); } } return local; }
uint64_t bad_caller_s8() { mut Writer<static> w{"none"}; { std::string text{"text"}; w = make(text.view()); } return w.size(); }
int main() { return 0; }
)gti",
               {{"bad_caller_p7", {unsupported}},
                {"bad_caller_q2", {unsupported}},
                {"bad_caller_r6", {unsupported}},
                {"bad_caller_r7", {unsupported}},
                {"bad_caller_s1", {unsupported}},
                {"bad_caller_s2", {unsupported}},
                {"bad_caller_s3", {unsupported}},
                {"bad_caller_s4", {unsupported}},
                {"bad_caller_s5", {unsupported}},
                {"bad_caller_s6", {unsupported}},
                {"bad_caller_s7", {unsupported}},
                {"bad_caller_s8", {unsupported}},
                {"bad_widen", {unsupported}},
                {"local_then_out", {unsupported}},
                {"make", {unsupported}},
                {"restore_list_p7", {unsupported}},
                {"restore_list_q2", {unsupported}},
                {"restore_list_r6", {unsupported}},
                {"restore_list_r7", {unsupported}},
                {"restore_list_s1", {unsupported}},
                {"restore_list_s2", {unsupported}},
                {"restore_list_s3", {unsupported}},
                {"restore_list_s4", {unsupported}},
                {"restore_list_s5", {unsupported}},
                {"restore_list_s6", {unsupported}},
                {"restore_list_s7", {unsupported}},
                {"restore_list_s8", {unsupported}},
                {"restore_outer_q2", {unsupported}},
                {"restore_writer_p7", {unsupported}},
                {"restore_writer_q2", {unsupported}},
                {"restore_writer_r6", {unsupported}},
                {"restore_writer_r7", {unsupported}},
                {"restore_writer_s1", {unsupported}},
                {"restore_writer_s2", {unsupported}},
                {"restore_writer_s3", {unsupported}},
                {"restore_writer_s4", {unsupported}},
                {"restore_writer_s5", {unsupported}},
                {"restore_writer_s6", {unsupported}},
                {"restore_writer_s7", {unsupported}},
                {"restore_writer_s8", {unsupported}},
                {"store_p7", {unsupported}},
                {"store_q2", {unsupported}},
                {"store_r6", {unsupported}},
                {"store_s1", {unsupported}},
                {"store_s2", {unsupported}},
                {"store_s3", {unsupported}},
                {"store_s4", {unsupported}},
                {"store_s5", {unsupported}},
                {"store_s6", {unsupported}},
                {"store_s7", {unsupported}}},
               {});
}

GTI_UNIT_TEST(region_erased_two_lifetimes) {
  return check(R"gti(import std.memory;
import std.string;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  uint64_t size() { return this.text.size(); }
};
unsafe mut Writer<a>& restore_writer_leak<lifetime a>(mut std::erased_object& object) {
  unsafe { return std::restore_mut<Writer<a>>(object); }
}
unsafe mut Writer& bad_unwritten(mut std::erased_object& object) {
  unsafe { return std::restore_mut<Writer>(object); }
}
mut Writer<a>& safe_written_leak<lifetime a>(mut std::erased_object& object) {
  unsafe { return restore_writer_leak(object); }
}
mut Writer& safe_unwritten_leak(mut std::erased_object& object) {
  unsafe { return restore_writer_leak(object); }
}
mut Writer<a>& safe_direct_leak<lifetime a>(mut std::erased_object& object) {
  unsafe { return std::restore_mut<Writer<a>>(object); }
}
unsafe mut Writer<b>& good_relay_leak<lifetime b>(mut std::erased_object& object) {
  unsafe { return restore_writer_leak(object); }
}
uint64_t bad_through_written() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    safe_written_leak(object).put(text.view()); }
  return writer.size();
}
uint64_t bad_through_unwritten() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    safe_unwritten_leak(object).put(text.view()); }
  return writer.size();
}
uint64_t bad_through_direct() {
  mut Writer<_> writer{"none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(writer);
    safe_direct_leak(object).put(text.view()); }
  return writer.size();
}
uint64_t good_through_relay() {
  mut Writer<_> writer{"none"};
  { mut std::erased_object& object = std::erase_mut(writer);
    unsafe { good_relay_leak(object).put("text"); } }
  return writer.size();
}
int main() { return 0; }
)gti",
               {{"bad_through_direct", {unsupported}},
                {"bad_through_unwritten", {unsupported}},
                {"bad_through_written", {unsupported}},
                {"bad_unwritten", {unsupported}},
                {"good_relay_leak", {unsupported}},
                {"good_through_relay", {unsupported}},
                {"restore_writer_leak", {unsupported}},
                {"safe_direct_leak", {unsupported}},
                {"safe_unwritten_leak", {unsupported}},
                {"safe_written_leak", {unsupported}}},
               {});
}

GTI_UNIT_TEST(region_erased_a_byte_buffer) {
  return check(R"gti(import std.memory;
import std.string;
class Writer<lifetime a> {
  mut std::string_view<a> text;
public:
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  std::string_view<a> text_of() { return this.text; }
  uint64_t size() { return this.text.size(); }
};
unsafe mut Writer<a>&<e> restore_writer_buffer<lifetime e, lifetime a>(mut std::erased_object&<e> object) {
  unsafe { return std::restore_mut<Writer<a>>(object); }
}
class Raw { public: mut Writer<static>* writer = nullptr; Raw(mut Writer<static>* writer) : writer(writer) {} };
std::string_view<static> bad_buffer(std::string_view text) {
  mut uint8_t[64] buffer = {};
  mut std::erased_object& object = std::erase_mut(buffer);
  unsafe { restore_writer_buffer(object).put(text); return restore_writer_buffer(object).text_of(); }
}
std::string_view<static> bad_raw(mut Raw& raw, std::string_view text) {
  mut std::erased_object& object = std::erase_mut(raw);
  unsafe { restore_writer_buffer(object).put(text); return restore_writer_buffer(object).text_of(); }
}
std::string_view<static> bad_twice(mut std::erased_object& inner, std::string_view text) {
  unsafe { restore_writer_buffer(inner).put(text); return restore_writer_buffer(inner).text_of(); }
}
int good_int_buffer() {
  mut uint8_t[64] buffer = {};
  mut std::erased_object& object = std::erase_mut(buffer);
  unsafe { mut int& number = std::restore_mut<int>(object); number = 3; return number; }
}
int main() { return 0; }
)gti",
               {{"bad_buffer", {unsupported}},
                {"bad_raw", {unsupported}},
                {"bad_twice", {unsupported}},
                {"good_int_buffer", {accepted}},
                {"restore_writer_buffer", {unsupported}}},
               {});
}

// An object that holds a reference can be neither assigned nor moved to another
// place. A borrow beside the reference can still be replaced, and unsafe code
// can build another object in the storage of the first.
GTI_UNIT_TEST(region_erased_beside_a_reference) {
  return check(R"gti(import std.functional;
import std.memory;
import std.span;
import std.string;
import std.string_view;
import std.vector;
class Named { int& of; public: mut std::string_view text; Named(int& of, std::string_view text) : of(of), text(text) {} };
class Writer { public: mut int& at; Writer(mut int& at) : at(at) {} };
unsafe mut Named& restore_named(mut std::erased_object& object) { unsafe { return std::restore_mut<Named>(object); } }
unsafe mut Writer& restore_writer(mut std::erased_object& object) { unsafe { return std::restore_mut<Writer>(object); } }
uint64_t bad_view_beside_a_reference() {
  int count = 0; mut Named named{count, "none"};
  { std::string text{"text"}; mut std::erased_object& object = std::erase_mut(named);
    unsafe { restore_named(object).text = text.view(); } }
  return named.text.size();
}
void closure_with_a_span(std::span<int> values, mut int& calls) {
  mut auto count = [values, mut &calls]() -> int {
    calls += values[0u64];
    return calls;
  };
  mut std::function_ref<int() mut> view{count};
  int first = view();
}
void build(mut std::erased_object &object, mut int &to) {
  unsafe {
    mut Writer &writer = restore_writer(object);
    std::destroy_at(&writer);
    std::initialize_owned_at(&writer, writer, Writer(to));
  }
}
int bad_built_in_place() {
  mut int count = 4;
  mut Writer writer{count};
  {
    mut int inner = 1;
    mut std::erased_object &object = std::erase_mut(writer);
    build(object, inner);
  }
  return writer.at;
}
int main() { return 0; }
)gti",
               {{"bad_view_beside_a_reference", {unsupported}},
                {"build", {unsupported}},
                {"restore_named", {unsupported}},
                {"restore_writer", {unsupported}}},
               {"restore_named", "restore_writer"});
}

// `Named` shows no lifetime, but its field keeps a borrow.
GTI_UNIT_TEST(region_erased_without_a_shown_lifetime) {
  return check(R"gti(import std.memory;
import std.string;
import std.string_view;
struct Named { mut std::string_view name = ""; public: Named() = default; };
struct Outer { mut Named inner{}; mut int n = 0; public: Outer() = default; };
void store_name(mut std::erased_object& object, std::string_view text) {
  unsafe { std::restore_mut<Named>(object).name = text; }
}
void store_inner(mut std::erased_object& object, std::string_view text) {
  unsafe { std::restore_mut<Outer>(object).inner.name = text; }
}
uint64_t bad_nested() {
  mut Outer named{};
  { std::string text{"a longer text than fits inside"}; mut std::erased_object& object = std::erase_mut(named); store_inner(object, text.view()); }
  return named.inner.name.size();
}
uint64_t bad_field() {
  mut Named named{};
  { std::string text{"a longer text than fits inside"}; mut std::erased_object& object = std::erase_mut(named); store_name(object, text.view()); }
  return named.name.size();
}
int main() { return 0; }
)gti",
               {{"bad_field", {unsupported}},
                {"bad_nested", {unsupported}},
                {"store_inner", {unsupported}},
                {"store_name", {unsupported}}},
               {"store_inner", "store_name"});
}

// What is read out of a restored object and kept can be used only as long as
// the reference that was erased.
GTI_UNIT_TEST(region_erased_keeping_what_was_read) {
  return check(R"gti(import std.memory;
import std.string;
import std.string_view;
class Writer { public: mut std::string_view text; Writer(std::string_view text) : text(text) {} };
int bad_owner_changed() {
  mut std::string s{"a text long enough to be on the heap"}; Writer o{s.view()};
  std::erased_object& e = std::erase_ref(o);
  mut std::string_view t = ""; unsafe { t = std::restore_ref<Writer>(e).text; }
  s.push_back('!');
  return int(t.size());
}
int good_owner_changed_after() {
  mut std::string s{"a text long enough to be on the heap"}; Writer o{s.view()};
  std::erased_object& e = std::erase_ref(o);
  mut std::string_view t = ""; unsafe { t = std::restore_ref<Writer>(e).text; }
  int size = int(t.size());
  s.push_back('!');
  return size;
}
int bad_own_text() {
  mut std::string o{"a text long enough to be on the heap"}; mut std::erased_object& e = std::erase_mut(o);
  mut std::string_view t = ""; unsafe { t = std::restore_mut<std::string>(e).view(); }
  o.push_back('!');
  return int(t.size());
}
int good_own_text() {
  mut std::string o{"a text long enough to be on the heap"}; mut std::erased_object& e = std::erase_mut(o);
  mut std::string_view t = ""; unsafe { t = std::restore_mut<std::string>(e).view(); }
  int size = int(t.size());
  o.push_back('!');
  return size;
}
int bad_object_ended() {
  mut std::string_view t = "";
  { std::string s{"a text long enough to be on the heap"}; Writer o{s.view()};
    std::erased_object& e = std::erase_ref(o);
    unsafe { t = std::restore_ref<Writer>(e).text; } }
  return int(t.size());
}
int bad_changeable() {
  mut std::string s{"a text long enough to be on the heap"}; mut Writer o{s.view()};
  mut std::erased_object& e = std::erase_mut(o);
  mut std::string_view t = ""; unsafe { t = std::restore_mut<Writer>(e).text; }
  s.push_back('!');
  return int(t.size());
}
int main() { return 0; }
)gti",
               {{"bad_owner_changed", {rejected}},
                {"good_owner_changed_after", {accepted}},
                {"bad_own_text", {rejected}},
                {"good_own_text", {accepted}},
                {"bad_object_ended", {rejected}},
                {"bad_changeable", {rejected}}},
               {});
}

// The rule has to hold for each instance, also in a generic body that both
// restores and stores. `bad_texts` has to be stopped, the others need not be.
GTI_UNIT_TEST(region_erased_waits_for_generic_store) {
  return check(R"gti(import std.memory;
import std.string;
import std.vector;
import std.ref_cell;
import std.optional;
import std.utility;
using Texts = std::vector<std::string_view>;
using Cell = std::ref_cell<std::string_view>;
class Any<lifetime s> {
  std::erased_object&<s> object;
public:
  Any<T>(T&<s> target) : object(std::erase_ref(target)) {}
  T&<s> as<T>() { unsafe { return std::restore_ref<T>(this.object); } }
};
class AnyMut<lifetime s> {
  mut std::erased_object&<s> object;
public:
  AnyMut<T>(mut T&<s> target) : object(std::erase_mut(target)) {}
  mut T& as<T>() mut { unsafe { return std::restore_mut<T>(this.object); } }
};
int good_int() { mut int x = 1; { mut AnyMut<_> any{x}; any.as<int>() = 2; } return x; }
uint64_t good_owned() { mut std::vector<std::string> v{}; { mut AnyMut<_> any{v}; any.as<std::vector<std::string>>().push_back(std::string("text")); } return v.size(); }
uint64_t bad_texts() { mut Texts list{}; { std::string text{"text"}; mut AnyMut<_> any{list}; any.as<Texts>().push_back(text.view()); } return list[0u64].size(); }
int main() { return 0; }
)gti",
               {{"good_int", {accepted}},
                {"good_owned", {accepted}},
                {"bad_texts", {unsupported}}},
               {"AnyMut::as"});
}

// A restored callable that stores its argument. `bad_closure_cell_capture` has
// to be stopped.
GTI_UNIT_TEST(region_erased_waits_for_callable) {
  return waits(R"gti(import std.memory;
import std.string;
import std.vector;
import std.ref_cell;
import std.optional;
import std.utility;
using Texts = std::vector<std::string_view>;
using Cell = std::ref_cell<std::string_view>;
class Any<lifetime s> {
  std::erased_object&<s> object;
public:
  Any<T>(T&<s> target) : object(std::erase_ref(target)) {}
  T&<s> as<T>() { unsafe { return std::restore_ref<T>(this.object); } }
};
void call_through<F>(F& f, std::string_view text) { Any<_> any{f}; F& g = any.as<F>(); g(text); }
uint64_t bad_closure_cell_capture() {
  Cell cell{"none"};
  { std::string text{"text"}; auto add = [&cell](std::string_view t) { std::string_view old = cell.replace(t); }; call_through(add, text.view()); }
  return cell.replace("x").size();
}
int main() { return 0; }
)gti",
               "GTI-S2046");
}

// What a function may do with a restored object whose lifetimes it does not
// know: read, for as long as the erased reference, and keep what it read in
// the same place. Nothing else goes in.
GTI_UNIT_TEST(region_erased_unknown_lifetimes) {
  return check(R"gti(import std.memory;
import std.string;
import std.string_view;
import std.vector;
struct Writer<lifetime a> {
  mut std::string_view<a> text;
  Writer(std::string_view<a> text) : text(text) {}
  void put(std::string_view<a> next) mut { this.text = next; }
  uint64_t size() { return this.text.size(); }
};
uint64_t good_read(mut std::erased_object& object) {
  unsafe { mut Writer<_>& writer = std::restore_mut<Writer>(object); return writer.size(); }
}
std::string_view<r> good_read_out<lifetime r>(mut std::erased_object&<r> object) {
  unsafe { mut Writer<_>& writer = std::restore_mut<Writer>(object); return writer.text; }
}
void good_same(mut std::erased_object& object) {
  unsafe { mut Writer<_>& writer = std::restore_mut<Writer>(object); std::string_view old = writer.text; writer.put("none"); writer.put(old); }
}
void bad_parameter(mut std::erased_object& object, std::string_view text) {
  unsafe { mut Writer<_>& writer = std::restore_mut<Writer>(object); writer.put(text); }
}
void bad_field(mut std::erased_object& object, std::string_view text) {
  unsafe { mut Writer<_>& writer = std::restore_mut<Writer>(object); writer.text = text; }
}
void bad_whole(mut std::erased_object& object, std::string_view text) {
  unsafe { mut Writer<_>& writer = std::restore_mut<Writer>(object); writer = Writer(text); }
}
void bad_local(mut std::erased_object& object) {
  std::string text{"text"};
  unsafe { mut Writer<_>& writer = std::restore_mut<Writer>(object); writer.put(text.view()); }
}
void bad_other(mut std::erased_object& from, mut std::erased_object& to) {
  unsafe {
    mut Writer<_>& source = std::restore_mut<Writer>(from);
    mut Writer<_>& target = std::restore_mut<Writer>(to);
    target.put(source.text);
  }
}
void bad_list(mut std::erased_object& object, std::string_view text) {
  unsafe {
    mut Writer<_>& writer = std::restore_mut<Writer>(object);
    mut std::vector<std::string_view> list{};
    list.push_back(writer.text);
    list.push_back(text);
    writer.put(list[1u64]);
  }
}
void bad_closure(mut std::erased_object& object, std::string_view text) {
  unsafe {
    mut Writer<_>& writer = std::restore_mut<Writer>(object);
    mut auto put = [mut &writer](std::string_view next) -> void { writer.put(next); };
    put(text);
  }
}
class Two<lifetime s> {
  mut std::erased_object&<s> first;
  mut std::erased_object&<s> second;
public:
  Two<T>(mut T&<s> first, mut T&<s> second) : first(std::erase_mut(first)), second(std::erase_mut(second)) {}
  mut std::erased_object& at(int index) mut { if (index == 0) { return this.first; } return this.second; }
};
void bad_loop(mut Two<_>& objects) {
  mut std::vector<std::string_view> seen{};
  for (mut int i = 0; i < 2; i += 1) {
    unsafe {
      mut Writer<_>& writer = std::restore_mut<Writer>(objects.at(i));
      if (!seen.empty()) { writer.put(seen[0u64]); }
      seen.push_back(writer.text);
    }
  }
}
uint64_t bad_keep_reading() {
  mut std::string_view kept = "none";
  {
    std::string text{"text"};
    mut Writer<_> writer{text.view()};
    mut std::erased_object& object = std::erase_mut(writer);
    unsafe { mut Writer<_>& restored = std::restore_mut<Writer>(object); kept = restored.text; }
  }
  return kept.size();
}
uint64_t good_keep_reading() {
  std::string text{"text"};
  mut Writer<_> writer{text.view()};
  mut std::erased_object& object = std::erase_mut(writer);
  unsafe { mut Writer<_>& restored = std::restore_mut<Writer>(object); std::string_view kept = restored.text; return kept.size(); }
}
int main() { return 0; }
)gti",
               {{"good_read", {accepted}},
                {"good_read_out", {accepted}},
                {"good_same", {accepted}},
                {"good_keep_reading", {accepted}},
                {"bad_parameter", {unsupported}},
                {"bad_field", {unsupported}},
                {"bad_whole", {unsupported}},
                {"bad_local", {unsupported}},
                {"bad_other", {unsupported}},
                {"bad_list", {unsupported}},
                {"bad_closure", {unsupported}},
                {"bad_loop", {unsupported}},
                {"bad_keep_reading", {rejected}}},
               {"bad_parameter", "bad_field", "bad_whole", "bad_local",
                "bad_other", "bad_list", "bad_closure", "bad_loop"});
}
