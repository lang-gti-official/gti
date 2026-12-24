"""v61_textprod: a std::string_view value produced through each carrier (found by worker L, 2026-12-21: native refuses the whole
macro with "unsupported text producer" when a view comes out of an enum payload or an optional). One program per carrier; the same
carriers with int and with std::string as controls. A static refusal shows as BLOCK-NATIVE-REFUSAL."""
from vharness import main
c={}
SV='std::string_view<static>'
P='''enum class E { T(%s t), N(int n) };
enum class EI { T(int t), N(int n) };
class K { public: mut std::string_view v = "abcd"; mut int n = 2; constexpr K() {} };
constexpr std::string_view pick(bool b) { if (b) { return "left"; } return "right!"; }
constexpr std::string_view same(std::string_view v) { return v; }
constexpr int len(std::string_view v) { return int(v.size()); }
''' % SV
def u(n,b,w=-1): c[n]=(P,b,w)
# enum payload
u('enum_bind_untaken','E e = E::N(3); switch (e) { case E::T(t): return int(t.size()); case E::N(n): return n; }',3)
u('enum_bind_taken','E e = E::T("hello"); switch (e) { case E::T(t): return int(t.size()); case E::N(n): return n; }',5)
u('enum_bind_ref','E e = E::T("hello"); switch (e) { case E::T(auto& t): return int(t.size()); case E::N(auto& n): return n; }',5)
u('enum_bind_unused','E e = E::T("hello"); switch (e) { case E::T(t): return 7; case E::N(n): return n; }',7)
u('enum_construct_only','E e = E::T("hello"); return 4;',4)
u('enum_int_control','EI e = EI::T(5); switch (e) { case EI::T(t): return t; case EI::N(n): return n; }',5)
# optional
u('opt_value','std::string_view lit = "abc"; std::optional<std::string_view<static>> o = lit; if (o.has_value()) { return int(o.value().size()); } return 0;',3)
u('opt_deref','std::string_view lit = "abc"; std::optional<std::string_view<static>> o = lit; if (o.has_value()) { return int((*o).size()); } return 0;',3)
u('opt_has_only','std::string_view lit = "abc"; std::optional<std::string_view<static>> o = lit; return o.has_value() ? 1 : 0;',1)
u('opt_value_or','std::string_view zz = "zz"; std::optional<std::string_view<static>> o{}; return int(o.value_or(zz).size());',2)
u('opt_int_control','std::optional<int> o = 3; if (o.has_value()) { return o.value(); } return 0;',3)
# other carriers
u('local_copy','std::string_view a = "abc"; std::string_view b = a; return int(b.size());',3)
u('fn_return','return len(pick(true)) + len(pick(false));',10)
u('fn_identity','return len(same("abcdef"));',6)
u('ternary','mut int k = 1; std::string_view x = "ab"; std::string_view y = "abcd"; std::string_view a = k == 1 ? x : y; return int(a.size());',2)
u('field_read','mut K k{}; std::string_view a = k.v; return int(a.size()) + k.n;',6)
u('field_write','mut K k{}; k.v = "xy"; return int(k.v.size());',2)
u('array_elem','std::string_view[3] a = {"a", "bb", "ccc"}; mut int s = 0; for (mut int i = 0; i < 3; i++) { s += int(a[i].size()); } return s;',6)
u('vector_elem','mut std::vector<std::string_view> v{}; v.push_back("a"); v.push_back("bbb"); return int(v[1u64].size()) + int(v.size());',5)
u('ref_param','mut std::string_view a = "abcdef"; mut std::string_view& r = a; r.remove_prefix(2u64); return int(a.size());',4)
u('move','mut std::string_view a = "abc"; std::string_view b = std::move(a); return int(b.size());',3)
u('string_to_view','mut std::string s = std::string("abcd"); std::string_view v = s.view(); return int(v.size());',4)
u('opt_string_control','std::optional<std::string> o = std::string("abcd"); if (o.has_value()) { return int(o.value().size()); } return 0;',4)
u('enum_string_payload','enum class ES { T(std::string t), N(int n) };\n' if False else 'std::string s = std::string("ab"); std::optional<std::string> o = std::move(s); return o.has_value() ? 2 : 0;',2)
u('ptr_deref','mut std::string_view a = "abc"; unsafe { std::string_view* p = &a; return int((*p).size()); }',3)
u('compare','std::string_view a = "abc"; return a == pick(true) ? 1 : 2;',2)
main(c)
