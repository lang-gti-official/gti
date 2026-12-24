"""v69: number and order of destructor calls with owning temporaries and conditional moves (the Agency step difference, 2026-12-21).
Each destructor appends its id to a log (base 4, last three kept) or counts. No hand values (third entry -1): the engines are compared with each other. v70_drop.py has the counted cases with hand values."""
from vharness import main
c={}
P='''class L { public: mut int* log = nullptr; mut int id = 0; constexpr L(int* l, int i) : log(l), id(i) {} ~L() { unsafe { *this.log = (*this.log * 4 + this.id) % 64; } } };
class N { public: mut int* n = nullptr; constexpr N(int* p) : n(p) {} ~N() { unsafe { *this.n = *this.n + 1; } } };
constexpr int eat(L a) { return a.id; }
constexpr int eat2(L a, L b) { return a.id + b.id; }
constexpr L make(int* p, int i) { return L(p, i); }
constexpr L pick(int* p, bool c) { mut L a = L(p, 1); mut L b = L(p, 2); if (c) { return a; } return b; }
constexpr int cnt(N a) { return 1; }
constexpr N mk(int* p) { return N(p); }
'''
def u(n,b): c[n]=(P,b,-1)
for k in (0,1):
    t='true' if k else 'false'
    u(f'three_{k}','mut int g = 0; unsafe { int* p = &g; { L a = L(p,1); L b = L(p,2); L c = L(p,3); } } return g;')
    u(f'cond_move_{k}','mut int g = 0; unsafe { int* p = &g; { mut L a = L(p,1); mut L b = L(p,2); if (%s) { L t = std::move(a); } L d = L(p,3); } } return g;'%t)
    u(f'cond_move_else_{k}','mut int g = 0; unsafe { int* p = &g; { mut L a = L(p,1); mut L b = L(p,2); if (%s) { L t = std::move(a); } else { L t = std::move(b); } } } return g;'%t)
    u(f'cond_eat_{k}','mut int g = 0; unsafe { int* p = &g; { mut L a = L(p,1); L b = L(p,2); if (%s) { int r = eat(std::move(a)); } } } return g;'%t)
    u(f'pick_{k}','mut int g = 0; unsafe { int* p = &g; { L r = pick(p, %s); L z = L(p,3); } } return g;'%t)
    u(f'early_{k}','mut int g = 0; unsafe { int* p = &g; for (mut int i = 0; i < 3; i++) { L a = L(p,1); if (%s && i == 1) { break; } L b = L(p,2); } } return g;'%t)
    u(f'cont_{k}','mut int g = 0; unsafe { int* p = &g; for (mut int i = 0; i < 3; i++) { L a = L(p,1); if (%s && i == 1) { continue; } L b = L(p,3); } } return g;'%t)
    u(f'ternary_{k}','mut int g = 0; unsafe { int* p = &g; { int r = %s ? eat(L(p,1)) : eat2(L(p,2), L(p,3)); } } return g;'%t)
    u(f'assign_over_{k}','mut int g = 0; unsafe { int* p = &g; { mut L a = L(p,1); if (%s) { a = L(p,2); } L b = L(p,3); } } return g;'%t)
    u(f'opt_{k}','mut int g = 0; unsafe { int* p = &g; { mut std::optional<L> o{}; if (%s) { o = std::optional<L>(L(p,1)); } mut std::optional<L> q = std::move(o); L z = L(p,3); } } return g;'%t)
    u(f'opt_reset_{k}','mut int g = 0; unsafe { int* p = &g; { mut std::optional<L> o = std::optional<L>(L(p,1)); if (%s) { o.reset(); } L z = L(p,3); } } return g;'%t)
    u(f'vec_move_{k}','mut int g = 0; unsafe { int* p = &g; { mut std::vector<L> v{}; mut L a = L(p,1); mut L b = L(p,2); if (%s) { v.push_back(std::move(a)); } v.push_back(std::move(b)); L z = L(p,3); } } return g;'%t)
    u(f'cnt_cond_{k}','mut int g = 0; unsafe { int* p = &g; { mut N a = N(p); mut N b = N(p); if (%s) { int r = cnt(std::move(a)); } N d = mk(p); } } return g;'%t)
    u(f'cnt_vec_{k}','mut int g = 0; unsafe { int* p = &g; { mut std::vector<N> v{}; for (mut int i = 0; i < 9; i++) { mut N a = N(p); if (%s || i %% 2 == 0) { v.push_back(std::move(a)); } } } } return g;'%t)
    u(f'cnt_uniq_{k}','mut int g = 0; unsafe { int* p = &g; { mut std::unique_ptr<N> a = std::make_unique<N>(p); mut std::unique_ptr<N> b = std::make_unique<N>(p); if (%s) { std::unique_ptr<N> t = std::move(a); } b.reset(); } } return g;'%t)
    u(f'str_cond_{k}','mut std::string a = std::string("abcdefghijklmnopqrstuvwxyz"); mut std::string b = std::string("0123456789012345678901234567"); mut std::vector<std::string> v{}; if (%s) { v.push_back(std::move(a)); } std::string t = std::string("tttttttttttttttttttttttttttttt") + b; if (%s) { b = std::move(t); } return (int(b.size()) + int(v.size())) %% 64;'%(t,t))
    u(f'str_temp_{k}','mut std::vector<std::string> v{}; for (mut int i = 0; i < 5; i++) { mut std::string s = std::string("abcdefghijklmnopqrstuvwxyz") + std::string("0123456789012345678901234567"); if (%s || i == 2) { v.push_back(std::move(s)); } } return int(v.size());'%t)
u('args','mut int g = 0; unsafe { int* p = &g; { int r = eat2(L(p,1), L(p,2)); L z = L(p,3); } } return g;')
u('args_made','mut int g = 0; unsafe { int* p = &g; { int r = eat2(make(p,1), make(p,2)); L z = make(p,3); } } return g;')
u('nested_scopes','mut int g = 0; unsafe { int* p = &g; { L a = L(p,1); { L b = L(p,2); { L c = L(p,3); } } } } return g;')
u('switch_move','mut int g = 0; unsafe { int* p = &g; for (mut int i = 0; i < 3; i++) { mut L a = L(p,1); switch (i) { case 0: { L t = std::move(a); break; } case 1: { int r = eat(std::move(a)); break; } default: break; } L z = L(p,3); } } return g;')
main(c)
