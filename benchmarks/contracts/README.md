# RFC 0023 interface measurements

Use an optimized compiler on macOS. The harness builds disposable source
projects, then measures five separate invocations per operation using
`/usr/bin/time -l`. Each run includes process startup. RSS is in bytes.
A directly imported marker module is present in every case. The other
modules each expose one free function. The control uses ordinary declarations.
The annotated variant applies the marker and queries all selected modules.

```sh
python3 benchmarks/contracts/measure.py /path/to/parent/gti
python3 benchmarks/contracts/measure.py build/gti
python3 benchmarks/contracts/measure.py build/gti --contracts
```

At `50cfa9017` the parser accepts class and field metadata. It rejects
a declared attribute before an exported free function. The semantic model
already owns the checked constant for a class or field. Source selection
filters unavailable declarations before checking. The language server has
both early and full semantic hover paths. A contract query needs the resolved
interface, including the attribute's type identity and owning module.

Initial baseline on arm64 macOS, Release with LLVM 23.1.2, dev projects

| Unmarked modules | Median check (ms) | Median peak RSS (bytes) |
| ---: | ---: | ---: |
| 0 | 47.79 | 85835776 |
| 1 | 48.78 | 85819392 |
| 16 | 49.53 | 87277568 |

The zero case has no query because discovery requires an explicit module.
The measurements exercise small synthetic projects. Do not infer large
application performance from these numbers.
