"""v80_ptrdiff: difference of two addresses that are not elements of one array (L's finding of 2026-12-22: native returned 0).
Locals, fields of one object, fields of two objects, elements of two arrays, an element and a scalar, the same place twice, and
the valid cases inside one array as controls."""
from vharness import main
c={}
def u(n,b,w=-1,p=''): c[n]=(p,b,w)
K='class K { public: int n = 2; int m = 5; constexpr K() {} };\n'
u('two_locals','int a = 1; int b = 2; unsafe { const int* p = &a; const int* q = &b; return int(q - p) + 7; }',-1)
u('same_local','int a = 1; unsafe { const int* p = &a; const int* q = &a; return int(q - p) + 7; }',7)
u('two_fields','K k = K(); unsafe { const int* p = &k.n; const int* q = &k.m; return int(q - p) + 7; }',-1,K)
u('same_field','K k = K(); unsafe { const int* p = &k.m; const int* q = &k.m; return int(q - p) + 7; }',7,K)
u('two_objects','K a = K(); K b = K(); unsafe { const int* p = &a.n; const int* q = &b.n; return int(q - p) + 7; }',-1,K)
u('two_arrays','int[3] a = {1, 2, 3}; int[3] b = {4, 5, 6}; unsafe { const int* p = &a[1]; const int* q = &b[1]; return int(q - p) + 7; }',-1)
u('elem_scalar','int[3] a = {1, 2, 3}; int s = 4; unsafe { const int* p = &a[1]; const int* q = &s; return int(q - p) + 7; }',-1)
u('one_array','int[3] a = {1, 2, 3}; unsafe { const int* p = &a[0]; const int* q = &a[2]; return int(q - p) + 7; }',9)
u('one_array_neg','int[3] a = {1, 2, 3}; unsafe { const int* p = &a[2]; const int* q = &a[0]; return int(q - p) + 7; }',5)
u('one_array_end','int[3] a = {1, 2, 3}; unsafe { const int* p = &a[0]; const int* q = p + 3; return int(q - p) + 7; }',10)
u('two_params','return df(1, 2);',-1,'constexpr int df(int a, int b) { unsafe { const int* p = &a; const int* q = &b; return int(q - p) + 7; } }\n')
u('two_class_ptrs','K a = K(); K b = K(); unsafe { const K* p = &a; const K* q = &b; return int(q - p) + 7; }',-1,K)
u('same_class_ptr','K a = K(); unsafe { const K* p = &a; const K* q = &a; return int(q - p) + 7; }',7,K)
u('class_arr','K[2] ks = {K(), K()}; unsafe { const K* p = &ks[0]; const K* q = &ks[1]; return int(q - p) + 7; }',8,K)
u('field_in_arr','K[2] ks = {K(), K()}; unsafe { const int* p = &ks[0].n; const int* q = &ks[1].n; return int(q - p) + 7; }',-1,K)
main(c)
