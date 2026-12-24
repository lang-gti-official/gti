"""v79_penumaddr: a constant payload enum that holds an address (the ruling "ptr_in_penum", 2026-12-22). A probe of the claim that the
interpreter's failure on `switch (PG)` is its own bug: the same value copied first, payloads with and without an address, the
other alternative, a holder class as payload, the enum inside a class and an array.
(A constant PP::A(nullptr) is rejected by the language, S2057, so null is not here.)"""
from vharness import main
c={}
def u(n,b,w=-1,p=''): c[n]=(p,b,w)
O='constexpr int one = 3;\nconstexpr int two = 4;\n'
PP=O+'enum class PP { A(const int* p), Z };\nconstexpr PP PG = PP::A(&one);\nconstexpr PP PZ = PP::Z;\n'
P2=O+'enum class P2 { A(const int* p, int n), Z };\nconstexpr P2 QG = P2::A(&one, 9);\n'
SW='{ case PP::A(p): unsafe { return *p; } case PP::Z: return 0; }'
u('pen_switch','switch (PG) '+SW,3,PP)
u('pen_copy','PP x = PG; switch (x) '+SW,3,PP)
u('pen_copy2','PP x = PG; PP y = x; switch (y) '+SW,3,PP)
u('pen_switch_noread','switch (PG) { case PP::A(p): return 1; case PP::Z: return 0; }',1,PP)
u('pen_switch_cmp','switch (PG) { case PP::A(p): unsafe { return p == &one ? 1 : 2; } case PP::Z: return 0; }',1,PP)
u('pen_other','switch (PZ) '+SW,0,PP)
u('pen_int_only','switch (QG) { case P2::A(p, n): return n; case P2::Z: return 0; }',9,P2)
u('pen_int_only_copy','P2 x = QG; switch (x) { case P2::A(p, n): return n; case P2::Z: return 0; }',9,P2)
u('pen_both','switch (QG) { case P2::A(p, n): unsafe { return n + *p; } case P2::Z: return 0; }',12,P2)
u('pen_both_copy','P2 x = QG; switch (x) { case P2::A(p, n): unsafe { return n + *p; } case P2::Z: return 0; }',12,P2)
u('pen_noaddr','switch (NG) { case NP::A(n): return n; case NP::Z: return 0; }',9,'enum class NP { A(int n), Z };\nconstexpr NP NG = NP::A(9);\n')
u('pen_in_class','switch (CG.e) '+SW,3,PP+'class Ce { public: PP e; int k = 1; constexpr Ce() : e(PP::A(&one)) {} };\nconstexpr Ce CG = Ce();\n')
u('pen_in_arr','switch (AG[1]) '+SW,4,PP+'constexpr PP[2] AG = {PP::Z, PP::A(&two)};\n')
main(c)
