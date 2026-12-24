"""v70_drop: P6-DROP (2026-12-21). Native skipped the destructor of a live object when a stale record of a value moved out of an
rvalue receiver matched a later object at the same stack address. Every destructor adds 1 through a pointer; the value is the count,
and the hand value is the count the language requires. Independent of phase6/l/drop (only the trigger, an rvalue-receiver method that
moves a field out, is taken from L's finding)."""
from vharness import main
c={}
P='''class P { public: mut int* o = nullptr; mut int b = 2; constexpr P(int* p) : o(p) {} };
class Q { public: mut uint64_t a = 1; mut uint64_t b = 2; constexpr Q(int* p) {} };
class Big { public: mut int* o = nullptr; mut int b = 2; mut uint64_t c = 3; constexpr Big(int* p) : o(p) {} };
class Z { public: constexpr Z(int* p) {} };
class Ld { public: mut int* o = nullptr; mut int b = 2; constexpr Ld(int* p) : o(p) {} ~Ld() { unsafe { *this.o += 1; } } };
class Own<T> { public: mut T a; mut T b; constexpr Own(int* p) : a(T(p)), b(T(p)) {}
  constexpr T ta() && { return std::move(this.a); }
  constexpr T tb() && { return std::move(this.b); } };
class Arr<T> { public: mut T[2] xs; constexpr Arr(int* p) : xs({T(p), T(p)}) {}
  constexpr T first() && { return std::move(this.xs[0]); } };
constexpr int stage<T>(int* p, int n) { for (mut int i = 0; i < n; i++) { mut Own<T> w = Own<T>(p); T part = std::move(w).ta(); } return 0; }
constexpr int stageb<T>(int* p, int n) { for (mut int i = 0; i < n; i++) { mut Own<T> w = Own<T>(p); T part = std::move(w).tb(); } return 0; }
constexpr int stage2<T>(int* p) { mut Own<T> w = Own<T>(p); T x = std::move(w).ta(); mut Own<T> v = Own<T>(p); T y = std::move(v).tb(); return 0; }
constexpr int early<T>(int* p, bool out) { mut Own<T> w = Own<T>(p); T part = std::move(w).ta(); if (out) { return 1; } mut Own<T> v = Own<T>(p); T q = std::move(v).tb(); return 0; }
constexpr int elem<T>(int* p, int n) { for (mut int i = 0; i < n; i++) { mut Arr<T> w = Arr<T>(p); T part = std::move(w).first(); } return 0; }
constexpr int loud(int* p, int n) { for (mut int i = 0; i < n; i++) { Ld x = Ld(p); Ld y = Ld(p); } return 0; }
constexpr int loudown(int* p, int n) { for (mut int i = 0; i < n; i++) { mut Own<Ld> w = Own<Ld>(p); } return 0; }
constexpr int loud1(int* p) { Ld x = Ld(p); return 0; }
constexpr int deep<T>(int* p, int d) { mut Own<T> w = Own<T>(p); T part = std::move(w).ta(); if (d > 0) { return deep<T>(p, d - 1); } return 0; }
constexpr int deepl(int* p, int d) { Ld x = Ld(p); mut Own<Ld> w = Own<Ld>(p); if (d > 0) { return deepl(p, d - 1); } return 0; }
constexpr int same<T>(int* p, int n, bool take) { for (mut int i = 0; i < n; i++) { mut Own<T> w = Own<T>(p); if (take) { T part = std::move(w).ta(); } mut Own<T> v = Own<T>(p); if (take) { T q = std::move(v).tb(); } } return 0; }
constexpr int sameelem<T>(int* p, int n, bool take) { for (mut int i = 0; i < n; i++) { mut Arr<T> w = Arr<T>(p); if (take) { T part = std::move(w).first(); } } return 0; }
constexpr int samedeep<T>(int* p, int d, bool take) { mut Own<T> w = Own<T>(p); if (take) { T part = std::move(w).ta(); } if (d > 0) { return samedeep<T>(p, d - 1, take); } return 0; }
constexpr int sameearly<T>(int* p, bool take, bool out) { mut Own<T> w = Own<T>(p); if (take) { T part = std::move(w).ta(); } if (out) { return 1; } mut Own<T> v = Own<T>(p); if (take) { T q = std::move(v).tb(); } return 0; }
constexpr int mix<T>(int* p, int n, bool take) { for (mut int i = 0; i < n; i++) { mut Own<T> w = Own<T>(p); T lone1 = T(p); if (take) { T part = std::move(w).ta(); } T lone2 = T(p); } return 0; }
constexpr int same_pad0<T>(int* p, bool take) { return same<T>(p, 1, take); }
constexpr int same_pad1<T>(int* p, bool take) { mut uint64_t[1] room = {1}; room[0] = uint64_t(same<T>(p, 1, take)); return int(room[0]); }
constexpr int same_pad2<T>(int* p, bool take) { mut uint64_t[2] room = {1, 1}; room[0] = uint64_t(same<T>(p, 1, take)); return int(room[0]); }
constexpr int same_pad3<T>(int* p, bool take) { mut uint64_t[3] room = {1, 1, 1}; room[0] = uint64_t(same<T>(p, 1, take)); return int(room[0]); }
constexpr int same_pad4<T>(int* p, bool take) { mut uint64_t[4] room = {1, 1, 1, 1}; room[0] = uint64_t(same<T>(p, 1, take)); return int(room[0]); }
constexpr int same_pad5<T>(int* p, bool take) { mut uint64_t[5] room = {1, 1, 1, 1, 1}; room[0] = uint64_t(same<T>(p, 1, take)); return int(room[0]); }
constexpr int mix_pad0<T>(int* p, bool take) { return mix<T>(p, 1, take); }
constexpr int mix_pad1<T>(int* p, bool take) { mut uint64_t[1] room = {1}; room[0] = uint64_t(mix<T>(p, 1, take)); return int(room[0]); }
constexpr int mix_pad2<T>(int* p, bool take) { mut uint64_t[2] room = {1, 1}; room[0] = uint64_t(mix<T>(p, 1, take)); return int(room[0]); }
constexpr int mix_pad3<T>(int* p, bool take) { mut uint64_t[3] room = {1, 1, 1}; room[0] = uint64_t(mix<T>(p, 1, take)); return int(room[0]); }
constexpr int mix_pad4<T>(int* p, bool take) { mut uint64_t[4] room = {1, 1, 1, 1}; room[0] = uint64_t(mix<T>(p, 1, take)); return int(room[0]); }
constexpr int mix_pad5<T>(int* p, bool take) { mut uint64_t[5] room = {1, 1, 1, 1, 1}; room[0] = uint64_t(mix<T>(p, 1, take)); return int(room[0]); }
constexpr int elem_pad0<T>(int* p, bool take) { return sameelem<T>(p, 1, take); }
constexpr int elem_pad1<T>(int* p, bool take) { mut uint64_t[1] room = {1}; room[0] = uint64_t(sameelem<T>(p, 1, take)); return int(room[0]); }
constexpr int elem_pad2<T>(int* p, bool take) { mut uint64_t[2] room = {1, 1}; room[0] = uint64_t(sameelem<T>(p, 1, take)); return int(room[0]); }
constexpr int elem_pad3<T>(int* p, bool take) { mut uint64_t[3] room = {1, 1, 1}; room[0] = uint64_t(sameelem<T>(p, 1, take)); return int(room[0]); }
constexpr int elem_pad4<T>(int* p, bool take) { mut uint64_t[4] room = {1, 1, 1, 1}; room[0] = uint64_t(sameelem<T>(p, 1, take)); return int(room[0]); }
constexpr int elem_pad5<T>(int* p, bool take) { mut uint64_t[5] room = {1, 1, 1, 1, 1}; room[0] = uint64_t(sameelem<T>(p, 1, take)); return int(room[0]); }
constexpr int deep_pad0<T>(int* p, bool take) { return samedeep<T>(p, 2, take); }
constexpr int deep_pad1<T>(int* p, bool take) { mut uint64_t[1] room = {1}; room[0] = uint64_t(samedeep<T>(p, 2, take)); return int(room[0]); }
constexpr int deep_pad2<T>(int* p, bool take) { mut uint64_t[2] room = {1, 1}; room[0] = uint64_t(samedeep<T>(p, 2, take)); return int(room[0]); }
constexpr int deep_pad3<T>(int* p, bool take) { mut uint64_t[3] room = {1, 1, 1}; room[0] = uint64_t(samedeep<T>(p, 2, take)); return int(room[0]); }
constexpr int deep_pad4<T>(int* p, bool take) { mut uint64_t[4] room = {1, 1, 1, 1}; room[0] = uint64_t(samedeep<T>(p, 2, take)); return int(room[0]); }
constexpr int deep_pad5<T>(int* p, bool take) { mut uint64_t[5] room = {1, 1, 1, 1, 1}; room[0] = uint64_t(samedeep<T>(p, 2, take)); return int(room[0]); }
class P8 { public: mut int* o = nullptr; constexpr P8(int* p) : o(p) {} };
class L8 { public: mut int* o = nullptr; constexpr L8(int* p) : o(p) {} ~L8() { unsafe { *this.o += 1; } } };
class P24 { public: mut int* o = nullptr; mut int b = 2; mut uint64_t c = 3; constexpr P24(int* p) : o(p) {} };
class L24 { public: mut int* o = nullptr; mut int b = 2; mut uint64_t c = 3; constexpr L24(int* p) : o(p) {} ~L24() { unsafe { *this.o += 1; } } };
class P40 { public: mut int* o = nullptr; mut int b = 2; mut uint64_t c = 3; mut uint64_t d = 4; mut uint64_t e = 5; constexpr P40(int* p) : o(p) {} };
class L40 { public: mut int* o = nullptr; mut int b = 2; mut uint64_t c = 3; mut uint64_t d = 4; mut uint64_t e = 5; constexpr L40(int* p) : o(p) {} ~L40() { unsafe { *this.o += 1; } } };
constexpr int early_pad0<T>(int* p, bool take) { return sameearly<T>(p, take, false); }
constexpr int early_pad1<T>(int* p, bool take) { mut uint64_t[1] room = {1}; room[0] = uint64_t(sameearly<T>(p, take, false)); return int(room[0]); }
constexpr int early_pad2<T>(int* p, bool take) { mut uint64_t[2] room = {1, 1}; room[0] = uint64_t(sameearly<T>(p, take, false)); return int(room[0]); }
constexpr int early_pad3<T>(int* p, bool take) { mut uint64_t[3] room = {1, 1, 1}; room[0] = uint64_t(sameearly<T>(p, take, false)); return int(room[0]); }
constexpr int early_pad4<T>(int* p, bool take) { mut uint64_t[4] room = {1, 1, 1, 1}; room[0] = uint64_t(sameearly<T>(p, take, false)); return int(room[0]); }
constexpr int early_pad5<T>(int* p, bool take) { mut uint64_t[5] room = {1, 1, 1, 1, 1}; room[0] = uint64_t(sameearly<T>(p, take, false)); return int(room[0]); }
constexpr int pad1<T>(int* p, bool take) { mut uint64_t[1] room = {1}; room[0] = uint64_t(same<T>(p, 1, take)); return int(room[0]); }
constexpr int pad2<T>(int* p, bool take) { mut uint64_t[2] room = {1, 1}; room[0] = uint64_t(same<T>(p, 1, take)); return int(room[0]); }
constexpr int pad3<T>(int* p, bool take) { mut uint64_t[3] room = {1, 1, 1}; room[0] = uint64_t(same<T>(p, 1, take)); return int(room[0]); }
'''
def u(n,b,w): c[n]=(P,'mut int g = 0; unsafe { int* p = &g; '+b+' } return g;',w)
for T,extra in (('P',0),('Q',0),('Big',0),('Z',0)):
    u(f'rv_{T}_then_loud',f'int a = stage<{T}>(p, 3); int b = loud(p, 4);',8)
    u(f'rv_{T}_then_own',f'int a = stage<{T}>(p, 3); int b = loudown(p, 4);',8)
    u(f'rvb_{T}_then_loud',f'int a = stageb<{T}>(p, 3); int b = loud(p, 4);',8)
    u(f'two_{T}_then_loud',f'int a = stage2<{T}>(p); int b = loud(p, 4); int d = loudown(p, 3);',14)
    u(f'early_{T}_1',f'int a = early<{T}>(p, true); int b = loud(p, 3); int d = loudown(p, 2);',10)
    u(f'early_{T}_0',f'int a = early<{T}>(p, false); int b = loud(p, 3); int d = loudown(p, 2);',10)
    u(f'deep_{T}',f'int a = deep<{T}>(p, 6); int b = deepl(p, 6);',21)
    u(f'loop_mix_{T}','for (mut int i = 0; i < 6; i++) { if (i %% 2 == 0) { int a = stage<%s>(p, 1); } else { int b = loud(p, 1); int d = loud1(p); } }'%T,9)
    u(f'same_frame_{T}','{ mut Own<%s> w = Own<%s>(p); %s part = std::move(w).ta(); } { Ld x = Ld(p); Ld y = Ld(p); } { mut Own<Ld> v = Own<Ld>(p); }'%(T,T,T),4)
    u(f'branch_{T}','for (mut int i = 0; i < 4; i++) { if (i == 1) { mut Own<%s> w = Own<%s>(p); %s part = std::move(w).ta(); } else { mut Own<Ld> v = Own<Ld>(p); } Ld z = Ld(p); }'%(T,T,T),10)
