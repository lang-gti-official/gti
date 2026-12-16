"""Forced native procedural execution matches the interpreter on ordinary
code and the lifetime shapes ordinary libraries reach: assignment, compound
assignment, reassignment in loops, moves, passing and returning by value,
growth, heap-slot relocation, results built in a caller's local, and
cleanup of moved receivers. Each case's recorded interpreter result (steps,
failure, function, block, instruction) is checked under both engines at a
full budget."""
CASES = {
    'string_assign': (["import std.vector;", "mut std::string s = std::string(\"abc\"); s = std::string(\"de\"); return int(s.size()) + 40;"], (6930, 0, 0, 0, 0)),
    'loop_early_only': (["import std.vector;\nconstexpr std::string mk(int i) { mut std::string r{}; if (i >= 0) return std::string(\"xyz\"); return r; }", "mut int n = 0; for (mut int i = 0; i < 2; i++) { auto v = mk(i); n = n + int(v.size()); } return n + 36;"], (8445, 0, 0, 0, 0)),
    'field_move_construct_scope_exit': (["import std.vector;\nexport class Pc { public: mut int f; constexpr Pc(int f) : f(f) {} };\nexport class Po { public: mut Pc a; mut Pc b; constexpr Po(Pc a, Pc b) : a(std::move(a)), b(std::move(b)) {} };", "mut Po x{Pc(5), Pc(7)}; unsafe { std::destroy_at(&x.b); std::construct_at(&x.b, std::move(x.a)); } return 42;"], (74, 3, 2, 1, 18)),
    'take_record_into_sibling': (["import std.vector;\nexport class Pc { public: mut int f; constexpr Pc(int f) : f(f) {} };", "mut Pc a{5}; mut Pc b{7}; unsafe { std::destroy_at(&b); std::construct_at(&b, std::take_at(&a)); std::construct_at(&a, Pc(37)); } return a.f + b.f;"], (156, 0, 0, 0, 0)),
    'c1': (["import std.vector;\nconstexpr int sc_owner(std::unique_ptr<int>& x) { return *x; }", "mut int r = 0;\n  mut std::unique_ptr<int> outer_ = std::make_unique<int>(5);\n  mut std::unique_ptr<int>* p = &outer_;\n  {\n    mut std::vector<std::unique_ptr<int>> s{};\n    s.push_back(std::make_unique<int>(5));\n    s.push_back(std::make_unique<int>(7));\n    unsafe {\n      p = &s[1];\n      mut std::unique_ptr<int> d_ = std::make_unique<int>(7);\n      std::destroy_at(p);\n      std::relocate_at(p, &d_);\n      std::construct_at(&d_, std::make_unique<int>(7));\n    }\n  }\n  return r;"], (6044, 5, 1, 6, 18)),
    'c2': (["import std.vector;\nconstexpr std::vector<int> mkvec(int n) { mut std::vector<int> v{}; mut int i = 0; while (i < n) { v.push_back(i); i = i + 1; } return v; }\nconstexpr int sc_vector(std::vector<int>& x) { return int(x.size()); }", "mut int r = 0;\n  mut uint64_t i = 1u64;\n  mut std::vector<std::vector<int>> s{};\n  s.push_back(mkvec(1));\n  s.push_back(mkvec(2));\n  unsafe {\n    mut std::vector<int>* p = &s[i];\n    mut std::vector<int> d_ = mkvec(2);\n    std::destroy_at(&d_);\n    std::relocate_at(&d_, p);\n    r = r + sc_vector(d_);\n    r = r + sc_vector(s[0]);\n  }\n  return r;"], (20333, 3, 6, 1, 2)),
    'c3': (["import std.vector;\nconstexpr std::string mkstr(int n) { mut std::string s{}; mut int i = 0; while (i < n) { s.push_back('a'); i = i + 1; } return s; }\nconstexpr int sc_string(std::string& x) { return int(x.size()); }", "mut int r = 0;\n  mut uint64_t i = 1u64;\n  mut std::vector<std::string> s{};\n  s.push_back(mkstr(3));\n  s.push_back(mkstr(5));\n  unsafe {\n    mut std::string d_ = mkstr(5);\n    std::destroy_at(&d_);\n    std::relocate_at(&d_, &s[i]);\n    r = r + sc_string(d_);\n    mut std::string* p = &s[i];\n    r = r + sc_string(s[i]);\n  }\n  return r;"], (49185, 3, 38, 1, 2)),
    'c4': (["import std.vector;\nconstexpr std::string mkstr(int n) { mut std::string s{}; mut int i = 0; while (i < n) { s.push_back('a'); i = i + 1; } return s; }\nconstexpr int sc_string(std::string& x) { return int(x.size()); }", "mut int r = 0;\n  mut std::vector<std::string> s{};\n  s.push_back(mkstr(3));\n  s.push_back(mkstr(5));\n  unsafe {\n    mut std::string d_ = mkstr(5);\n    std::destroy_at(&d_);\n    std::relocate_at(&d_, &s[1]);\n    r = r + sc_string(d_);\n    mut std::string* p = &s[1];\n  }\n  return r;"], (49182, 3, 35, 1, 2)),
    'c5': (["import std.vector;\nconstexpr int sc_owner(std::unique_ptr<int>& x) { return *x; }", "mut int r = 0;\n  mut std::unique_ptr<int> outer_ = std::make_unique<int>(5);\n  mut std::unique_ptr<int>* p = &outer_;\n  mut int k_ = 0;\n  while (k_ < 1) {\n    k_ = k_ + 1;\n    mut std::vector<std::unique_ptr<int>> s{};\n    s.push_back(std::make_unique<int>(5));\n    s.push_back(std::make_unique<int>(7));\n    unsafe {\n      p = &s[1];\n      mut std::unique_ptr<int> d_ = std::make_unique<int>(7);\n      std::destroy_at(p);\n      std::relocate_at(p, &d_);\n      std::construct_at(&d_, std::make_unique<int>(7));\n    }\n    continue;\n  }\n  return r;"], (6065, 5, 1, 6, 18)),
    'c6': (["import std.vector;\nconstexpr std::string mkstr(int n) { mut std::string s{}; mut int i = 0; while (i < n) { s.push_back('a'); i = i + 1; } return s; }", "mut int r = 0;\n  mut uint64_t i = 1u64;\n  mut std::string outer_ = mkstr(3);\n  mut std::string* p = &outer_;\n  mut int k_ = 0;\n  while (k_ < 1) {\n    k_ = k_ + 1;\n    mut std::vector<std::string> s{};\n    s.push_back(mkstr(3));\n    s.push_back(mkstr(5));\n    unsafe {\n      p = &s[i];\n      mut std::string d_ = mkstr(5);\n      std::destroy_at(p);\n      std::relocate_at(p, &d_);\n      std::construct_at(&d_, mkstr(5));\n    }\n    continue;\n  }\n  return r;"], (78856, 5, 1, 6, 18)),
    'c7': (["import std.vector;", "mut std::vector<int> s{};\n  s.push_back(5); s.push_back(7);\n  unsafe {\n    mut int* p = &s[1];\n    mut int d_ = 40;\n    std::destroy_at(p);\n    std::relocate_at(p, &d_);\n    std::construct_at(&d_, 2);\n  }\n  return s[1] + 2;"], (6259, 0, 0, 0, 0)),
    'c8': (["import std.vector;", "mut std::vector<std::unique_ptr<int>> s{};\n  s.push_back(std::make_unique<int>(5));\n  s.push_back(std::make_unique<int>(40));\n  mut int r = 0;\n  unsafe {\n    mut std::unique_ptr<int> d_ = std::make_unique<int>(1);\n    std::destroy_at(&d_);\n    std::relocate_at(&d_, &s[1]);\n    r = *d_;\n    std::construct_at(&s[1], std::make_unique<int>(2));\n  }\n  return r + 2;"], (5676, 3, 25, 1, 2)),
    'ord_owner_assign': (["import std.vector;", "mut std::unique_ptr<int> p = std::make_unique<int>(1); p = std::make_unique<int>(40); mut std::unique_ptr<int> q = std::make_unique<int>(2); p = std::move(q); return *p + 40;"], (164, 0, 0, 0, 0)),
    'ord_owner_loop': (["import std.vector;", "mut std::unique_ptr<int> p = std::make_unique<int>(0); for (mut int i = 0; i < 5; i++) p = std::make_unique<int>(*p + 1); return *p + 37;"], (423, 0, 0, 0, 0)),
    'ord_record_compound': (["import std.vector;\nexport class Acc { public: mut int total = 0; mut std::string log{}; constexpr Acc() {} };", "mut Acc a{}; for (mut int i = 0; i < 6; i++) { a.total += i; a.log += \"x\"; } return a.total + int(a.log.size()) + 21;"], (18721, 0, 0, 0, 0)),
    'ord_string_compound': (["import std.vector;", "mut std::string s = std::string(\"ab\"); s += std::string(\"cd\"); s += \"e\"; return int(s.size()) + 37;"], (14350, 0, 0, 0, 0)),
    'ord_string_field_assign': (["import std.vector;\nexport class Named { public: mut std::string name{}; mut int n = 0; constexpr Named() {} };", "mut Named x{}; x.name = std::string(\"abc\"); x.name = std::string(\"de\"); for (mut int i = 0; i < 3; i++) x.name = x.name + \"f\"; return int(x.name.size()) + 37;"], (27546, 0, 0, 0, 0)),
    'ord_string_move_assign': (["import std.vector;", "mut std::string a = std::string(\"abc\"); mut std::string b = std::string(\"z\"); b = std::move(a); return int(b.size()) + 39;"], (6823, 0, 0, 0, 0)),
    'ord_string_pass_return': (["import std.vector;\nconstexpr std::string twice(std::string s) { return s + s; }", "auto t = twice(std::string(\"abc\")); auto u = twice(std::move(t)); return int(u.size()) + 30;"], (18526, 0, 0, 0, 0)),
    'ord_vector_assign': (["import std.vector;", "mut std::vector<int> v{}; v.push_back(1); mut std::vector<int> w{}; w.push_back(2); w.push_back(3); v = std::move(w); return int(v.size()) + 40;"], (8950, 0, 0, 0, 0)),
    'ord_string_reassign_concat': (["import std.vector;", "mut std::string s = std::string(\"ab\"); s = std::string(\"x\") + s; return int(s.size()) + 39;"], (10770, 0, 0, 0, 0)),
    'rec_str_loop': (["import std.vector;\nexport class R1 { public: mut std::string f{}; constexpr R1() {} };", "mut R1 x{}; for (mut int i = 0; i < 3; i++) x.f = std::string(\"ab\"); return int(x.f.size()) + 40;"], (10990, 0, 0, 0, 0)),
    'rec_vec_loop': (["import std.vector;\nexport class R2 { public: mut std::vector<int> f{}; constexpr R2() {} };\nconstexpr std::vector<int> mk() { mut std::vector<int> v{}; v.push_back(1); return v; }", "mut R2 x{}; for (mut int i = 0; i < 3; i++) x.f = mk(); return int(x.f.size()) + 41;"], (10208, 0, 0, 0, 0)),
    'v1': (["import std.vector;", "mut std::string s = std::string(\"ab\"); s = s + std::string(\"x\"); return int(s.size()) + 39;"], (13462, 0, 0, 0, 0)),
    'v2': (["import std.vector;", "mut std::string s = std::string(\"ab\"); auto t = std::string(\"x\") + s; return int(t.size()) + 39;"], (10769, 0, 0, 0, 0)),
    'v3': (["import std.vector;", "mut std::string s = std::string(\"ab\"); s = std::string(\"x\") + std::string(\"y\"); return int(s.size()) + 40;"], (13843, 0, 0, 0, 0)),
    'r1': (["import std.vector;\nexport class Bi { public: mut int n = 1; constexpr Bi() {} constexpr Bi take() && { return std::move(this); } };", "auto b = Bi().take(); return b.n + 41;"], (62, 0, 0, 0, 0)),
    'r2': (["import std.vector;\nexport class Bs { public: mut std::string s{}; constexpr Bs() {} constexpr Bs take() && { return std::move(this); } };", "auto b = Bs().take(); return int(b.s.size()) + 42;"], (842, 0, 0, 0, 0)),
    'r5': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; constexpr Bd() {} constexpr Bd take() && { return std::move(this); } };", "auto b = Bd().take(); return b.d.x + 42;"], (95, 0, 0, 0, 0)),
    'r6': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } constexpr D take() && { return std::move(this); } };", "auto b = D().take(); return b.x + 42;"], (75, 0, 0, 0, 0)),
    'r7': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nconstexpr D pass(D d) { return std::move(d); }", "auto b = pass(D()); return b.x + 42;"], (73, 0, 0, 0, 0)),
    'r9': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; constexpr Bd() {} };\nconstexpr Bd pass(Bd b) { return std::move(b); }", "auto b = pass(Bd()); return b.d.x + 42;"], (93, 0, 0, 0, 0)),
    'r10': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; constexpr Bd() {} constexpr Bd take() && { return Bd(); } };", "auto b = Bd().take(); return b.d.x + 42;"], (128, 0, 0, 0, 0)),
    'r11': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; constexpr Bd() {} };", "mut Bd a{}; auto b = std::move(a); return b.d.x + 42;"], (86, 0, 0, 0, 0)),
    'r12': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; constexpr Bd() {} constexpr int get() && { return 42; } };", "return Bd().get();"], (79, 0, 0, 0, 0)),
    'r13': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; constexpr Bd() {} constexpr Bd take() && { return std::move(this); } };", "mut Bd a{}; auto b = std::move(a).take(); return b.d.x + 42;"], (99, 0, 0, 0, 0)),
    'r14': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; mut int n = 1; constexpr Bd() {} constexpr Bd take() && { return std::move(this); } constexpr int keep() && { return this.n; } };\nexport class Out { public: mut Bd b{}; constexpr Out() {} };", "mut Out o{}; auto b = std::move(o.b).take(); return b.d.x + 42;"], (132, 0, 0, 0, 0)),
    'r15': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; mut int n = 1; constexpr Bd() {} constexpr Bd take() && { return std::move(this); } constexpr int keep() && { return this.n; } };", "mut int n = 0; for (mut int i = 0; i < 3; i++) { auto b = Bd().take(); n = n + Bd().keep(); } return n + 39;"], (456, 0, 0, 0, 0)),
    'loc_vec': (["import std.vector;\nexport class Nv { public: mut std::vector<int> a{}; mut int v = 40; constexpr Nv() {} };", "mut Nv x{}; return x.v + 2;"], (619, 0, 0, 0, 0)),
    'mku_str': (["import std.vector;\nexport class Named { public: mut std::string s; mut int v; constexpr Named(int x) : s(std::string(\"ab\")), v(x) {} };", "auto p = std::make_unique<Named>(40); return p->v + 2;"], (3571, 0, 0, 0, 0)),
    'mku_vec': (["import std.vector;\nexport class Nv { public: mut std::vector<int> a{}; mut int v = 40; constexpr Nv() {} };", "auto p = std::make_unique<Nv>(); return p->v + 2;"], (692, 0, 0, 0, 0)),
    'mku_string_read': (["import std.vector;\nexport class Named { public: mut std::string n = std::string(\"ab\"); mut int v = 40; constexpr Named() {} };", "mut auto p = std::make_unique<Named>(); p->n.push_back(char(99)); return int(p->n.size()) + p->v - 1;"], (8028, 0, 0, 0, 0)),
    'h3': (["import std.vector;\nexport class R { public: mut void* q = nullptr; mut uint64_t n = 0u64; constexpr R() {} };\nexport class H { public: mut R r{}; mut int b = 2; constexpr H() {} };", "mut auto p = std::make_unique<H>(); p->r = R(); return p->b + 40;"], (170, 0, 0, 0, 0)),
    'h8': (["import std.vector;\nexport class H { public: mut void* q = nullptr; mut int b = 2; constexpr H() {} };", "mut auto p = std::make_unique<H>(); p->q = nullptr; return p->b + 40;"], (130, 0, 0, 0, 0)),
    'h9': (["import std.vector;\nexport class H { public: mut void* q = nullptr; mut int b = 2; constexpr H() {} };", "mut auto p = std::make_unique<H>(); return p->b + 40;"], (104, 0, 0, 0, 0)),
    'hp_nested': (["import std.vector;\nexport class In { public: mut int* q = nullptr; mut int n = 1; constexpr In() {} };\nexport class Mid { public: mut In a{}; mut In b{}; constexpr Mid() {} };\nexport class H { public: mut Mid m{}; constexpr H() {} };", "mut auto p = std::make_unique<H>(); p->m.b.q = nullptr; p->m.a.n = 40; return p->m.a.n + p->m.b.n + 1;"], (277, 0, 0, 0, 0)),
    'hp_vecval': (["import std.vector;\nexport class H { public: mut void* q = nullptr; mut int b = 2; constexpr H() {} };", "mut std::vector<H> v{}; for (mut int i = 0; i < 3; i++) { v.push_back(H()); v[0].q = nullptr; v[0].b = v[0].b + 1; } return v[0].b + 37;"], (10790, 0, 0, 0, 0)),
    'hc_ctor_writes': (["import std.vector;\nexport class W { public: mut int x = 1; mut std::vector<int> v{}; mut std::string s{}; constexpr W() { this.x = 5; this.x = this.x + 30; for (mut int i = 0; i < 20; i++) this.v.push_back(i); this.s = std::string(\"abc\"); this.s += \"defghijklmnopqrstuvwxyz\"; } };", "mut auto p = std::make_unique<W>(); mut int t = p->x; for (mut uint64_t i = 0u64; i < p->v.size(); i++) t = t + p->v[i]; return t + int(p->s.size()) - 209;"], (44689, 0, 0, 0, 0)),
    'hs_read': (["import std.vector;\nexport class Hs { public: mut std::string n = std::string(\"ab\"); mut int v = 40; constexpr Hs() {} };", "mut auto p = std::make_unique<Hs>(); return int(p->n.size()) + p->v;"], (3796, 0, 0, 0, 0)),
    'hs_append': (["import std.vector;\nexport class Hs { public: mut std::string n = std::string(\"ab\"); mut int v = 40; constexpr Hs() {} };", "mut auto p = std::make_unique<Hs>(); p->n += \"cd\"; p->n = std::string(\"xy\"); return int(p->n.size()) + 40;"], (11247, 0, 0, 0, 0)),
    'hv_push': (["import std.vector;\nexport class Hv { public: mut std::vector<int> a{}; mut int v = 40; constexpr Hv() {} };", "mut auto p = std::make_unique<Hv>(); p->a.push_back(1); p->a.push_back(2); return int(p->a.size()) + p->v;"], (6672, 0, 0, 0, 0)),
    'hv_assign': (["import std.vector;\nexport class Hv { public: mut std::vector<int> a{}; mut int v = 40; constexpr Hv() {} };", "mut auto p = std::make_unique<Hv>(); mut std::vector<int> w{}; w.push_back(3); p->a = std::move(w); for (mut int i = 0; i < 3; i++) p->a.push_back(i); return int(p->a.size()) + 38;"], (10453, 0, 0, 0, 0)),
    'hs_vec': (["import std.vector;\nexport class Hs { public: mut std::string n{}; constexpr Hs() {} };", "mut std::vector<std::unique_ptr<Hs>> v{}; for (mut int i = 0; i < 3; i++) { v.push_back(std::make_unique<Hs>()); v[0]->n += \"a\"; } return int(v[0]->n.size()) + 39;"], (22918, 0, 0, 0, 0)),
    'b_arr_owner': (["import std.vector;\nconstexpr int sc_owner(std::unique_ptr<int>& x) { return *x; }\nconstexpr int pm_1(mut std::unique_ptr<int> v) { return sc_owner(v); }", "mut int r = 0;\n  mut std::unique_ptr<int>[2] s = {std::make_unique<int>(5), std::make_unique<int>(7)};\n  r = r + pm_1(std::move(s[1]));\n  s[1] = std::make_unique<int>(7);\n  r = r + sc_owner(s[1]);\n  return r;"], (238, 5, 1, 6, 18)),
    'b_arr_string': (["import std.vector;\nconstexpr std::string mkstr(int n) { mut std::string s{}; mut int i = 0; while (i < n) { s.push_back('a'); i = i + 1; } return s; }\nconstexpr int sc_string(std::string& x) { return int(x.size()); }\nconstexpr int pm_1(mut std::string v) { return sc_string(v); }", "mut int r = 0;\n  mut std::string[2] s = {mkstr(3), mkstr(5)};\n  r = r + pm_1(std::move(s[1]));\n  s[1] = mkstr(5);\n  r = r + sc_string(s[1]);\n  return r;"], (45348, 5, 1, 6, 18)),
    'b_heap_ptr_assign': (["import std.vector;\nconstexpr int sc_pointer(int*& x) { unsafe { return *x; } }", "mut int r = 0;\n  mut int anchor0 = 3;\n  mut int anchor1 = 4;\n  mut std::unique_ptr<int*> s = std::make_unique<int*>(&anchor0);\n  *s = &anchor1;\n  r = r + sc_pointer(*s);\n  return r;"], (124, 5, 1, 6, 18)),
    'b_heap_ptr_loop': (["import std.vector;\nconstexpr int sc_pointer(int*& x) { unsafe { return *x; } }", "mut int r = 0;\n  mut int anchor0 = 3;\n  mut int anchor1 = 4;\n  mut std::unique_ptr<int*> s = std::make_unique<int*>(&anchor0);\n  for (mut int k_ = 0; k_ < 3; k_++) { if (k_ == 1) { *s = &anchor0; } else { *s = &anchor1; } r = r + sc_pointer(*s); }\n  r = r + sc_pointer(*s);\n  return r;"], (314, 5, 1, 6, 18)),
    'b_rec1_str_loop': (["import std.vector;\nconstexpr std::string mkstr(int n) { mut std::string s{}; mut int i = 0; while (i < n) { s.push_back('a'); i = i + 1; } return s; }\nconstexpr int sc_string(std::string& x) { return int(x.size()); }\nexport class R1_1 { public: mut std::string f; constexpr R1_1(std::string f) : f(std::move(f)) {}  };", "mut int r = 0;\n  mut R1_1 s{mkstr(3)};\n  for (mut int k_ = 0; k_ < 3; k_++) { if (k_ == 1) { s.f = mkstr(3); } else { s.f = mkstr(5); } r = r + sc_string(s.f); }\n  r = r + sc_string(s.f);\n  return r;"], (57732, 5, 1, 6, 18)),
    'b_rec1_vec_ret': (["import std.vector;\nconstexpr std::vector<int> mkvec(int n) { mut std::vector<int> v{}; mut int i = 0; while (i < n) { v.push_back(i); i = i + 1; } return v; }\nconstexpr int sc_vector(std::vector<int>& x) { return int(x.size()); }\nexport class R1_1 { public: mut std::vector<int> f; constexpr R1_1(std::vector<int> f) : f(std::move(f)) {}  };\nconstexpr std::vector<int> rv_1(int k) { if (k == 0) { return mkvec(1); } return mkvec(2); }", "mut int r = 0;\n  mut R1_1 s{mkvec(1)};\n  s.f = rv_1(1);\n  r = r + sc_vector(s.f);\n  s.f = rv_1(0);\n  r = r + sc_vector(s.f);\n  return r;"], (12527, 5, 1, 6, 18)),
    'rf10': (["import std.vector;\nconstexpr int sz(std::vector<int>& x) { return int(x.size()); }\nconstexpr std::vector<int> mk(int n) { mut std::vector<int> v{}; for (mut int i = 0; i < n; i++) v.push_back(i); return v; }\nexport class R { public: mut std::vector<int> f{}; constexpr R() {} };", "mut R s{}; mut int r = sz(s.f); s.f = mk(1); return r + sz(s.f) + 41;"], (4021, 0, 0, 0, 0)),
    'ap3': (["import std.vector;\nconstexpr int take(mut std::unique_ptr<int> v) { return *v; }", "mut std::unique_ptr<int>[2] s = {std::make_unique<int>(5), std::make_unique<int>(37)}; auto t = std::move(s[1]); return *t + 5;"], (136, 0, 0, 0, 0)),
    'ae_nested': (["import std.vector;\nconstexpr int take(mut std::unique_ptr<int> v) { return *v; }\nconstexpr int takes(mut std::string v) { return int(v.size()); }\nexport class Box { public: mut std::string[2] a = {std::string(\"ab\"), std::string(\"cde\")}; constexpr Box() {} };", "mut Box b{}; mut int r = takes(std::move(b.a[1])); b.a[1] = std::string(\"z\"); return r + int(b.a[1].size()) + 38;"], (10678, 0, 0, 0, 0)),
    'ae_2d': (["import std.vector;\nconstexpr int take(mut std::unique_ptr<int> v) { return *v; }\nconstexpr int takes(mut std::string v) { return int(v.size()); }", "mut std::string[2][2] s = {{std::string(\"a\"), std::string(\"bb\")}, {std::string(\"ccc\"), std::string(\"dddd\")}}; mut int r = takes(std::move(s[1][0])); return r + 39;"], (13994, 0, 0, 0, 0)),
    'ae_func': (["import std.vector;\nconstexpr int take(mut std::unique_ptr<int> v) { return *v; }\nconstexpr int takes(mut std::string v) { return int(v.size()); }\nconstexpr int part() { mut std::unique_ptr<int>[2] s = {std::make_unique<int>(1), std::make_unique<int>(2)}; return take(std::move(s[0])); }", "mut int r = part(); mut std::unique_ptr<int>[2] t = {std::make_unique<int>(10), std::make_unique<int>(30)}; return r + *t[0] + *t[1] + 1;"], (277, 0, 0, 0, 0)),
    'sf_move_assign': (["import std.vector;\nexport class One { public: mut std::string f = std::string(\"ab\"); constexpr One() {} };", "mut One o{}; auto s = std::move(o.f); o.f = std::string(\"xyz\"); auto c = std::move(o); return int(s.size() + c.f.size()) + 37;"], (7258, 0, 0, 0, 0)),
    'sf_ref_loop': (["import std.vector;\nconstexpr int sz(std::string& x) { return int(x.size()); }\nexport class One { public: mut std::string f = std::string(\"ab\"); constexpr One() {} };", "mut One o{}; mut int r = 0; for (mut int i = 0; i < 3; i++) { r = r + sz(o.f); o.f = std::string(\"abc\"); } auto s = std::move(o.f); o.f = std::string(\"q\"); return r + int(s.size()) + sz(o.f) + 30;"], (18245, 0, 0, 0, 0)),
}
# Temporary, ruled divergence: the interpreter refuses assigning to a
# moved-from binding, which the language allows. Each case records both
# engines' answers and must flip to CASES once the evaluator is fixed.
DIVERGENT = {
    'ord_record_copy_move': (["import std.vector;\nexport class Pair { public: mut std::string a{}; mut std::vector<int> b{}; constexpr Pair() {} };\nconstexpr Pair make(int n) { mut Pair p{}; p.a = std::string(\"ab\"); for (mut int i = 0; i < n; i++) p.b.push_back(i); return p; }", "mut Pair x = make(3); auto y = std::move(x); x = make(5); x = std::move(y); for (mut int i = 0; i < 2; i++) x = make(i); return int(x.b.size()) + int(x.a.size()) + 39;"], (27058, 1, 2, 4, 12), (41889, 0, 0, 0, 0)),
    'ord_vector_pass_return': (["import std.vector;\nconstexpr std::vector<int> add(mut std::vector<int> v, int x) { v.push_back(x); return v; }", "mut std::vector<int> v{}; for (mut int i = 0; i < 5; i++) v = add(std::move(v), i); return int(v.size()) + 37;"], (2755, 1, 2, 9, 16), (11717, 0, 0, 0, 0)),
    'r16': (["import std.vector;\nexport class D { public: mut int x = 0; constexpr D() {} ~D() { this.x = 0; } };\nexport class Bd { public: mut D d{}; mut int n = 1; constexpr Bd() {} constexpr Bd take() && { return std::move(this); } constexpr int keep() && { return this.n; } };", "mut Bd a{}; auto b = std::move(a).take(); a = Bd(); return a.n + 41;"], (82, 1, 2, 6, 11), (155, 0, 0, 0, 0)),
    'ib2': (["import std.vector;\nexport class H { public: mut int f = 40; mut int g = 2; constexpr H() {} };", "mut auto p = std::make_unique<H>(); auto y = std::move(p->f); return y + 2;"], (76, 3, 2, 6, 14), (108, 0, 0, 0, 0)),
    'ib2s': (["import std.vector;\nexport class H { public: mut std::string f = std::string(\"ab\"); constexpr H() {} };", "mut auto p = std::make_unique<H>(); auto y = std::move(p->f); p->f = std::string(\"c\"); return int(y.size() + p->f.size()) + 39;"], (5539, 3, 4, 1, 2), (7181, 0, 0, 0, 0)),
    'ib3': (["import std.vector;\nexport enum class E { A(int v), B(std::string s) };", "mut E e = E::B(std::string(\"x\")); auto m = std::move(e); e = E::A(42); return 42;"], (2721, 5, 2, 2, 12), (3296, 0, 0, 0, 0)),
    'ib3i': (["import std.vector;\nexport enum class E { A(int v), B(int w) };", "mut E e = E::B(1); auto m = std::move(e); e = E::A(42); return 42;"], (16, 3, 2, 1, 10), (50, 0, 0, 0, 0)),
}

