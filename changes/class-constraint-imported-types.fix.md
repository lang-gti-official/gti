Inline concept constraints on class and payload-enum generic parameters
(`class Holder<Shaper T>`) now accept concepts whose requirements name a type
alias, such as `std::string_view`, or a class declared later. Previously the
concept was rejected with a spurious `GTI-S2049` or `Unknown type`, followed by
`GTI-S2000`/`GTI-S2029` on every use of the parameter.
