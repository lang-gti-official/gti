"""v72_recvroot: candidate D-1, second attempt (2026-12-21). By reading, a REFERENCE to an array element through a method's receiver
registers a token-less receiver root (recordShape -> Storage::Local with rootReceiver) in a body with no address-of, so the body's
return runs no Leave. Two receivers of different size and type at the same address, one call after the other, same depth."""
from vharness import main
c={}
P='''class S2 { public: mut int[2] xs; constexpr S2() : xs({1, 2}) {}
  constexpr int at(int i) { int& r = this.xs[i]; return r; }
  constexpr int put(int i, int v) mut { mut int& r = this.xs[i]; r = v; return this.xs[i]; } };
class S8 { public: mut int[8] xs; constexpr S8() : xs({1, 2, 3, 4, 5, 6, 7, 8}) {}
  constexpr int at(int i) { int& r = this.xs[i]; return r; }
  constexpr int put(int i, int v) mut { mut int& r = this.xs[i]; r = v; return this.xs[i]; } };
class W { public: mut uint64_t[4] xs; constexpr W() : xs({10u64, 20u64, 30u64, 40u64}) {}
  constexpr int at(int i) { uint64_t& r = this.xs[i]; return int(r); } };
constexpr int small() { return S2().at(1); }
constexpr int big(int i) { return S8().at(i); }
constexpr int wide(int i) { return W().at(i); }
'''
def u(n,b,w): c[n]=(P,b,w)
u('small_then_big','int a = small(); int b = big(7); return a + b;',10)
u('big_then_small','int b = big(7); int a = small(); return a + b;',10)
u('small_then_wide','int a = small(); int b = wide(3); return a + b;',42)
u('wide_then_big','int b = wide(3); int a = big(6); return (a + b) % 64;',47)
u('same_frame_temps','int a = S2().at(1); int b = S8().at(7); int d = W().at(2); return a + b + d;',40)
u('same_frame_loop','mut int s = 0; for (mut int i = 0; i < 4; i++) { s += S2().at(i % 2); s += S8().at(i + 4); } return s;',32)
u('locals_seq','mut int s = 0; { S2 x = S2(); s += x.at(1); } { S8 y = S8(); s += y.at(7); } { W z = W(); s += z.at(1); } return s;',30)
u('put_small_then_big','mut int s = 0; { mut S2 x = S2(); s += x.put(1, 5); } { mut S8 y = S8(); s += y.put(7, 9); s += y.at(7); } return s;',23)
u('put_loop','mut int s = 0; for (mut int i = 0; i < 3; i++) { mut S2 x = S2(); s += x.put(i % 2, i); mut S8 y = S8(); s += y.put(i + 5, i); } return s;',6)
u('oob_after_small','int a = small(); return a + big(8);',-1)
u('oob_after_big','int b = big(7); mut S2 x = S2(); return b + x.at(2);',-1)
main(c)
