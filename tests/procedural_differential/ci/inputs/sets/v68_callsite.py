"""v68: the kept native refusal as a marked list entry (9ce3d5b38). The library's helper is ill-formed, so both engines must
report the same messages whatever surrounds the macro call. usage: v68_callsite.py GTI OUTDIR. Storage always off."""
import os,re,subprocess,sys
from pathlib import Path
GTI,OUT=sys.argv[1],Path(sys.argv[2]); BASE=dict(os.environ,GTI_MACRO_DISABLE_CACHE='1',GTI_MACRO_DISABLE_REPLAY='1',GTI_TRACE_MACRO_UNITS='1'); BASE.pop('GTI_MACRO_CACHE_NAMESPACE',None)
LIB='''export module library;
import std.syntax;
import std.optional;
import std.string_view;
%s
export #macro(proc) std::syntax::expr choose(std::syntax::tokens input) {
  int h = helper();
  if (h == 1) { return std::syntax::parse(std::syntax::slice(input, 1u64, 2u64)); }
  return std::syntax::fail(std::syntax::location(input, 1u64, 2u64), "big");
}
'''
BAD={'value_or':'constexpr int helper() { std::string_view zz = "zz"; std::optional<std::string_view<static>> o{}; return int(o.value_or(zz).size()) - 1; }',
     'gc_opt':'constexpr std::optional<int> G = 3;\nconstexpr int helper() { return G.has_value() ? 1 : 0; }',
     'assign':'constexpr int helper() { mut int o = 0; o = "x"; return 1; }',
     'undeclared':'constexpr int helper() { return nothere + 1; }',
     'other_fn':'constexpr int broken() { mut int o = 0; o = "x"; return 1; }\nconstexpr int helper() { return 1; }',
     'callee':'constexpr int inner() { mut int o = 0; o = "x"; return 1; }\nconstexpr int helper() { return inner(); }'}
M='choose!({7})'
MAIN={'ret':f'int main() {{ return {M}; }}',
 'init':f'int main() {{ int x = {M}; return x; }}',
 'auto':f'int main() {{ auto x = {M}; return x; }}',
 'auto_use':f'int main() {{ auto x = {M}; auto y = x + 1; return y; }}',
 'cond':f'int main() {{ if ({M} > 3) {{ return 1; }} return 0; }}',
 'arg':f'int f(int a) {{ return a; }}\nint main() {{ return f({M}); }}',
 'two':f'int main() {{ int a = {M}; int b = {M}; return a + b; }}',
 'global':f'namespace ns {{ constexpr int G = {M}; }}\nint main() {{ return ns::G; }}',
 'constexpr':f'constexpr int G = {M};\nint main() {{ return G; }}',
 'generic':f'T g<T>(T a) {{ T b = {M}; return a + b; }}\nint main() {{ return g<int>(1); }}',
 'generic_unused':f'T g<T>(T a) {{ T b = {M}; return a + b; }}\nint main() {{ return 0; }}',
 'member':f'class K {{ public: int v = {M}; }};\nint main() {{ K k{{}}; return k.v; }}',
 'default_arg':f'int f(int a = {M}) {{ return a; }}\nint main() {{ return f(); }}',
 'array':f'int main() {{ int[2] a = {{{M}, {M}}}; return a[0]; }}',
 'static_assert':f'static_assert({M} == 7);\nint main() {{ return 0; }}',
 'while':f'int main() {{ mut int i = 0; while (i < {M}) {{ i += 1; }} return i; }}',
 'switch':f'int main() {{ switch ({M}) {{ case 7: return 1; default: return 0; }} }}',
 'ternary':f'int main() {{ return {M} > 1 ? {M} : 0; }}',
 'unused_fn':f'int h() {{ return {M}; }}\nint main() {{ return 0; }}',
 'nested':f'int main() {{ return {M} + {M} * ({M} - 1); }}'}
bad=0
ONLY=set(sys.argv[3:])
for bn,b in BAD.items():
    if ONLY and bn not in ONLY: continue
    for mn,m in MAIN.items():
        d=OUT/f'{bn}.{mn}'; d.mkdir(parents=True,exist_ok=True)
        (d/'library.gti').write_text(LIB%b); (d/'main.gti').write_text('import "library.gti";\n'+m+'\n')
        r={}
        for e in ('interpreter','aot'):
            p=subprocess.run([GTI,'main.gti','-o',e+'.out'],cwd=d,env=dict(BASE,GTI_MACRO_ENGINE=e),capture_output=True,text=True,timeout=300)
            (d/f'{e}.err').write_text(p.stderr)
            r[e]=(p.returncode,[re.sub(r'\(\d+\.\d+s\)','',l) for l in p.stderr.splitlines() if not l.startswith('macro-')]); r[e+'x']=[l for l in p.stderr.splitlines() if l.startswith('macro-execution') or l.startswith('macro-native-failure')]
        same=r['interpreter']==r['aot']; bad+=not same
        if any('error[GTI-P' in l for e in ('interpreter','aot') for l in r[e][1]): bad+=1; print('NOPARSE',f'{bn}.{mn}')
        forced=any('Forced AOT' in l for l in r['aot'][1])
        print('SAME' if same else 'DIFF',f'{bn}.{mn}','rc',r['interpreter'][0],r['aot'][0],'lines',len(r['interpreter'][1]),len(r['aot'][1]),'REFUSAL-SHOWN' if forced else '',[re.sub(r'macro-execution engine=','',x)[:60] for x in r['interpreterx']+r['aotx']],flush=True)
print('differences',bad)
# 2026-12-21 corrected: places array, global, member, requires did not parse; a place must reach the call (no GTI-P error).
