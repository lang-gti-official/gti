use std::cell::Cell;
struct Greeter { greeting: &'static str }
impl Greeter { fn call(&self) -> &'static str { self.greeting } }
fn small(n: i32) -> &'static str { if n < 10 { "small" } else { "large" } }
fn invoke(pick: fn(i32) -> &'static str, n: i32) -> &'static str { pick(n) }
thread_local! { static KEPT: Cell<&'static str> = Cell::new(""); }
fn main() {
    let hello = Greeter { greeting: "hello" };
    let called = || hello.call();
    let greet: &dyn Fn() -> &'static str = &called;
    KEPT.set(greet());
    println!("{}", KEPT.get());
    let lit = || -> &'static str { "lit" };
    let viewed: &dyn Fn() -> &'static str = &lit;
    println!("{}", viewed());
    KEPT.set(invoke(small, 30));
    println!("{}", KEPT.get());
    let via_lambda: fn(i32) -> &'static str = |n| if n == 0 { "zero" } else { "other" };
    println!("{}", via_lambda(1));
    std::process::exit(if KEPT.get() == "large" { 0 } else { 1 });
}
