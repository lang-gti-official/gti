The borrow checker with lifetimes of RFC 0021 now decides every build. It accepts more valid programs than the earlier rules and finds uses of a freed or changed value that they missed. It also refuses what it cannot prove.

**What to change:** some programs that built before need a named lifetime or a copy. The error names the place and the lifetime. `GTI_NATIVE_BORROW_CHECK=0` selects the earlier rules while you change a program.
