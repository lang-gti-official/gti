"""v60_reloc: relocation of payload enums and of classes with cleanup (vector growth, moves, optional). Phase 6: the generated
relocation of a payload enum ends in llvm.trap on an invalid tag; the candidate's requireInline must not refuse such a macro."""
from vharness import main
c={}
D='''class D { public: mut int v = 0; constexpr D(int x) : v(x) {} ~D() {} };
enum E { none, one(int a), two(D d, int b) };
constexpr int val(E& e) { switch (e) { case E::one(auto& a): return a; case E::two(auto& d, auto& b): return d.v + b; default: return 0; } }
'''
c['vec_enum_grow']=(D,'mut std::vector<E> v{}; for (mut int i = 0; i < 9; i++) { if (i % 2 == 0) { v.push_back(E::one(i)); } else { v.push_back(E::two(D(i), 1)); } } mut int s = 0; for (mut int i = 0; i < 9; i++) { s += val(v[uint64_t(i)]); } return s;',40)
c['enum_move']=(D,'mut E a = E::two(D(5), 2); E b = std::move(a); return val(b);',7)
c['opt_enum']=(D,'mut std::optional<E> o{}; o = E::two(D(4), 3); if (o.has_value()) { return val(o.value()); } return 0;',7)
c['vec_class_grow']=(D,'mut std::vector<D> v{}; for (mut int i = 0; i < 20; i++) { v.push_back(D(i)); } mut int s = 0; for (mut int i = 0; i < 20; i++) { s += v[uint64_t(i)].v; } return s % 64;',62)
c['vec_enum_trivial']=('enum T { none, p(int a, int b) };\nconstexpr int tv(T& t) { switch (t) { case T::p(auto& a, auto& b): return a + b; default: return 0; } }\n','mut std::vector<T> v{}; for (mut int i = 0; i < 9; i++) { v.push_back(T::p(i, 1)); } return tv(v[8u64]) + tv(v[0u64]);',10)
c['vec_string_grow']=('','mut std::vector<std::string> v{}; for (mut int i = 0; i < 9; i++) { v.push_back(std::string("abcdefghijklmnopqrstuvwxyz")); } return int(v[8u64].size()) + int(v.size());',35)
c['vec_vec_grow']=('','mut std::vector<std::vector<int>> v{}; for (mut int i = 0; i < 9; i++) { mut std::vector<int> w{}; w.push_back(i); v.push_back(std::move(w)); } return v[8u64][0u64] + int(v.size());',17)
c['opt_class']=(D,'mut std::optional<D> o{}; o = D(9); mut std::optional<D> p = std::move(o); if (p.has_value()) { return p.value().v; } return 0;',9)
main(c)
