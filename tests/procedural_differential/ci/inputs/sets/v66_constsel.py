"""v66_constsel: can a native selection from a module constant leave the constant, confuse a type, or write? (TASK P6-G2)"""
from vharness import main
c={}
D='''class In { public: char c = 'x'; int64_t w = 7i64; int[3] a = {1, 2, 3}; constexpr In() {} };
class Out { public: uint8_t b = 9u8; In[2] ins = {In(), In()}; int z = 5; constexpr Out() {} };
enum class PE { A(int a), B(int64_t b), T(std::string_view<static> t), Z };
class WE { public: PE e = PE::B(77i64); PE[3] es = {PE::A(1), PE::T("hey"), PE::Z}; std::optional<int> o = 4; std::optional<int> n = std::nullopt; constexpr WE() {} };
constexpr Out G = Out();
constexpr Out[2] GA = {Out(), Out()};
constexpr int[2][3] M = {{1, 2, 3}, {4, 5, 6}};
constexpr WE W = WE();
constexpr int[4] T = {10, 20, 30, 40};
constexpr int after = 99;
'''
def u(n,b,w=-1): c[n]=(D,b,w)
# in range, every depth, with padding around
u('deep_const','return int(G.b) + int(G.ins[1].w) + G.ins[0].a[2] + G.z + (G.ins[1].c == \'x\' ? 10 : 0);',34)
u('deep_runtime','mut int i = 1; mut int j = 2; return GA[i].ins[i].a[j] + int(GA[i - 1].ins[i].w);',10)
u('m_runtime','mut int i = 1; mut int j = 2; return M[i][j] + M[i - 1][j - 2];',7)
u('loop_all','mut int s = 0; for (mut int i = 0; i < 2; i++) { for (mut int k = 0; k < 2; k++) { for (mut int j = 0; j < 3; j++) { s += GA[i].ins[k].a[j]; } } } return s;',24)
# out of range at each depth
u('oob_outer','mut int i = 2; return GA[i].z;')
u('oob_mid','mut int i = 2; return G.ins[i].a[0];')
u('oob_inner','mut int j = 3; return G.ins[1].a[j];')
u('oob_inner_last','mut int j = 3; return GA[1].ins[1].a[j];')
u('oob_neg','mut int j = 0; j -= 1; return G.ins[0].a[j];')
u('oob_m_row','mut int i = 2; return M[i][0];')
u('oob_m_col','mut int j = 3; return M[0][j];')
u('oob_m_col_last','mut int j = 3; return M[1][j];')
u('oob_big','mut int64_t j = 4294967296i64; return T[j];')
u('oob_u64','mut uint64_t j = 18446744073709551615u64; return T[j];')
u('oob_flat','mut int j = 4; return T[j];')
u('oob_const','return G.ins[1].a[3];')
# pointers into a constant
u('ptr_field','unsafe { const int* p = &G.z; return *p; }',5)
u('ptr_field_plus','unsafe { const int* p = &G.z; return *(p + 1); }')
u('ptr_elem_end','unsafe { const int* p = &T[3]; return *(p + 1); }')
u('ptr_elem_before','unsafe { const int* p = &T[0]; return *(p - 1); }')
u('ptr_inner_cross','unsafe { const int* p = &G.ins[0].a[2]; return *(p + 1); }')
u('ptr_inner_ok','unsafe { const int* p = &G.ins[0].a[0]; return *(p + 2); }',3)
u('ptr_m_cross','unsafe { const int* p = &M[0][2]; return *(p + 1); }')
u('ref_part','const In& r = G.ins[1]; return r.a[1] + int(r.w);',9)
u('ref_part_oob','const In& r = G.ins[1]; mut int j = 3; return r.a[j];')
u('ref_helper','return take(GA[1].ins[0]);',6)
c['ref_helper']=(D+'constexpr int take(const In& r) { mut int s = 0; for (mut int j = 0; j < 3; j++) { s += r.a[j]; } return s; }\n','return take(GA[1].ins[0]);',6)
# enum payloads and optionals inside a constant
u('pe_active','switch (W.e) { case PE::A(a): return a; case PE::B(b): return int(b) - 70; case PE::T(t): return int(t.size()); case PE::Z: return 0; }',7)
u('pe_elems','mut int s = 0; for (mut int i = 0; i < 3; i++) { switch (W.es[i]) { case PE::A(a): s += a; break; case PE::B(b): s += int(b); break; case PE::T(t): s += int(t.size()) * 10; break; case PE::Z: s += 20; break; } } return s;',51)
u('pe_elem_oob','mut int i = 3; switch (W.es[i]) { case PE::A(a): return a; case PE::B(b): return int(b); case PE::T(t): return int(t.size()); case PE::Z: return 0; }')
u('pe_ref','switch (W.es[1]) { case PE::T(auto& t): return int(t.size()) + (t[0u64] == \'h\' ? 10 : 0); case PE::A(auto& a): return a; case PE::B(auto& b): return int(b); case PE::Z: return 0; }',13)
u('pe_text_oob','switch (W.es[1]) { case PE::T(t): return t[3u64] == \'h\' ? 1 : 2; case PE::A(a): return a; case PE::B(b): return int(b); case PE::Z: return 0; }')
u('opt_set','return W.o.value() + (W.n.has_value() ? 100 : 0);',4)
u('opt_empty','return W.n.value();')
u('opt_empty_star','return *W.n;')
# write access
u('w_field','G.z = 1; return G.z;')
u('w_elem','T[0] = 1; return T[0];')
u('w_inner','mut int j = 1; G.ins[0].a[j] = 9; return G.ins[0].a[j];')
u('w_ref','mut int& r = G.z; r = 2; return G.z;')
u('w_ptr','unsafe { int* p = &G.z; *p = 2; } return G.z;')
u('w_helper','set(T); return T[0];')
c['w_helper']=(D+'constexpr void set(mut int[4]& a) { a[0] = 1; }\n','set(T); return T[0];',-1)
u('w_copy_ok','mut Out x = G; x.ins[1].a[2] = 50; return x.ins[1].a[2] + G.ins[1].a[2];',53)
u('w_compound','G.z += 1; return G.z;')
u('w_inc','T[1]++; return T[1];')
main(c)