for T in ('P','Q','Ld'):
    u(f'elem_{T}_then_loud',f'int a = elem<{T}>(p, 3); int z = g; g = 0; int b = loud(p, 4); int d = loudown(p, 2);',12)
u('rv_Ld_itself','int a = stage<Ld>(p, 3);',6)
u('rv_Ld_then_loud','int a = stage<Ld>(p, 3); int b = loud(p, 4);',14)
u('rvb_Ld_then_own','int a = stageb<Ld>(p, 3); int b = loudown(p, 4);',14)
u('two_Ld','int a = stage2<Ld>(p); int b = loud(p, 2);',8)
u('early_Ld_1','int a = early<Ld>(p, true); int b = loud(p, 2);',6)
u('early_Ld_0','int a = early<Ld>(p, false); int b = loud(p, 2);',8)
u('deep_Ld','int a = deep<Ld>(p, 5); int b = deepl(p, 5);',30)
u('elem_Ld_itself','int a = elem<Ld>(p, 3);',6)
u('opt_plain_then_loud','for (mut int i = 0; i < 3; i++) { mut std::optional<P> o = std::optional<P>(P(p)); P v = std::move(o).value(); } int b = loud(p, 4); int d = loudown(p, 2);',12)
u('opt_loud','for (mut int i = 0; i < 3; i++) { mut std::optional<Ld> o = std::optional<Ld>(Ld(p)); Ld v = std::move(o).value(); } int b = loud(p, 4);',11)
u('control_loud','int b = loud(p, 4); int d = loudown(p, 3);',14)
for T in ('P','Q'):
    u(f'same_{T}',f'int a = same<{T}>(p, 2, true); int b = same<Ld>(p, 3, false);',12)
    u(f'same_loop_{T}','for (mut int i = 0; i < 3; i++) { int a = same<%s>(p, 1, true); int b = same<Ld>(p, 1, false); }'%T,12)
    u(f'same_elem_{T}',f'int a = sameelem<{T}>(p, 2, true); int b = sameelem<Ld>(p, 3, false);',6)
    u(f'same_deep_{T}',f'int a = samedeep<{T}>(p, 5, true); int b = samedeep<Ld>(p, 5, false);',12)
    u(f'same_early_{T}_1',f'int a = sameearly<{T}>(p, true, true); int b = sameearly<Ld>(p, false, false);',4)
    u(f'same_early_{T}_0',f'int a = sameearly<{T}>(p, true, false); int b = sameearly<Ld>(p, false, true);',2)
    u(f'same_pad_{T}',f'int a = pad1<{T}>(p, true) + pad2<{T}>(p, true) + pad3<{T}>(p, true); int b = same<Ld>(p, 2, false) + pad1<Ld>(p, false) + pad2<Ld>(p, false) + pad3<Ld>(p, false);',20)
    u(f'same_branch_{T}','for (mut int i = 0; i < 6; i++) { if (i %% 3 == 0) { int a = same<%s>(p, 1, true); } else { int b = same<Ld>(p, 1, false); } }'%T,16)
