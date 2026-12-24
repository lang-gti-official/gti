"""v67_dflt2: T() of a type parameter for arrays, classes in arrays, nesting and charges (TASK P6-G5)."""
from vharness import main
c={}
Z='constexpr T zero<T>() requires std::default_initializable<T> { return T(); }\n'
K='class K { public: mut int n = 2; mut int m = 5; constexpr K() {} };\n'
def u(n,b,w=-1,p=''): c[n]=(Z+p,b,w)
u('arr_int','int[3] a = zero<int[3]>(); return a[0] + a[2] + 1;',1)
u('arr_big','int[200] a = zero<int[200]>(); mut int s = 0; for (mut int i = 0; i < 200; i++) { s += a[i]; } return s + 1;',1)
u('arr_2d','int[2][3] a = zero<int[2][3]>(); return a[1][2] + 1;',1)
u('arr_bool','bool[4] a = zero<bool[4]>(); return a[3] ? 1 : 2;',2)
u('arr_sv','std::string_view<static>[2] a = zero<std::string_view<static>[2]>(); return int(a[1].size()) + 1;',1)
u('arr_ptr','unsafe { const int*[2] a = zero<const int*[2]>(); return a[1] == nullptr ? 1 : 2; }',1)
u('arr_class','K[2] a = zero<K[2]>(); return a[1].m;',5,K)
u('arr_class_2d','K[2][2] a = zero<K[2][2]>(); return a[1][1].n;',2,K)
u('arr_string','std::string[2] a = zero<std::string[2]>(); return int(a[1].size()) + 1;',1)
u('arr_opt','std::optional<int>[2] a = zero<std::optional<int>[2]>(); return a[1].has_value() ? 1 : 2;',2)
u('arr_idx_oob','int[3] a = zero<int[3]>(); mut int j = 3; return a[j];')
u('many','mut int s = 0; for (mut int i = 0; i < 50; i++) { s += zero<int>() + int(zero<uint8_t>()); } return s + 1;',1)
u('in_class','W<int> w = W<int>(); return w.v + w.a[1] + 1;',1,'class W<T> { public: mut T v; mut T[2] a; constexpr W() requires std::default_initializable<T> : v(T()), a({T(), T()}) {} };\n')
u('three_deep','return a3<int>() + 1;',1,'constexpr T a1<T>() requires std::default_initializable<T> { return T(); }\nconstexpr T a2<T>() requires std::default_initializable<T> { T x = a1<T>(); return x; }\nconstexpr T a3<T>() requires std::default_initializable<T> { return a2<T>(); }\n')
u('pack','return first<int, bool>() + 1;',1,'constexpr A first<A, B>() requires std::default_initializable<A> && std::default_initializable<B> { B b = B(); A a = A(); return b ? a : a; }\n')
u('penum_type','PE e = zero<PE>(); return 1;',-1,'enum class PE { A(int a), B };\n')
u('mut_after','mut int[3] a = zero<int[3]>(); a[1] = 7; return a[1] + a[0];',7)
main(c)
