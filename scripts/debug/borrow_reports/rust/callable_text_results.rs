use std::cell::Cell;
struct Greeter { greeting: &'static str }
impl Greeter { fn call(&self) -> &'static str { self.greeting } }
fn small(n: i32) -> &'static str { if n < 10 { "small" } else { "large" } }
fn label(unused: &str) -> &'static str { let _copy = unused; "label" }
fn invoke(pick: fn(i32) -> &'static str, n: i32) -> &'static str { pick(n) }
thread_local! { static KEPT: Cell<&'static str> = Cell::new(""); }
fn main() {
    let hello = Greeter { greeting: "hello" };
    let called = || hello.call();
    let greet: &dyn Fn() -> &'static str = &called;
    KEPT.set(greet());
    if KEPT.get() != "hello" { std::process::exit(1); }
    let lit = || -> &'static str { "lit" };
    let viewed: &dyn Fn() -> &'static str = &lit;
    if viewed() != "lit" { std::process::exit(2); }
    KEPT.set(invoke(small, 30));
    let via_lambda: fn(i32) -> &'static str = |n| if n == 0 { "zero" } else { "other" };
    let named: fn(&str) -> &'static str = label;
    std::process::exit(if KEPT.get() == "large" && via_lambda(0) == "zero" && named("x") == "label" { 0 } else { 3 });
}