u('same_Ld_take','int a = same<Ld>(p, 2, true); int b = same<Ld>(p, 3, false);',20)
u('same_Ld_take_after','int b = same<Ld>(p, 3, false); int a = same<Ld>(p, 2, true); int d = same<Ld>(p, 1, false);',24)
u('same_elem_Ld','int a = sameelem<Ld>(p, 2, true); int b = sameelem<Ld>(p, 3, false);',10)
u('same_deep_Ld','int a = samedeep<Ld>(p, 5, true); int b = samedeep<Ld>(p, 5, false);',24)
u('sweep_same_P','int a0 = same_pad0<P>(p, true); int a1 = same_pad1<P>(p, true); int a2 = same_pad2<P>(p, true); int a3 = same_pad3<P>(p, true); int a4 = same_pad4<P>(p, true); int a5 = same_pad5<P>(p, true); int b0 = same_pad0<Ld>(p, false); int b1 = same_pad1<Ld>(p, false); int b2 = same_pad2<Ld>(p, false); int b3 = same_pad3<Ld>(p, false); int b4 = same_pad4<Ld>(p, false); int b5 = same_pad5<Ld>(p, false);',24)
u('sweep_same_Q','int a0 = same_pad0<Q>(p, true); int a1 = same_pad1<Q>(p, true); int a2 = same_pad2<Q>(p, true); int a3 = same_pad3<Q>(p, true); int a4 = same_pad4<Q>(p, true); int a5 = same_pad5<Q>(p, true); int b0 = same_pad0<Ld>(p, false); int b1 = same_pad1<Ld>(p, false); int b2 = same_pad2<Ld>(p, false); int b3 = same_pad3<Ld>(p, false); int b4 = same_pad4<Ld>(p, false); int b5 = same_pad5<Ld>(p, false);',24)
u('sweep_same_Z','int a0 = same_pad0<Z>(p, true); int a1 = same_pad1<Z>(p, true); int a2 = same_pad2<Z>(p, true); int a3 = same_pad3<Z>(p, true); int a4 = same_pad4<Z>(p, true); int a5 = same_pad5<Z>(p, true); int b0 = same_pad0<Ld>(p, false); int b1 = same_pad1<Ld>(p, false); int b2 = same_pad2<Ld>(p, false); int b3 = same_pad3<Ld>(p, false); int b4 = same_pad4<Ld>(p, false); int b5 = same_pad5<Ld>(p, false);',24)
u('sweep_same_Ld','int a0 = same_pad0<Ld>(p, true); int a1 = same_pad1<Ld>(p, true); int a2 = same_pad2<Ld>(p, true); int a3 = same_pad3<Ld>(p, true); int b0 = same_pad0<Ld>(p, false); int b1 = same_pad1<Ld>(p, false); int b2 = same_pad2<Ld>(p, false); int b3 = same_pad3<Ld>(p, false);',32)
u('sweep_same_interleaved','for (mut int i = 0; i < 2; i++) { int a0 = same_pad0<P>(p, true); int b0 = same_pad0<Ld>(p, false); int a1 = same_pad1<P>(p, true); int b1 = same_pad1<Ld>(p, false); int a2 = same_pad2<P>(p, true); int b2 = same_pad2<Ld>(p, false); int a3 = same_pad3<P>(p, true); int b3 = same_pad3<Ld>(p, false); }',32)
u('sweep_mix_P','int a0 = mix_pad0<P>(p, true); int a1 = mix_pad1<P>(p, true); int a2 = mix_pad2<P>(p, true); int a3 = mix_pad3<P>(p, true); int a4 = mix_pad4<P>(p, true); int a5 = mix_pad5<P>(p, true); int b0 = mix_pad0<Ld>(p, false); int b1 = mix_pad1<Ld>(p, false); int b2 = mix_pad2<Ld>(p, false); int b3 = mix_pad3<Ld>(p, false); int b4 = mix_pad4<Ld>(p, false); int b5 = mix_pad5<Ld>(p, false);',24)
u('sweep_mix_Q','int a0 = mix_pad0<Q>(p, true); int a1 = mix_pad1<Q>(p, true); int a2 = mix_pad2<Q>(p, true); int a3 = mix_pad3<Q>(p, true); int a4 = mix_pad4<Q>(p, true); int a5 = mix_pad5<Q>(p, true); int b0 = mix_pad0<Ld>(p, false); int b1 = mix_pad1<Ld>(p, false); int b2 = mix_pad2<Ld>(p, false); int b3 = mix_pad3<Ld>(p, false); int b4 = mix_pad4<Ld>(p, false); int b5 = mix_pad5<Ld>(p, false);',24)
u('sweep_mix_Z','int a0 = mix_pad0<Z>(p, true); int a1 = mix_pad1<Z>(p, true); int a2 = mix_pad2<Z>(p, true); int a3 = mix_pad3<Z>(p, true); int a4 = mix_pad4<Z>(p, true); int a5 = mix_pad5<Z>(p, true); int b0 = mix_pad0<Ld>(p, false); int b1 = mix_pad1<Ld>(p, false); int b2 = mix_pad2<Ld>(p, false); int b3 = mix_pad3<Ld>(p, false); int b4 = mix_pad4<Ld>(p, false); int b5 = mix_pad5<Ld>(p, false);',24)
u('sweep_mix_Ld','int a0 = mix_pad0<Ld>(p, true); int a1 = mix_pad1<Ld>(p, true); int a2 = mix_pad2<Ld>(p, true); int a3 = mix_pad3<Ld>(p, true); int b0 = mix_pad0<Ld>(p, false); int b1 = mix_pad1<Ld>(p, false); int b2 = mix_pad2<Ld>(p, false); int b3 = mix_pad3<Ld>(p, false);',32)
u('sweep_mix_interleaved','for (mut int i = 0; i < 2; i++) { int a0 = mix_pad0<P>(p, true); int b0 = mix_pad0<Ld>(p, false); int a1 = mix_pad1<P>(p, true); int b1 = mix_pad1<Ld>(p, false); int a2 = mix_pad2<P>(p, true); int b2 = mix_pad2<Ld>(p, false); int a3 = mix_pad3<P>(p, true); int b3 = mix_pad3<Ld>(p, false); }',32)
u('sweep_elem_P','int a0 = elem_pad0<P>(p, true); int a1 = elem_pad1<P>(p, true); int a2 = elem_pad2<P>(p, true); int a3 = elem_pad3<P>(p, true); int a4 = elem_pad4<P>(p, true); int a5 = elem_pad5<P>(p, true); int b0 = elem_pad0<Ld>(p, false); int b1 = elem_pad1<Ld>(p, false); int b2 = elem_pad2<Ld>(p, false); int b3 = elem_pad3<Ld>(p, false); int b4 = elem_pad4<Ld>(p, false); int b5 = elem_pad5<Ld>(p, false);',12)
u('sweep_elem_Q','int a0 = elem_pad0<Q>(p, true); int a1 = elem_pad1<Q>(p, true); int a2 = elem_pad2<Q>(p, true); int a3 = elem_pad3<Q>(p, true); int a4 = elem_pad4<Q>(p, true); int a5 = elem_pad5<Q>(p, true); int b0 = elem_pad0<Ld>(p, false); int b1 = elem_pad1<Ld>(p, false); int b2 = elem_pad2<Ld>(p, false); int b3 = elem_pad3<Ld>(p, false); int b4 = elem_pad4<Ld>(p, false); int b5 = elem_pad5<Ld>(p, false);',12)
u('sweep_elem_Z','int a0 = elem_pad0<Z>(p, true); int a1 = elem_pad1<Z>(p, true); int a2 = elem_pad2<Z>(p, true); int a3 = elem_pad3<Z>(p, true); int a4 = elem_pad4<Z>(p, true); int a5 = elem_pad5<Z>(p, true); int b0 = elem_pad0<Ld>(p, false); int b1 = elem_pad1<Ld>(p, false); int b2 = elem_pad2<Ld>(p, false); int b3 = elem_pad3<Ld>(p, false); int b4 = elem_pad4<Ld>(p, false); int b5 = elem_pad5<Ld>(p, false);',12)
u('sweep_elem_Ld','int a0 = elem_pad0<Ld>(p, true); int a1 = elem_pad1<Ld>(p, true); int a2 = elem_pad2<Ld>(p, true); int a3 = elem_pad3<Ld>(p, true); int b0 = elem_pad0<Ld>(p, false); int b1 = elem_pad1<Ld>(p, false); int b2 = elem_pad2<Ld>(p, false); int b3 = elem_pad3<Ld>(p, false);',16)
u('sweep_elem_interleaved','for (mut int i = 0; i < 2; i++) { int a0 = elem_pad0<P>(p, true); int b0 = elem_pad0<Ld>(p, false); int a1 = elem_pad1<P>(p, true); int b1 = elem_pad1<Ld>(p, false); int a2 = elem_pad2<P>(p, true); int b2 = elem_pad2<Ld>(p, false); int a3 = elem_pad3<P>(p, true); int b3 = elem_pad3<Ld>(p, false); }',16)
u('sweep_deep_P','int a0 = deep_pad0<P>(p, true); int a1 = deep_pad1<P>(p, true); int a2 = deep_pad2<P>(p, true); int a3 = deep_pad3<P>(p, true); int a4 = deep_pad4<P>(p, true); int a5 = deep_pad5<P>(p, true); int b0 = deep_pad0<Ld>(p, false); int b1 = deep_pad1<Ld>(p, false); int b2 = deep_pad2<Ld>(p, false); int b3 = deep_pad3<Ld>(p, false); int b4 = deep_pad4<Ld>(p, false); int b5 = deep_pad5<Ld>(p, false);',36)
u('sweep_deep_Q','int a0 = deep_pad0<Q>(p, true); int a1 = deep_pad1<Q>(p, true); int a2 = deep_pad2<Q>(p, true); int a3 = deep_pad3<Q>(p, true); int a4 = deep_pad4<Q>(p, true); int a5 = deep_pad5<Q>(p, true); int b0 = deep_pad0<Ld>(p, false); int b1 = deep_pad1<Ld>(p, false); int b2 = deep_pad2<Ld>(p, false); int b3 = deep_pad3<Ld>(p, false); int b4 = deep_pad4<Ld>(p, false); int b5 = deep_pad5<Ld>(p, false);',36)
u('sweep_deep_Z','int a0 = deep_pad0<Z>(p, true); int a1 = deep_pad1<Z>(p, true); int a2 = deep_pad2<Z>(p, true); int a3 = deep_pad3<Z>(p, true); int a4 = deep_pad4<Z>(p, true); int a5 = deep_pad5<Z>(p, true); int b0 = deep_pad0<Ld>(p, false); int b1 = deep_pad1<Ld>(p, false); int b2 = deep_pad2<Ld>(p, false); int b3 = deep_pad3<Ld>(p, false); int b4 = deep_pad4<Ld>(p, false); int b5 = deep_pad5<Ld>(p, false);',36)
u('sweep_deep_Ld','int a0 = deep_pad0<Ld>(p, true); int a1 = deep_pad1<Ld>(p, true); int a2 = deep_pad2<Ld>(p, true); int a3 = deep_pad3<Ld>(p, true); int b0 = deep_pad0<Ld>(p, false); int b1 = deep_pad1<Ld>(p, false); int b2 = deep_pad2<Ld>(p, false); int b3 = deep_pad3<Ld>(p, false);',48)
u('sweep_deep_interleaved','for (mut int i = 0; i < 2; i++) { int a0 = deep_pad0<P>(p, true); int b0 = deep_pad0<Ld>(p, false); int a1 = deep_pad1<P>(p, true); int b1 = deep_pad1<Ld>(p, false); int a2 = deep_pad2<P>(p, true); int b2 = deep_pad2<Ld>(p, false); int a3 = deep_pad3<P>(p, true); int b3 = deep_pad3<Ld>(p, false); }',48)
u('size8_same','int a0 = same_pad0<P8>(p, true); int a1 = same_pad1<P8>(p, true); int a2 = same_pad2<P8>(p, true); int a3 = same_pad3<P8>(p, true); int a4 = same_pad4<P8>(p, true); int a5 = same_pad5<P8>(p, true); int b0 = same_pad0<L8>(p, false); int b1 = same_pad1<L8>(p, false); int b2 = same_pad2<L8>(p, false); int b3 = same_pad3<L8>(p, false); int b4 = same_pad4<L8>(p, false); int b5 = same_pad5<L8>(p, false);',24)
u('size8_same_loop','for (mut int i = 0; i < 2; i++) { int a0 = same_pad0<P8>(p, true); int b0 = same_pad0<L8>(p, false); int a1 = same_pad1<P8>(p, true); int b1 = same_pad1<L8>(p, false); int a2 = same_pad2<P8>(p, true); int b2 = same_pad2<L8>(p, false); }',24)
u('size8_mix','int a0 = mix_pad0<P8>(p, true); int a1 = mix_pad1<P8>(p, true); int a2 = mix_pad2<P8>(p, true); int a3 = mix_pad3<P8>(p, true); int a4 = mix_pad4<P8>(p, true); int a5 = mix_pad5<P8>(p, true); int b0 = mix_pad0<L8>(p, false); int b1 = mix_pad1<L8>(p, false); int b2 = mix_pad2<L8>(p, false); int b3 = mix_pad3<L8>(p, false); int b4 = mix_pad4<L8>(p, false); int b5 = mix_pad5<L8>(p, false);',24)
u('size8_mix_loop','for (mut int i = 0; i < 2; i++) { int a0 = mix_pad0<P8>(p, true); int b0 = mix_pad0<L8>(p, false); int a1 = mix_pad1<P8>(p, true); int b1 = mix_pad1<L8>(p, false); int a2 = mix_pad2<P8>(p, true); int b2 = mix_pad2<L8>(p, false); }',24)
u('size8_elem','int a0 = elem_pad0<P8>(p, true); int a1 = elem_pad1<P8>(p, true); int a2 = elem_pad2<P8>(p, true); int a3 = elem_pad3<P8>(p, true); int a4 = elem_pad4<P8>(p, true); int a5 = elem_pad5<P8>(p, true); int b0 = elem_pad0<L8>(p, false); int b1 = elem_pad1<L8>(p, false); int b2 = elem_pad2<L8>(p, false); int b3 = elem_pad3<L8>(p, false); int b4 = elem_pad4<L8>(p, false); int b5 = elem_pad5<L8>(p, false);',12)
u('size8_elem_loop','for (mut int i = 0; i < 2; i++) { int a0 = elem_pad0<P8>(p, true); int b0 = elem_pad0<L8>(p, false); int a1 = elem_pad1<P8>(p, true); int b1 = elem_pad1<L8>(p, false); int a2 = elem_pad2<P8>(p, true); int b2 = elem_pad2<L8>(p, false); }',12)
u('size8_early','int a0 = early_pad0<P8>(p, true); int a1 = early_pad1<P8>(p, true); int a2 = early_pad2<P8>(p, true); int a3 = early_pad3<P8>(p, true); int a4 = early_pad4<P8>(p, true); int a5 = early_pad5<P8>(p, true); int b0 = early_pad0<L8>(p, false); int b1 = early_pad1<L8>(p, false); int b2 = early_pad2<L8>(p, false); int b3 = early_pad3<L8>(p, false); int b4 = early_pad4<L8>(p, false); int b5 = early_pad5<L8>(p, false);',24)
u('size8_early_loop','for (mut int i = 0; i < 2; i++) { int a0 = early_pad0<P8>(p, true); int b0 = early_pad0<L8>(p, false); int a1 = early_pad1<P8>(p, true); int b1 = early_pad1<L8>(p, false); int a2 = early_pad2<P8>(p, true); int b2 = early_pad2<L8>(p, false); }',24)
u('size24_same','int a0 = same_pad0<P24>(p, true); int a1 = same_pad1<P24>(p, true); int a2 = same_pad2<P24>(p, true); int a3 = same_pad3<P24>(p, true); int a4 = same_pad4<P24>(p, true); int a5 = same_pad5<P24>(p, true); int b0 = same_pad0<L24>(p, false); int b1 = same_pad1<L24>(p, false); int b2 = same_pad2<L24>(p, false); int b3 = same_pad3<L24>(p, false); int b4 = same_pad4<L24>(p, false); int b5 = same_pad5<L24>(p, false);',24)
u('size24_same_loop','for (mut int i = 0; i < 2; i++) { int a0 = same_pad0<P24>(p, true); int b0 = same_pad0<L24>(p, false); int a1 = same_pad1<P24>(p, true); int b1 = same_pad1<L24>(p, false); int a2 = same_pad2<P24>(p, true); int b2 = same_pad2<L24>(p, false); }',24)
u('size24_mix','int a0 = mix_pad0<P24>(p, true); int a1 = mix_pad1<P24>(p, true); int a2 = mix_pad2<P24>(p, true); int a3 = mix_pad3<P24>(p, true); int a4 = mix_pad4<P24>(p, true); int a5 = mix_pad5<P24>(p, true); int b0 = mix_pad0<L24>(p, false); int b1 = mix_pad1<L24>(p, false); int b2 = mix_pad2<L24>(p, false); int b3 = mix_pad3<L24>(p, false); int b4 = mix_pad4<L24>(p, false); int b5 = mix_pad5<L24>(p, false);',24)
u('size24_mix_loop','for (mut int i = 0; i < 2; i++) { int a0 = mix_pad0<P24>(p, true); int b0 = mix_pad0<L24>(p, false); int a1 = mix_pad1<P24>(p, true); int b1 = mix_pad1<L24>(p, false); int a2 = mix_pad2<P24>(p, true); int b2 = mix_pad2<L24>(p, false); }',24)
u('size24_elem','int a0 = elem_pad0<P24>(p, true); int a1 = elem_pad1<P24>(p, true); int a2 = elem_pad2<P24>(p, true); int a3 = elem_pad3<P24>(p, true); int a4 = elem_pad4<P24>(p, true); int a5 = elem_pad5<P24>(p, true); int b0 = elem_pad0<L24>(p, false); int b1 = elem_pad1<L24>(p, false); int b2 = elem_pad2<L24>(p, false); int b3 = elem_pad3<L24>(p, false); int b4 = elem_pad4<L24>(p, false); int b5 = elem_pad5<L24>(p, false);',12)
u('size24_elem_loop','for (mut int i = 0; i < 2; i++) { int a0 = elem_pad0<P24>(p, true); int b0 = elem_pad0<L24>(p, false); int a1 = elem_pad1<P24>(p, true); int b1 = elem_pad1<L24>(p, false); int a2 = elem_pad2<P24>(p, true); int b2 = elem_pad2<L24>(p, false); }',12)
u('size24_early','int a0 = early_pad0<P24>(p, true); int a1 = early_pad1<P24>(p, true); int a2 = early_pad2<P24>(p, true); int a3 = early_pad3<P24>(p, true); int a4 = early_pad4<P24>(p, true); int a5 = early_pad5<P24>(p, true); int b0 = early_pad0<L24>(p, false); int b1 = early_pad1<L24>(p, false); int b2 = early_pad2<L24>(p, false); int b3 = early_pad3<L24>(p, false); int b4 = early_pad4<L24>(p, false); int b5 = early_pad5<L24>(p, false);',24)
u('size24_early_loop','for (mut int i = 0; i < 2; i++) { int a0 = early_pad0<P24>(p, true); int b0 = early_pad0<L24>(p, false); int a1 = early_pad1<P24>(p, true); int b1 = early_pad1<L24>(p, false); int a2 = early_pad2<P24>(p, true); int b2 = early_pad2<L24>(p, false); }',24)
u('size40_same','int a0 = same_pad0<P40>(p, true); int a1 = same_pad1<P40>(p, true); int a2 = same_pad2<P40>(p, true); int a3 = same_pad3<P40>(p, true); int a4 = same_pad4<P40>(p, true); int a5 = same_pad5<P40>(p, true); int b0 = same_pad0<L40>(p, false); int b1 = same_pad1<L40>(p, false); int b2 = same_pad2<L40>(p, false); int b3 = same_pad3<L40>(p, false); int b4 = same_pad4<L40>(p, false); int b5 = same_pad5<L40>(p, false);',24)
u('size40_same_loop','for (mut int i = 0; i < 2; i++) { int a0 = same_pad0<P40>(p, true); int b0 = same_pad0<L40>(p, false); int a1 = same_pad1<P40>(p, true); int b1 = same_pad1<L40>(p, false); int a2 = same_pad2<P40>(p, true); int b2 = same_pad2<L40>(p, false); }',24)
u('size40_mix','int a0 = mix_pad0<P40>(p, true); int a1 = mix_pad1<P40>(p, true); int a2 = mix_pad2<P40>(p, true); int a3 = mix_pad3<P40>(p, true); int a4 = mix_pad4<P40>(p, true); int a5 = mix_pad5<P40>(p, true); int b0 = mix_pad0<L40>(p, false); int b1 = mix_pad1<L40>(p, false); int b2 = mix_pad2<L40>(p, false); int b3 = mix_pad3<L40>(p, false); int b4 = mix_pad4<L40>(p, false); int b5 = mix_pad5<L40>(p, false);',24)
u('size40_mix_loop','for (mut int i = 0; i < 2; i++) { int a0 = mix_pad0<P40>(p, true); int b0 = mix_pad0<L40>(p, false); int a1 = mix_pad1<P40>(p, true); int b1 = mix_pad1<L40>(p, false); int a2 = mix_pad2<P40>(p, true); int b2 = mix_pad2<L40>(p, false); }',24)
u('size40_elem','int a0 = elem_pad0<P40>(p, true); int a1 = elem_pad1<P40>(p, true); int a2 = elem_pad2<P40>(p, true); int a3 = elem_pad3<P40>(p, true); int a4 = elem_pad4<P40>(p, true); int a5 = elem_pad5<P40>(p, true); int b0 = elem_pad0<L40>(p, false); int b1 = elem_pad1<L40>(p, false); int b2 = elem_pad2<L40>(p, false); int b3 = elem_pad3<L40>(p, false); int b4 = elem_pad4<L40>(p, false); int b5 = elem_pad5<L40>(p, false);',12)
u('size40_elem_loop','for (mut int i = 0; i < 2; i++) { int a0 = elem_pad0<P40>(p, true); int b0 = elem_pad0<L40>(p, false); int a1 = elem_pad1<P40>(p, true); int b1 = elem_pad1<L40>(p, false); int a2 = elem_pad2<P40>(p, true); int b2 = elem_pad2<L40>(p, false); }',12)
u('size40_early','int a0 = early_pad0<P40>(p, true); int a1 = early_pad1<P40>(p, true); int a2 = early_pad2<P40>(p, true); int a3 = early_pad3<P40>(p, true); int a4 = early_pad4<P40>(p, true); int a5 = early_pad5<P40>(p, true); int b0 = early_pad0<L40>(p, false); int b1 = early_pad1<L40>(p, false); int b2 = early_pad2<L40>(p, false); int b3 = early_pad3<L40>(p, false); int b4 = early_pad4<L40>(p, false); int b5 = early_pad5<L40>(p, false);',24)
u('size40_early_loop','for (mut int i = 0; i < 2; i++) { int a0 = early_pad0<P40>(p, true); int b0 = early_pad0<L40>(p, false); int a1 = early_pad1<P40>(p, true); int b1 = early_pad1<L40>(p, false); int a2 = early_pad2<P40>(p, true); int b2 = early_pad2<L40>(p, false); }',24)
u('sweep_early_P','int a0 = early_pad0<P>(p, true); int a1 = early_pad1<P>(p, true); int a2 = early_pad2<P>(p, true); int a3 = early_pad3<P>(p, true); int a4 = early_pad4<P>(p, true); int a5 = early_pad5<P>(p, true); int b0 = early_pad0<Ld>(p, false); int b1 = early_pad1<Ld>(p, false); int b2 = early_pad2<Ld>(p, false); int b3 = early_pad3<Ld>(p, false); int b4 = early_pad4<Ld>(p, false); int b5 = early_pad5<Ld>(p, false);',24)
u('sweep_early_Q','int a0 = early_pad0<Q>(p, true); int a1 = early_pad1<Q>(p, true); int a2 = early_pad2<Q>(p, true); int a3 = early_pad3<Q>(p, true); int a4 = early_pad4<Q>(p, true); int a5 = early_pad5<Q>(p, true); int b0 = early_pad0<Ld>(p, false); int b1 = early_pad1<Ld>(p, false); int b2 = early_pad2<Ld>(p, false); int b3 = early_pad3<Ld>(p, false); int b4 = early_pad4<Ld>(p, false); int b5 = early_pad5<Ld>(p, false);',24)
main(c)
