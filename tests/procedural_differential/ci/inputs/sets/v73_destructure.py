"""v73_destructure: D-1 (2026-12-22). Names of a destructuring declaration are locals that native registered without a token, so a
later destructuring at the same address in the same frame inherited the earlier one's root. Written independently of L's d1.py.
Loops, blocks in sequence, nested destructuring, a returned temporary, arrays, range patterns, references to the parts, a whole object moved into a destructuring (the language rejects std::move of a part, S2018), different sizes at one address. -1: a pointer into an ended destructuring is read or written; engines must fail alike."""
from vharness import main
c={}
P='''class Pi { public: mut int a; mut int b; constexpr Pi(int x, int y) : a(x), b(y) {} };
class Pw { public: mut uint64_t a; mut uint64_t b; constexpr Pw(uint64_t x, uint64_t y) : a(x), b(y) {} };
class Ld { public: mut int* o = nullptr; mut int b = 2; constexpr Ld(int* p, int v) : o(p), b(v) {} ~Ld() { unsafe { *this.o += 1; } } };
class Pl { public: mut Ld a; mut Ld b; constexpr Pl(int* p, int x, int y) : a(Ld(p, x)), b(Ld(p, y)) {} };
class Po { public: mut Pi a; mut Pi b; constexpr Po(int x) : a(Pi(x, x + 1)), b(Pi(x + 2, x + 3)) {} };
class Pm { public: mut int a; mut uint64_t b; mut Pi c; constexpr Pm(int x) : a(x), b(uint64_t(x + 1)), c(Pi(x + 2, x + 3)) {} };
constexpr Pi mk(int i) { return Pi(i, i + 1); }
constexpr Pw mkw(int i) { return Pw(uint64_t(i), uint64_t(i + 1)); }
constexpr Pl mkl(int* p, int i) { return Pl(p, i, i + 1); }
constexpr int loop_val(int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [a, b] = mk(i); s += a + b; } return s; }
constexpr int loop_ref(int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [a, b] = mk(i); int& r = a; int& q = b; s += r + q; } return s; }
constexpr int loop_addr(int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [a, b] = mk(i); unsafe { const int* q = &a; s += *q + b; } } return s; }
constexpr int loop_ptr(int n) { mut int s = 0; mut const int* k = nullptr; for (mut int i = 0; i < n; i++) { auto [a, b] = mk(i + 3); unsafe { if (i == 0) { k = &a; } s += *k; } } return s; }
constexpr int loop_ptr_b(int n) { mut int s = 0; mut const int* k = nullptr; for (mut int i = 0; i < n; i++) { auto [a, b] = mk(i + 3); unsafe { if (i == 0) { k = &b; } s += *k; } } return s; }
constexpr int seq_val() { mut int s = 0; { auto [a, b] = mk(1); s += a + b; } { auto [a, b] = mk(5); s += a + b; } return s; }
constexpr int seq_ptr() { mut int s = 0; mut const int* k = nullptr; { auto [a, b] = mk(1); unsafe { k = &a; s += *k; } } { auto [a, b] = mk(5); unsafe { s += *k + a; } } return s; }
constexpr int seq_ptr_plain() { mut int s = 0; mut const int* k = nullptr; { auto [a, b] = mk(1); unsafe { k = &a; s += *k; } } { int a = 5; int b = 6; unsafe { s += *k + a + b; } } return s; }
constexpr int seq_plain_ptr() { mut int s = 0; mut const int* k = nullptr; { int a = 1; unsafe { k = &a; s += *k; } } { auto [a, b] = mk(5); unsafe { s += *k + a; } } return s; }
constexpr int seq_size() { mut int s = 0; { auto [a, b] = mk(1); unsafe { const int* k = &b; s += *k; } } { auto [a, b] = mkw(5); unsafe { const uint64_t* k = &b; s += int(*k) + int(a); } } return s; }
constexpr int seq_size_ptr() { mut int s = 0; mut const int* k = nullptr; { auto [a, b] = mk(1); unsafe { k = &b; s += *k; } } { auto [a, b] = mkw(5); unsafe { s += *k + int(a); } } return s; }
constexpr int nested(int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [x, y] = Po(i); auto [a, b] = x; auto [d, e] = y; s += a + b + d + e; } return s; }
constexpr int nested_ptr(int n) { mut int s = 0; mut const int* k = nullptr; for (mut int i = 0; i < n; i++) { auto [x, y] = Po(i + 1); auto [a, b] = y; unsafe { if (i == 0) { k = &b; } s += *k; } } return s; }
constexpr int arr_val(int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { int[2] v = {i, i + 2}; auto [l, r] = v; s += l + r; } return s; }
constexpr int arr_ptr(int n) { mut int s = 0; mut const int* k = nullptr; for (mut int i = 0; i < n; i++) { int[2] v = {i + 1, i + 2}; auto [l, r] = v; unsafe { if (i == 0) { k = &r; } s += *k; } } return s; }
constexpr int range_val() { mut Pi[3] es = {Pi(1, 2), Pi(3, 4), Pi(5, 6)}; mut int s = 0; for (auto [a, b] : es) { s += a + b; } for (auto& [a, b] : es) { s += a; } return s; }
constexpr int range_ptr() { mut Pi[3] es = {Pi(1, 2), Pi(3, 4), Pi(5, 6)}; mut int s = 0; mut const int* k = nullptr; mut int i = 0; for (auto [a, b] : es) { unsafe { if (i == 0) { k = &a; } s += *k; } i++; } return s; }
constexpr int range_mut() { mut Pi[3] es = {Pi(1, 2), Pi(3, 4), Pi(5, 6)}; for (mut auto& [a, b] : es) { a += 1; b += a; } return es[0].b + es[1].b + es[2].b; }
constexpr int ld_loop(int* p, int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [a, b] = mkl(p, i); s += a.b + b.b; } return s; }
constexpr int ld_ref(int* p, int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [a, b] = mkl(p, i); Ld& r = a; s += r.b + b.b; } return s; }
constexpr int ld_addr(int* p, int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [a, b] = mkl(p, i); unsafe { const int* q = &a.b; s += *q; } } return s; }
constexpr int ld_ptr(int* p, int n) { mut int s = 0; mut const int* k = nullptr; for (mut int i = 0; i < n; i++) { auto [a, b] = mkl(p, i + 2); unsafe { if (i == 0) { k = &a.b; } s += *k; } } return s; }
constexpr int ld_move(int* p, int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { mut Pl w = mkl(p, i); auto [a, b] = std::move(w); s += a.b + b.b; } return s; }
constexpr int ld_move_ptr(int* p, int n) { mut int s = 0; mut const int* k = nullptr; for (mut int i = 0; i < n; i++) { mut Pl w = mkl(p, i + 2); auto [a, b] = std::move(w); unsafe { if (i == 0) { k = &b.b; } s += *k; } } return s; }
constexpr int ld_copyint(int* p, int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [a, b] = mkl(p, i); auto [x, y] = mk(a.b); s += x + y + b.b; } return s; }
constexpr int ld_seq(int* p) { mut int s = 0; { auto [a, b] = mkl(p, 1); s += a.b; } { auto [a, b] = mkl(p, 4); s += a.b + b.b; } { auto [a, b] = mk(7); s += a; } return s; }
constexpr int mix_addr(int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { auto [a, b, d] = Pm(i); unsafe { const int* q = &a; const uint64_t* w = &b; const Pi* e = &d; const int* f = &d.b; s += *q + int(*w) + (*e).a + *f; } } return s; }
constexpr int mix_ptr(int n) { mut int s = 0; mut const uint64_t* k = nullptr; for (mut int i = 0; i < n; i++) { auto [a, b, d] = Pm(i + 1); unsafe { const int* q = &a; if (i == 0) { k = &b; } s += *q + int(*k); } } return s; }
constexpr int mix_ptr_d(int n) { mut int s = 0; mut const int* k = nullptr; for (mut int i = 0; i < n; i++) { auto [a, b, d] = Pm(i + 1); unsafe { const uint64_t* w = &b; if (i == 0) { k = &d.b; } s += int(*w) + *k; } } return s; }
constexpr int ld_early(int* p, int n) { for (mut int i = 0; i < n; i++) { auto [a, b] = mkl(p, i); if (a.b == 2) { return a.b + b.b; } } return 0; }
'''
def u(n,b,w): c[n]=(P,'mut int g = 0; mut int r = 0; unsafe { int* p = &g; '+b+' } return r + g;',w)
u('loop_val','r = loop_val(4);',16)
u('loop_ref','r = loop_ref(4);',16)
u('loop_addr','r = loop_addr(4);',16)
u('loop_ptr','r = loop_ptr(3);',-1)
u('loop_ptr_b','r = loop_ptr_b(3);',-1)
u('loop_ptr_once','r = loop_ptr(1);',3)
u('seq_val','r = seq_val();',14)
u('seq_ptr','r = seq_ptr();',-1)
u('seq_ptr_plain','r = seq_ptr_plain();',-1)
u('seq_plain_ptr','r = seq_plain_ptr();',-1)
u('seq_size','r = seq_size();',13)
u('seq_size_ptr','r = seq_size_ptr();',-1)
u('nested','r = nested(3);',30)
u('nested_ptr','r = nested_ptr(3);',-1)
u('nested_ptr_once','r = nested_ptr(1);',4)
u('arr_val','r = arr_val(4);',20)
u('arr_ptr','r = arr_ptr(3);',-1)
u('arr_ptr_once','r = arr_ptr(1);',2)
u('range_val','r = range_val();',30)
u('range_ptr','r = range_ptr();',-1)
u('range_mut','r = range_mut();',4+8+12)
u('ld_loop','r = ld_loop(p, 3);',9+6)
u('ld_ref','r = ld_ref(p, 3);',9+6)
u('ld_addr','r = ld_addr(p, 3);',3+6)
u('ld_ptr','r = ld_ptr(p, 3);',-1)
u('ld_ptr_once','r = ld_ptr(p, 1);',2+2)
u('ld_move','r = ld_move(p, 3);',9+6)
u('ld_move_ptr','r = ld_move_ptr(p, 3);',-1)
u('ld_move_ptr_once','r = ld_move_ptr(p, 1);',3+2)
u('ld_copyint','r = ld_copyint(p, 3);',15+6)
u('ld_seq','r = ld_seq(p);',1+9+7+4)
u('mix_addr','r = mix_addr(3);',6+10+14)
u('mix_ptr','r = mix_ptr(3);',-1)
u('mix_ptr_once','r = mix_ptr(1);',3)
u('mix_ptr_d','r = mix_ptr_d(3);',-1)
u('mix_ptr_d_once','r = mix_ptr_d(1);',6)
u('ld_early','r = ld_early(p, 5);',5+6)
main(c)
