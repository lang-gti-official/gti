The borrow checker now knows what a call of a lambda returns when the lambda
writes nothing outside itself and only reads captures it holds by value: at
most what the closure and the call's arguments hold. Reading such a result
after an unrelated owner changes is proven safe, and a result that holds a
view of an owner stays borrowed from that owner, including through copied and
nested closures.
