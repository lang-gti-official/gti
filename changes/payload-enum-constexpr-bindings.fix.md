A `constexpr` binding or `static_assert` can construct a payload enum directly, as in
`constexpr Item item = Item::Plain(1);`, `static_assert(Item::Plain(1) == Item::Plain(1));`
or a payload case passed to a `constexpr` constructor. These were rejected with
GTI-S2057 ("not supported by the bounded constexpr evaluator", or "Payload
enumerators are outside the bounded constexpr subset" for a case without
fields), although the same value returned from a `constexpr` function was
accepted.
