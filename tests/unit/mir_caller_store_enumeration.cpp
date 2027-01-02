// A function may store what it was given in an object of its caller: each call
// has to prove that this is right. What is stored for the whole program, or
// used after its owner has ended, is refused. The refusing calls are
// tests/region_programs/refuse/caller_answers_for_*.
#include "gti/frontend.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>

GTI_UNIT_TEST(mir_caller_store_enumeration) {
  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  struct Case {
    const char *name;
    const char *refusal; // Empty if the program is right.
    const char *source;
  };
  const Case cases[] = {
      {"two_targets_one_call", "", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void put(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,View<_>v){a.push_back(v);b.push_back(v);}
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){put(a,b,View<_>(x));}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti"},
      {"two_groups_one_call", "", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<std::vector<View<_>>>&out,int&x,int&y){mut std::vector<View<_>> row{};row.push_back(View<_>(x));row.push_back(View<_>(y));out.push_back(std::move(row));}
int main(){int x=1;int y=2;mut std::vector<std::vector<View<_>>> out{};keep(out,x,y);return 0;}
)gti"},
      {"one_group_two_sources", "", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
class Both<lifetime a,lifetime b>{public:int&<a>x;int&<b>y;Both(int&<a>x,int&<b>y):x(x),y(y){}};
void keep(mut std::vector<Both<_,_>>&out,int&x,int&y){out.push_back(Both<_,_>(x,y));}
int main(){int x=1;int y=2;mut std::vector<Both<_,_>> out{};keep(out,x,y);return 0;}
)gti"},
      {"branches", "", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){if(x==y){a.push_back(View<_>(x));}else{b.push_back(View<_>(y));}}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti"},
      {"loop", "", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){mut int i=0;while(i<2){a.push_back(View<_>(x));i+=1;}}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti"},
      {"later_local_expiry", "GTI-S2017", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){a.push_back(View<_>(x));mut std::vector<View<_>> local{};{int shortOwner=3;local.push_back(View<_>(shortOwner));}int used=local[0u64].value;}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti"},
      {"later_static_store", "GTI-S2045", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
mut std::vector<View<_>> saved{};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){a.push_back(View<_>(x));saved.push_back(View<_>(y));}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti"},
      {"earlier_static_store", "GTI-S2045", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
mut std::vector<View<_>> saved{};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){saved.push_back(View<_>(y));a.push_back(View<_>(x));}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti"},
      {"two_sources", "", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
void keep(mut std::vector<View<_>>&a,mut std::vector<View<_>>&b,int&x,int&y){a.push_back(View<_>(x));a.push_back(View<_>(y));}
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti"},
      {"capture_store", "", R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
int main(){int x=1;mut std::vector<View<_>> saved{};mut auto keep=[mut &saved](int&x)->void{saved.push_back(View<_>(x));};keep(x);return 0;}
)gti"},
  };
  int failures = 0;
  for (const auto &test : cases) {
    const auto result = Frontend().analyze(
        test.name, test.source, {library / "prelude.gti"}, {}, {library});
    const std::string refusal = test.refusal;
    const bool expected =
        refusal.empty()
            ? result.canGenerateCode()
            : !result.canGenerateCode() &&
                  std::ranges::any_of(result.diagnostics, [&](const auto &one) {
                    return one.code == refusal;
                  });
    if (expected)
      continue;
    ++failures;
    std::cerr << test.name << ": another answer\n";
    for (const auto &one : result.diagnostics)
      std::cerr << "  " << one.code << ": " << one.message << '\n';
  }
  return failures;
}
