"""v77_addrorder: constants that hold an address (G4), third set, written against L's design (DESIGN P6-G4) before it is built.
The design fills a holder's writable copy on first use and fills its targets first. So: does the ORDER of first uses change steps
or values (a target used directly after, or before, it was reached through a holder), holders of holders, a holder reached only by
address, a holder passed to a function, a pointer stepped across an array of holders.
A constant holding the address one past the end of an array (&T[3]) is rejected by the language (S2016), so it is not here.
Every program is accepted by the language; after the fix every row must match. Hand value -1 = the macro is expected to fail."""
from vharness import main
c={}
def u(n,b,w=-1,p=''): c[n]=(p,b,w)
O='constexpr int one = 3;\nconstexpr int two = 4;\n'
W=O+'constexpr const int* where = &one;\nconstexpr const int* const* pp = &where;\n'
HD='class Hd { public: const int* p = nullptr; constexpr Hd(const int* a) : p(a) {} };\n'
H=O+HD+'constexpr Hd H = Hd(&one);\nconstexpr const Hd* ph = &H;\n'
H2=H+'class H2 { public: const Hd* q = nullptr; constexpr H2(const Hd* a) : q(a) {} };\nconstexpr H2 HH = H2(&H);\n'
HS=O+HD+'constexpr Hd[2] HS = {Hd(&one), Hd(&two)};\nconstexpr const Hd* phs = &HS[0];\n'
u('ord_ptr_then_target','unsafe { int a = *where; return a + one; }',6,W)
u('ord_target_then_ptr','int a = one; unsafe { return a + *where; }',6,W)
u('ord_pp_then_w','unsafe { int a = **pp; return a + *where; }',6,W)
u('ord_w_then_pp','unsafe { int a = *where; return a + **pp; }',6,W)
u('ord_ph_then_h','unsafe { int a = *ph->p; return a + *H.p; }',6,H)
u('ord_h_then_ph','unsafe { int a = *H.p; return a + *ph->p; }',6,H)
u('ord_ph_then_h_then_one','unsafe { int a = *ph->p; int b = *H.p; return a + b + one; }',9,H)
u('twice_same','unsafe { return *where + *where + *where; }',9,W)
u('deep','unsafe { return *HH.q->p; }',3,H2)
u('deep_then_mid','unsafe { int a = *HH.q->p; return a + *H.p; }',6,H2)
u('mid_then_deep','unsafe { int a = *H.p; return a + *HH.q->p; }',6,H2)
u('deep_eq','unsafe { return (HH.q == ph ? 1 : 0) + (HH.q->p == H.p ? 2 : 0) + (HH.q == &H ? 4 : 0); }',7,H2)
u('only_by_addr','unsafe { const Hd* q = &H; return q == ph ? 1 : 0; }',1,H)
u('only_by_addr_read','unsafe { const Hd* q = &H; return *q->p; }',3,H)
u('by_ref','return rd(H);',3,H+'constexpr int rd(Hd& h) { unsafe { return *h.p; } }\n')
u('by_ptr','unsafe { return rp(ph); }',3,H+'constexpr int rp(const Hd* h) { unsafe { return *h->p; } }\n')
u('by_value','return rv(H);',3,H+'constexpr int rv(Hd h) { unsafe { return *h.p; } }\n')
u('copies','Hd a = H; Hd b = a; unsafe { return *b.p + (b.p == ph->p ? 1 : 0); }',4,H)
u('untaken','mut int k = 1; if (k == 2) { unsafe { return *ph->p; } } return k;',1,H)
u('in_loop','mut int s = 0; for (mut int i = 0; i < 9; i = i + 1) { unsafe { s = s + *ph->p + *H.p; } } return s;',54,H)
u('holders_walk','unsafe { return *phs->p + *(phs + 1)->p; }',7,HS)
u('holders_walk_end','unsafe { const Hd* e = phs + 2; return e == phs ? 1 : 2; }',2,HS)
u('holders_walk_past','unsafe { return *(phs + 2)->p; }',-1,HS)
main(c)
