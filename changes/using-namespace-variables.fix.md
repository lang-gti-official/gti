A source-level `using` declaration can name a namespace-scope variable, such as
`using ui::height;` or an imported `constexpr` value, instead of failing with
GTI-S2001. It sees the variables declared before it, as in a block.
