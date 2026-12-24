"""v75_destrarr: review of 239175c19 (G6 fix), 2026-12-22. The search for the array an index selects from now also accepts the
binding's own unnamed place for a destructured name. If the name is itself an array (a row of a 2-d array, an array member of a
class) the binding's place has another type or another length. Indexing, addresses and out-of-range indexes through such names."""
from vharness import main
c={}
P='''class Ca { public: mut int[3] a; mut int[5] b; mut int k; constexpr Ca(int x) : a({x, x + 1, x + 2}), b({x, x, x, x, x + 4}), k(x) {} };
class Cn { public: mut int k; mut int[4] a; constexpr Cn(int x) : k(x), a({x, x + 1, x + 2, x + 3}) {} };
constexpr int row_idx(int i) { int[2][3] m = {{1, 2, 3}, {4, 5, 6}}; auto [x, y] = m; return x[i] + y[i]; }
constexpr int row_addr(int i) { int[2][3] m = {{1, 2, 3}, {4, 5, 6}}; auto [x, y] = m; unsafe { const int* p = &x[i]; const int* q = &y[i]; return *p + *q; } }
constexpr int row_ref(int i) { int[2][3] m = {{1, 2, 3}, {4, 5, 6}}; auto [x, y] = m; int& p = x[i]; int& q = y[i]; return p + q; }
constexpr int row3_addr(int i) { int[3][2] m = {{1, 2}, {3, 4}, {5, 6}}; auto [x, y, z] = m; unsafe { const int* p = &x[i]; const int* q = &z[i]; return *p + *q; } }
constexpr int mem_idx(int i) { auto [a, b, k] = Ca(1); return a[i] + b[i] + k; }
constexpr int mem_addr(int i) { auto [a, b, k] = Ca(1); unsafe { const int* p = &a[i]; const int* q = &b[i]; return *p + *q + k; } }
constexpr int mem_ref(int i) { auto [a, b, k] = Ca(1); int& p = a[i]; int& q = b[i]; return p + q + k; }
constexpr int memb_addr(int i) { auto [a, b, k] = Ca(1); unsafe { const int* q = &b[i]; return *q + k; } }
constexpr int memn_addr(int i) { auto [k, a] = Cn(2); unsafe { const int* q = &a[i]; return *q + k; } }
constexpr int arr_addr(int i) { int[4] v = {1, 2, 3, 4}; auto [a, b, d, e] = v; unsafe { const int* p = &b; const int* q = &e; return *p + *q + i; } }
constexpr int arr_step(int i) { int[4] v = {1, 2, 3, 4}; auto [a, b, d, e] = v; unsafe { const int* p = &b; return *(p + i); } }
constexpr int plain_step(int i) { int[4] v = {1, 2, 3, 4}; unsafe { const int* p = &v[1]; return *(p + i); } }
constexpr int plain_ref(int i) { int[2][3] m = {{1, 2, 3}, {4, 5, 6}}; int& p = m[0][i]; return p; }
constexpr int loop_rows(int n) { mut int s = 0; mut const int* k = nullptr; for (mut int i = 0; i < n; i++) { int[2][3] m = {{i, 2, 3}, {4, 5, 6}}; auto [x, y] = m; unsafe { if (i == 0) { k = &y[2]; } s += *k + x[0]; } } return s; }
'''
def u(n,b,w): c[n]=(P,'mut int g = 0; mut int r = 0; unsafe { int* p = &g; '+b+' } return r + g;',w)
for i,w in ((0,5),(2,9),(3,-1)): u(f'row_idx_{i}',f'r = row_idx({i});',w); u(f'row_addr_{i}',f'r = row_addr({i});',w); u(f'row_ref_{i}',f'r = row_ref({i});',w)
for i,w in ((0,6),(1,8),(2,-1)): u(f'row3_addr_{i}',f'r = row3_addr({i});',w)
for i,w in ((0,3),(2,5),(3,-1),(4,-1)): u(f'mem_idx_{i}',f'r = mem_idx({i});',w); u(f'mem_addr_{i}',f'r = mem_addr({i});',w); u(f'mem_ref_{i}',f'r = mem_ref({i});',w)
for i,w in ((0,2),(3,2),(4,6),(5,-1)): u(f'memb_addr_{i}',f'r = memb_addr({i});',w)
for i,w in ((0,4),(3,7),(4,-1)): u(f'memn_addr_{i}',f'r = memn_addr({i});',w)
u('arr_addr','r = arr_addr(1);',7)
for i,w in ((0,2),(2,4),(3,-1)): u(f'arr_step_{i}',f'r = arr_step({i});',w)
for i,w in ((0,2),(2,4),(3,-1)): u(f'plain_step_{i}',f'r = plain_step({i});',w)
for i,w in ((2,3),(3,-1)): u(f'plain_ref_{i}',f'r = plain_ref({i});',w)
u('loop_rows_once','r = loop_rows(1);',6)
u('loop_rows','r = loop_rows(3);',-1)
main(c)
