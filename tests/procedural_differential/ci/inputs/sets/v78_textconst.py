"""v78_textconst: constants that hold TEXT inside a class, an array, an optional or a nested class (P6-ELF-DYNTAG).
On Linux such a constant makes the macro library need relative relocations, which the image check refused before 9f792d364.
No constant here holds an address in the language's sense, so G4 does not apply. Every row must match on both machines."""
from vharness import main
c={}
def u(n,b,w=-1,p=''): c[n]=(p,b,w)
NM='class Nm { public: std::string_view s; int k = 2; constexpr Nm() : s("hello") {} constexpr Nm(std::string_view a, int b) : s(a), k(b) {} };\n'
u('plain_text','return int(name.size());',5,'constexpr std::string_view name = "hello";\n')
u('class_text','return int(NG.s.size()) + NG.k;',7,NM+'constexpr Nm NG = Nm();\n')
u('class_text_copy','Nm x = NG; return int(x.s.size()) + x.k + (x.s == "hello" ? 1 : 0);',8,NM+'constexpr Nm NG = Nm();\n')
u('class_text_arr','return int(NS[0].s.size()) + int(NS[1].s.size()) + NS[1].k;',12,NM+'constexpr Nm[2] NS = {Nm("ab", 1), Nm("cdefg", 5)};\n')
u('text_arr','return int(TS[0].size()) + int(TS[2].size());',6,'constexpr std::string_view[3] TS = {"a", "bc", "defgh"};\n')
u('text_arr_cmp','return (TS[1] == "bc" ? 1 : 0) + (TS[0] == TS[2] ? 2 : 0);',3,'constexpr std::string_view[3] TS = {"a", "bc", "a"};\n')
u('text_opt','return OT.has_value() ? int((*OT).size()) : 0;',3,'constexpr std::optional<std::string_view> OT = std::optional<std::string_view>("xyz");\n')
u('nested_text','return int(OU.inner.s.size()) + OU.inner.k + OU.z;',16,NM+'class Ou { public: Nm inner; int z = 9; constexpr Ou() : inner(Nm("hello", 2)) {} };\nconstexpr Ou OU = Ou();\n')
u('enum_text','switch (EG) { case En::A(t): return int(t.size()); case En::Z: return 0; }',4,'enum class En { A(std::string_view t), Z };\nconstexpr En EG = En::A("four");\n')
u('many_text','mut int s = 0; for (mut int i = 0; i < 20; i = i + 1) { s = s + int(NS[i % 2].s.size()); } return s % 60;',10,NM+'constexpr Nm[2] NS = {Nm("ab", 1), Nm("cdefg", 5)};\n')
main(c)
