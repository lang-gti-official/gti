Fix a compiler error when a field reached through `operator->` supplies a condition or an implicit conversion, such as `if (owner->flag)`.
