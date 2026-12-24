"""v71_reuse: candidate D-1 (2026-12-21): objects without a registration token (temporaries, rvalue receivers) keyed by frame depth and
address. Two temporaries one after the other in one frame, the first partly moved or ended, then the second used. Hand values where the
language gives one; -1 where only the engines are compared (a read through a pointer to an ended temporary)."""
from vharness import main
c={}
P='''class P { public: mut int* o = nullptr; mut int b = 2; constexpr P(int* p) : o(p) {} };
class Ld { public: mut int* o = nullptr; mut int b = 2; constexpr Ld(int* p) : o(p) {} ~Ld() { unsafe { *this.o += 1; } } };
class OwnP { public: mut P a; mut P b; constexpr OwnP(int* p) : a(P(p)), b(P(p)) {}
  constexpr P ta() && { return std::move(this.a); }
  constexpr int geta() { return this.a.b; }
  constexpr int getb() { return this.b.b; }
  constexpr int seta(int v) mut { this.a.b = v; return this.a.b; }
  constexpr int* addr() mut { unsafe { return &this.a.b; } } };
constexpr int twiceP(int* p) { P x = OwnP(p).ta(); int r = OwnP(p).geta(); return r + x.b; }
constexpr int loopedP(int* p, int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { P x = OwnP(p).ta(); s += OwnP(p).geta() + OwnP(p).getb(); } return s; }
constexpr int writtenP(int* p) { P x = OwnP(p).ta(); int r = OwnP(p).seta(5); return r + OwnP(p).geta(); }
constexpr int endedP(int* p) { unsafe { int* q = OwnP(p).addr(); int r = OwnP(p).geta(); return r + *q; } }
constexpr int endedwP(int* p) { unsafe { int* q = OwnP(p).addr(); int r = OwnP(p).seta(7); *q = 3; return r + OwnP(p).geta(); } }
class OwnLd { public: mut Ld a; mut Ld b; constexpr OwnLd(int* p) : a(Ld(p)), b(Ld(p)) {}
  constexpr Ld ta() && { return std::move(this.a); }
  constexpr int geta() { return this.a.b; }
  constexpr int getb() { return this.b.b; }
  constexpr int seta(int v) mut { this.a.b = v; return this.a.b; }
  constexpr int* addr() mut { unsafe { return &this.a.b; } } };
constexpr int twiceLd(int* p) { Ld x = OwnLd(p).ta(); int r = OwnLd(p).geta(); return r + x.b; }
constexpr int loopedLd(int* p, int n) { mut int s = 0; for (mut int i = 0; i < n; i++) { Ld x = OwnLd(p).ta(); s += OwnLd(p).geta() + OwnLd(p).getb(); } return s; }
constexpr int writtenLd(int* p) { Ld x = OwnLd(p).ta(); int r = OwnLd(p).seta(5); return r + OwnLd(p).geta(); }
constexpr int endedLd(int* p) { unsafe { int* q = OwnLd(p).addr(); int r = OwnLd(p).geta(); return r + *q; } }
constexpr int endedwLd(int* p) { unsafe { int* q = OwnLd(p).addr(); int r = OwnLd(p).seta(7); *q = 3; return r + OwnLd(p).geta(); } }
constexpr int mixed(int* p) { P x = OwnP(p).ta(); int r = OwnLd(p).geta(); Ld y = OwnLd(p).ta(); return r + OwnP(p).geta() + y.b; }
'''
def u(n,b,w): c[n]=(P,'mut int g = 0; mut int r = 0; unsafe { int* p = &g; '+b+' } return r + g;',w)
u('twice_P','r = twiceP(p);',4)
u('twice_Ld','r = twiceLd(p);',4+4)
u('looped_P','r = loopedP(p, 3);',12)
u('looped_Ld','r = loopedLd(p, 3);',12+18)
u('written_P','r = writtenP(p);',7)
u('written_Ld','r = writtenLd(p);',7+6)
u('mixed','r = mixed(p);',6+4)
u('ended_P','r = endedP(p);',-1)
u('ended_Ld','r = endedLd(p);',-1)
u('endedw_P','r = endedwP(p);',-1)
u('endedw_Ld','r = endedwLd(p);',-1)
main(c)
