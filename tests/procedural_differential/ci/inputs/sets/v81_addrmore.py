"""v81_addrmore: constants that hold an address, fourth set, written after reading f55e3694c and 4bbb3570d.
Difference with constants in every pairing; a holder first used inside a called function, in a branch, in a loop body only on a
later round, and by two functions; a holder of more than 64 KiB (the commit's copy limit); a reference field's target used both ways.
Hand value -1 = the macro is expected to fail."""
from vharness import main
c={}
def u(n,b,w=-1,p=''): c[n]=(p,b,w)
O='constexpr int one = 3;\nconstexpr int two = 4;\n'
W=O+'constexpr const int* where = &one;\nconstexpr const int* other = &two;\n'
T='constexpr int[3] T = {1, 2, 3};\nconstexpr int[3] U = {7, 8, 9};\nconstexpr const int* t0 = &T[0];\nconstexpr const int* t2 = &T[2];\nconstexpr const int* u1 = &U[1];\n'
K='class K { public: int n = 2; int m = 5; constexpr K() {} };\nconstexpr K G = K();\nconstexpr const int* gn = &G.n;\nconstexpr const int* gm = &G.m;\n'
HD='class Hd { public: const int* p = nullptr; constexpr Hd(const int* a) : p(a) {} };\n'
H=O+HD+'constexpr Hd H = Hd(&one);\nconstexpr const Hd* ph = &H;\n'
# --- difference
u('d_same_const','unsafe { return int(where - where) + 7; }',7,W)
u('d_same_const_two_names','unsafe { return int(w2 - where) + 7; }',7,W+'constexpr const int* w2 = &one;\n')
u('d_const_local','int k = 1; unsafe { const int* q = &k; return int(q - where) + 7; }',-1,W)
u('d_local_const','int k = 1; unsafe { const int* q = &k; return int(where - q) + 7; }',-1,W)
u('d_const_formed','unsafe { const int* q = &one; return int(q - where) + 7; }',7,W)
u('d_const_formed_other','unsafe { const int* q = &two; return int(q - where) + 7; }',-1,W)
u('d_fields_one_const','unsafe { return int(gm - gn) + 7; }',-1,K)
u('d_elem_elem','unsafe { return int(t2 - t0) + 7; }',9,T)
u('d_elem_other_arr','unsafe { return int(u1 - t0) + 7; }',-1,T)
u('d_elem_scalar_const','unsafe { return int(t0 - sc) + 7; }',-1,T+'constexpr int s = 5;\nconstexpr const int* sc = &s;\n')
u('d_elem_local_arr','int[3] a = {1, 2, 3}; unsafe { const int* q = &a[1]; return int(q - t0) + 7; }',-1,T)
u('d_stepped','unsafe { const int* q = t0 + 2; return int(q - t2) + int(t2 - q) + 7; }',7,T)
# --- where the first use happens
u('first_in_callee','return rd() + rd();',6,H+'constexpr int rd() { unsafe { return *H.p; } }\n')
u('first_in_callee_ptr','return rp() + rp();',6,H+'constexpr int rp() { unsafe { return *ph->p; } }\n')
u('first_in_two_fns','return ra() + rb();',6,H+'constexpr int ra() { unsafe { return *H.p; } }\nconstexpr int rb() { unsafe { return *ph->p; } }\n')
u('first_in_branch','mut int k = 2; mut int s = 0; if (k == 2) { unsafe { s = *H.p; } } unsafe { return s + *ph->p; }',6,H)
u('first_in_else','mut int k = 1; mut int s = 0; if (k == 2) { unsafe { s = *H.p; } } else { s = 1; } unsafe { return s + *ph->p; }',4,H)
u('first_late_round','mut int s = 0; for (mut int i = 0; i < 6; i = i + 1) { if (i > 3) { unsafe { s = s + *ph->p; } } } return s;',6,H)
u('first_in_callee_arg','return take(H) + take(H);',6,H+'constexpr int take(Hd& h) { unsafe { return *h.p; } }\n')
u('recursive','return rec(4);',12,H+'constexpr int rec(int n) { if (n == 0) { return 0; } unsafe { return *ph->p + rec(n - 1); } }\n')
u('ret_holder','Hd x = mk(); unsafe { return *x.p; }',3,H+'constexpr Hd mk() { return H; }\n')
u('ret_ptr','unsafe { const int* q = gp(); return *q; }',3,H+'constexpr const int* gp() { return H.p; }\n')
# --- reference field
RF=O+'class Rf { public: int& r; constexpr Rf(int& a) : r(a) {} };\nconstexpr Rf RG = Rf(one);\n'
u('ref_then_target','int a = RG.r; return a + one;',6,RF)
u('target_then_ref','int a = one; return a + RG.r;',6,RF)
u('ref_copy','Rf x = RG; return x.r + RG.r;',6,RF)
# --- the copy limit of f55e3694c
BIG='constexpr int[9000] B = {};\n'
u('big_holder_small','unsafe { return *SH[1].p + int(B[5]); }',4,O+HD+BIG+'constexpr Hd[2] SH = {Hd(&one), Hd(&two)};\n')
u('big_target','unsafe { return *bp + 1; }',1,BIG+'constexpr const int* bp = &B[8999];\n')
main(c)
