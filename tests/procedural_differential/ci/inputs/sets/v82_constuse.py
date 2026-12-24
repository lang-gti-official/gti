"""v82_constuse: large constants and their first use (027bb53b5), holders and elements above 64 KiB (cab9197ad).
Hand value -1 = the macro is expected to fail."""
from vharness import main
c={}
def u(n,b,w=-1,p=''): c[n]=(p,b,w)
O='constexpr int one = 3;\nconstexpr int two = 4;\n'
u('two_big','return int(A[5]) + int(B[7]) + 1;',-1,'constexpr int[32768] A = {};\nconstexpr int[32768] B = {};\n')
u('two_big_one_used','return int(A[5]) + 1;',1,'constexpr int[32768] A = {};\nconstexpr int[32768] B = {};\n')
u('two_mid','return int(A[5]) + int(B[7]) + 1;',1,'constexpr int[30000] A = {};\nconstexpr int[30000] B = {};\n')
u('three_mid','return int(A[5]) + int(B[7]) + int(C[1]) + 1;',-1,'constexpr int[30000] A = {};\nconstexpr int[30000] B = {};\nconstexpr int[30000] C = {};\n')
u('one_mid_twice','return int(A[5]) + int(A[7]) + 1;',1,'constexpr int[30000] A = {};\n')
u('big_in_callee','return f() + f() + 1;',1,'constexpr int[30000] A = {};\nconstexpr int f() { return int(A[9]); }\n')
u('big_by_ptr_two','unsafe { return *pa + *pb + 1; }',-1,'constexpr int[32768] A = {};\nconstexpr int[32768] B = {};\nconstexpr const int* pa = &A[1];\nconstexpr const int* pb = &B[1];\n')
u('big_by_ptr_mid','unsafe { return *pa + *pb + 1; }',1,'constexpr int[30000] A = {};\nconstexpr int[30000] B = {};\nconstexpr const int* pa = &A[1];\nconstexpr const int* pb = &B[29999];\n')
BG=O+'class Big { public: int[20000] pad = {}; const int* p = nullptr; constexpr Big(const int* a) : p(a) {} };\nconstexpr Big BG = Big(&one);\n'
u('holder_80k','unsafe { return *BG.p + int(BG.pad[19999]); }',3,BG)
u('holder_80k_ptr','unsafe { return *pb->p; }',3,BG+'constexpr const Big* pb = &BG;\n')
u('holder_80k_copy','Big x = BG; unsafe { return *x.p + int(x.pad[3]); }',3,BG)
u('holder_80k_two','unsafe { return *BG.p + *B2.p; }',7,BG+'constexpr Big B2 = Big(&two);\n')
WD='class W { public: int[20000] pad = {}; int v = 3; constexpr W() {} };\nconstexpr W[2] WA = {W(), W()};\n'
u('wide_elem_direct','unsafe { const W* q = &WA[1]; return q->v; }',3,WD)
u('wide_elem_const','unsafe { return *wp; }',3,WD+'constexpr const int* wp = &WA[1].v;\n')
u('wide_elem_holder','unsafe { return h.w->v; }',3,WD+'class Hw { public: const W* w = nullptr; constexpr Hw(const W* a) : w(a) {} };\nconstexpr Hw h = Hw(&WA[1]);\n')
u('wide_elem_step','unsafe { const W* q = &WA[0]; const W* r = q + 1; return r->v + int(r - q); }',4,WD)
u('local_next_to_holder','int k = 5; unsafe { const int* q = &k; return *q + *HH.p + *q + *HH.p; }',16,O+'class Hd { public: const int* p = nullptr; constexpr Hd(const int* a) : p(a) {} };\nconstexpr Hd HH = Hd(&one);\n')
main(c)
