"""v63_textdangle: can native read dangling text, or text of an inactive variant, out of a payload without a check?
Every program either completes with the ordinary program's value on both engines or fails the same way on both."""
from vharness import main
c={}
P='''enum class E { T(std::string_view<static> t), N(int n) };
enum class EV { T(std::string_view t), N(int n) };
class HE { public: mut E e = E::T("held!"); constexpr HE() {} };
'''
def u(n,b,w=-1): c[n]=(P,b,w)
R='switch (e) { case EV::T(t): return int(t.size()) + (t[0u64] == \'a\' ? 100 : 0); case EV::N(n): return n; }'
u('ns_live','mut std::string s = std::string("abcdef"); EV e = EV::T(s.view()); '+R,106)
u('ns_appended','mut std::string s = std::string("abcdef"); EV e = EV::T(s.view()); s.append("a much longer piece of text than the small buffer can hold, so it moves"); '+R)
u('ns_cleared','mut std::string s = std::string("abcdef"); EV e = EV::T(s.view()); s.clear(); '+R)
u('ns_moved','mut std::string s = std::string("abcdef"); EV e = EV::T(s.view()); std::string s2 = std::move(s); '+R)
u('ns_scope','mut EV e = EV::N(0); { mut std::string s = std::string("abcdef"); e = EV::T(s.view()); } '+R)
u('ns_reassigned','mut std::string s = std::string("abcdef"); EV e = EV::T(s.view()); s = std::string("zz"); '+R)
u('ns_opt_live','mut std::string s = std::string("abcdef"); std::optional<std::string_view> o = s.view(); return int((*o).size());',6)
u('ns_opt_cleared','mut std::string s = std::string("abcdef"); std::optional<std::string_view> o = s.view(); s.clear(); return int((*o).size()) + ((*o)[0u64] == \'a\' ? 100 : 0);')
u('ns_opt_appended','mut std::string s = std::string("abcdef"); std::optional<std::string_view> o = s.view(); s.append("a much longer piece of text than the small buffer can hold, so it moves"); return int(o.value().size()) + (o.value()[0u64] == \'a\' ? 100 : 0);')
u('ns_ret','return int(pick().size());')
c['ns_ret']=(P+'constexpr std::string_view inner() { mut std::string s = std::string("abcdef"); EV e = EV::T(s.view()); switch (e) { case EV::T(t): return t; case EV::N(n): return "x"; } }\nconstexpr std::string_view pick() { return inner(); }\n','return int(pick().size());',-1)
S='switch (e) { case E::T(t): return int(t.size()) + (t[0u64] == \'h\' ? 100 : 0); case E::N(n): return n; }'
u('st_live','E e = E::T("hello"); '+S,105)
u('st_ref_overwrite','mut E e = E::T("hello"); unsafe { E* p = &e; switch (e) { case E::T(auto& t): *p = E::N(1); return int(t.size()); case E::N(auto& n): return n; } }')
u('st_ref_assign','mut E e = E::T("hello"); switch (e) { case E::T(auto& t): e = E::N(1); return int(t.size()); case E::N(auto& n): return n; }')
u('st_ptr_live','mut E e = E::T("hello"); unsafe { E* p = &e; switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }',5)
u('st_ptr_dead','unsafe { mut E* p = nullptr; { mut E e = E::T("hello"); p = &e; } switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }')
u('st_ptr_other_variant','mut E e = E::T("hello"); unsafe { E* p = &e; e = E::N(7); switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }',7)
u('st_ptr_ref_then_switch','mut E e = E::T("hello"); unsafe { E* p = &e; switch (*p) { case E::T(auto& t): e = E::N(7); return int(t.size()); case E::N(auto& n): return n; } }')
u('st_vec_ptr_grow','mut std::vector<E> v{}; v.push_back(E::T("hello")); unsafe { E* p = &v[0u64]; for (mut int i = 0; i < 40; i++) { v.push_back(E::N(i)); } switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }')
u('st_vec_ptr_clear','mut std::vector<E> v{}; v.push_back(E::T("hello")); unsafe { E* p = &v[0u64]; v.clear(); switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }')
u('st_vec_ptr_live','mut std::vector<E> v{}; v.push_back(E::T("hello")); unsafe { E* p = &v[0u64]; switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }',5)
u('st_field_ptr_dead','unsafe { mut E* p = nullptr; { mut HE h{}; p = &h.e; } switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }')
u('st_unique_reset','mut std::unique_ptr<HE> u = std::make_unique<HE>(); unsafe { E* p = &u->e; u.reset(); switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }')
u('st_unique_live','mut std::unique_ptr<HE> u = std::make_unique<HE>(); unsafe { E* p = &u->e; switch (*p) { case E::T(t): return int(t.size()); case E::N(n): return n; } }',5)
u('st_moved_enum','mut E e = E::T("hello"); E f = std::move(e); '+S)
u('st_narrow','std::string_view<static> w = "hello"; E e = E::T(w.substr(1u64, 3u64)); switch (e) { case E::T(t): return int(t.size()) + (t[0u64] == \'e\' ? 100 : 0); case E::N(n): return n; }',103)
u('st_opt_ptr_dead','unsafe { mut std::optional<std::string_view<static>>* p = nullptr; { std::string_view<static> lit = "abc"; mut std::optional<std::string_view<static>> o = lit; p = &o; } return int((*p).value().size()); }')
u('st_opt_reset','std::string_view<static> lit = "abc"; mut std::optional<std::string_view<static>> o = lit; o.reset(); return int(o.value().size());')
u('st_opt_ptr_reset','std::string_view<static> lit = "abc"; mut std::optional<std::string_view<static>> o = lit; unsafe { std::optional<std::string_view<static>>* p = &o; o.reset(); return int((*p).value().size()); }')
u('st_arr_idx_oob','E[2] a = {E::T("hello"), E::N(2)}; mut int i = 5; switch (a[i]) { case E::T(t): return int(t.size()); case E::N(n): return n; }')
u('st_text_oob','E e = E::T("hello"); switch (e) { case E::T(t): return t[9u64] == \'h\' ? 1 : 2; case E::N(n): return n; }')
main(c)
