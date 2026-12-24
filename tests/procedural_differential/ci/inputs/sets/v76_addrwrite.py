"""v76_addrwrite: constants that hold an address (G4), second set, written before the fix (owner: G4 is fixed before the final run).
Every program here is accepted by the language, so after the fix every row must be a match.
Covered: equality (never ordering, the language has none) with locals, other constants and null; pointer difference across
constants (the interpreter fails); stepping to the end, past it, before the start and back; a nested place; a constant copied from a constant; an array of holders; an optional holding an address;
a class constant holding text, reached by address; many reads.
What the language rejects (writes, casts, ordering, addresses of non-constants) is in v76x_rejected.py, which is a record, not a set.
Hand value -1 = the macro is expected to fail."""
from vharness import main
c={}
def u(n,b,w=-1,p=''): c[n]=(p,b,w)
O='constexpr int one = 3;\nconstexpr int two = 4;\n'
W=O+'constexpr const int* where = &one;\n'
T='constexpr int[3] T = {1, 2, 3};\nconstexpr const int* pa = &T[0];\nconstexpr const int* pe = &T[1];\nconstexpr const int* pz = &T[2];\n'
K='class K { public: int n = 2; int m = 5; constexpr K() {} };\nconstexpr K G = K();\nconstexpr const K* pk = &G;\n'
HD='class Hd { public: const int* p = nullptr; constexpr Hd(const int* a) : p(a) {} };\n'
NE='class In { public: int a = 6; int b = 7; constexpr In() {} };\nclass Out { public: In[2] xs; constexpr Out() : xs({In(), In()}) {} };\nconstexpr Out GO = Out();\nconstexpr const int* pn = &GO.xs[1].b;\n'
# --- equality and difference
u('eq_local','int k = 3; unsafe { return where == &k ? 1 : 0; }',0,W)
u('eq_other_const','unsafe { return where == pc ? 1 : 0; }',0,W+'constexpr const int* pc = &two;\n')
u('eq_same_value','unsafe { return pa2 == pb2 ? 1 : 0; }',0,'constexpr int s1 = 3;\nconstexpr int s2 = 3;\nconstexpr const int* pa2 = &s1;\nconstexpr const int* pb2 = &s2;\n')
u('nonnull','unsafe { return where != nullptr ? 1 : 0; }',1,W)
u('diff_other_const','unsafe { return int(pc - where); }',-1,W+'constexpr const int* pc = &two;\n')
u('diff_inside','unsafe { return int(pz - pa) + int(pa - pe); }',1,T)
# --- stepping
u('step_end_cmp','unsafe { const int* e = pz + 1; return e == pz ? 1 : 2; }',2,T)
u('step_end_read','unsafe { const int* e = pz + 1; return *e; }',-1,T)
u('step_beyond','unsafe { const int* e = pz + 2; return e == pz ? 1 : 2; }',-1,T)
u('step_before','unsafe { const int* e = pa - 1; return e == pa ? 1 : 2; }',-1,T)
u('step_back_in','unsafe { const int* e = pz + 1; const int* b = e - 3; return *b; }',1,T)
u('step_walk','mut int s = 0; unsafe { mut const int* q = pa; while (q != pz + 1) { s = s + *q; q = q + 1; } } return s;',6,T)
u('step_scalar','unsafe { const int* e = where + 1; return e == where ? 1 : 2; }',-1,W)
u('step_scalar_read','unsafe { const int* e = where + 1; return *e; }',-1,W)
u('step_field','unsafe { const int* f = &pk->n; return *(f + 1); }',-1,K)
u('field_of','unsafe { const int* f = &pk->m; return *f + pk->n; }',7,K)
# --- the end of one constant is not the start of the next, wherever the host puts them
TU=T+'constexpr int[3] U = {7, 8, 9};\nconstexpr const int* ua = &U[0];\nconstexpr const int* uz = &U[2];\n'
u('end_eq_next','unsafe { const int* e = pz + 1; return (e == ua ? 1 : 0) + (uz + 1 == pa ? 2 : 0); }',0,TU)
u('end_eq_own','unsafe { const int* e = pz + 1; const int* f = pa + 3; return e == f ? 1 : 0; }',1,TU)
# --- shapes the representation must carry
u('nest_read','unsafe { return *pn; }',7,NE)
u('nest_eq','unsafe { return (pn == &GO.xs[1].b ? 1 : 0) + (pn == &GO.xs[0].b ? 2 : 0); }',1,NE)
u('nest_step','unsafe { return *(pn - 1); }',-1,NE)
u('chain','unsafe { return *w2 + (w2 == where ? 1 : 0); }',4,W+'constexpr const int* w2 = where;\n')
u('holder','unsafe { return *H.p; }',3,O+HD+'constexpr Hd H = Hd(&one);\n')
u('holder_copy','Hd h = H; unsafe { return *h.p + (h.p == H.p ? 1 : 0); }',4,O+HD+'constexpr Hd H = Hd(&one);\n')
u('holders_arr','unsafe { return *HS[0].p + *HS[1].p; }',7,O+HD+'constexpr Hd[2] HS = {Hd(&one), Hd(&two)};\n')
u('holder_null','unsafe { return H0.p == nullptr ? 1 : 0; }',1,HD+'constexpr Hd H0 = Hd(nullptr);\n')
u('holder_null_read','unsafe { return *H0.p; }',-1,HD+'constexpr Hd H0 = Hd(nullptr);\n')
u('holder_ptr','unsafe { return *ph->p; }',3,O+HD+'constexpr Hd H = Hd(&one);\nconstexpr const Hd* ph = &H;\n')
u('opt_ptr','unsafe { return op.has_value() ? **op : 0; }',3,O+'constexpr std::optional<const int*> op = std::optional<const int*>(&one);\n')
u('text_holder','unsafe { return int(pnm->s.size()) + pnm->k; }',7,'class Nm { public: std::string_view s; int k = 2; constexpr Nm() : s("hello") {} };\nconstexpr Nm NG = Nm();\nconstexpr const Nm* pnm = &NG;\n')
u('many_reads','mut int s = 0; for (mut int i = 0; i < 50; i = i + 1) { unsafe { s = s + *where + pe[i % 2]; } } return s % 50;',25,W+'constexpr int[3] T = {1, 2, 3};\nconstexpr const int* pe = &T[1];\n')
main(c)
