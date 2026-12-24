"""v62f_refuse: static-refusal audit, part f: "ambiguous stored reference" (one generic field that is a reference in one instance and
a value in another) and neighbours."""
from vharness import main
c={}
def u(n,b,w=-1,p=''): c[n]=(p,b,w)
B='class Box<T> { public: T v; constexpr Box(T a) : v(a) {} };\n'
u('box_ref_and_val','mut int x = 3; Box<int&> r = Box<int&>(x); Box<int> q = Box<int>(4); return r.v + q.v;',7,B)
u('box_ref_only','mut int x = 3; Box<int&> r = Box<int&>(x); return r.v;',3,B)
u('box_mutref_and_val','mut int x = 3; Box<mut int&> r = Box<mut int&>(x); r.v = 5; Box<int> q = Box<int>(4); return x + q.v;',9,B)
u('box_val_only','Box<int> q = Box<int>(4); return q.v;',4,B)
u('box_deduced','mut int x = 3; int& y = x; auto r = Box(y); auto q = Box(4); return r.v + q.v;',7,B)
u('fn_ref_arg','mut int x = 3; return same<int&>(x) + same<int>(4);',7,'constexpr T same<T>(T a) { return a; }\n')
u('pair_ref_val','mut int x = 3; Two<int&, int> t = Two<int&, int>(x, 4); Two<int, int&> s = Two<int, int&>(5, x); return t.a + t.b + s.a + s.b;',15,'class Two<A, B> { public: A a; B b; constexpr Two(A x, B y) : a(x), b(y) {} };\n')
u('opt_ref','mut int x = 3; std::optional<int&> o = x; return o.has_value() ? 1 : 0;',1)
u('wrap_ref_field_generic','mut int x = 3; W<int> w = W<int>(x); W<char> v = W<char>(x); return w.r + v.r;',6,'class W<T> { public: int& r; constexpr W(int& a) : r(a) {} };\n')
u('holder_two_instances','mut int x = 3; mut std::string s = std::string("ab"); H<int> a = H<int>(x); H<std::string> b = H<std::string>(s); return a.r + int(b.r.size());',5,'class H<T> { public: T& r; constexpr H(T& a) : r(a) {} };\n')
main(c)