import os
from pathlib import Path
import re
import subprocess
import sys

gti = sys.argv[1]
template = Path("library.gti").read_text()
marker = "constexpr int helper() {\n  return 42;\n}"
assert template.count(marker) == 1 and template.count("// prelude\n") == 1
TRACE = (r" steps=(\d+) failure=(\d+) function=(\d+) block=(\d+) instruction=(\d+)")


def run(engine, limit):
    env = dict(os.environ, GTI_MACRO_ENGINE=engine, GTI_MACRO_DISABLE_REPLAY="1",
               GTI_TRACE_MACRO_UNITS="1")
    done = subprocess.run([gti, "main.gti", "--emit-mir", "-o", os.devnull,
                           "--constexpr-steps", str(limit)],
                          env=env, capture_output=True, text=True, timeout=60)
    log = done.stderr
    trace = re.findall(r"macro-execution engine=" + engine + TRACE, log)
    assert len(trace) == 1, (engine, limit, log)
    trace = tuple(map(int, trace[0]))
    request = re.findall(r"macro-request request=(\d+) producer=([0-9a-f]+) .* steps=(\d+)", log)
    outcome = re.findall(r"macro-outcome request=(\d+) producer=([0-9a-f]+) steps=(\d+) failure=(\d+) sealed=(\d+)", log)
    assert len(request) == len(outcome) == 1 and request[0][:2] == outcome[0][:2], (engine, log)
    assert outcome[0][2:] == (str(trace[0]), str(trace[1]), str(int(trace[1] == 0))), (engine, log)
    assert done.returncode == (65 if trace[1] else 0), (engine, limit, log)
    assert "macro-replay " not in log and "macro-orc " not in log, (engine, log)
    if engine == "aot":
        assert len(re.findall(r"macro-native request=" + request[0][0], log)) == 1, log
        assert "macro-run " not in log, log
    else:
        assert "macro-native " not in log, log
    diagnostics = [row for row in log.splitlines() if ": error[" in row or ": note:" in row]
    return trace, int(request[0][2]), diagnostics


def select(name):
    source = CASES[name][0]
    prelude, body = source if isinstance(source, list) else ("", source)
    Path("library.gti").write_text(template.replace("// prelude\n", prelude + "\n").replace(
        marker, "constexpr int helper() {\n  " + body + "\n}"))


def parity(name, limit):
    """Both engines give the same answer, first failure, charge and diagnostics."""
    interpreter = run("interpreter", limit)
    native = run("aot", limit)
    assert interpreter[0] == native[0] and interpreter[2] == native[2], (name, limit, interpreter, native)
    return interpreter


LARGE = 1000000


# Ordinary code runs at a full budget: a growing container reserves its
# charge before it spends it, so a tight budget can stop it earlier.
for name, (_, expected) in CASES.items():
    select(name)
    trace = parity(name, LARGE)[0]
    assert trace == expected, (name, trace, expected)

# Each listed divergence must keep both recorded answers until the evaluator
# accepts the program; then it moves to CASES.
for name, (source, interpreter, native) in DIVERGENT.items():
    CASES[name] = (source, None)
    select(name)
    assert run("interpreter", LARGE)[0] == interpreter, name
    assert run("aot", LARGE)[0] == native, name
