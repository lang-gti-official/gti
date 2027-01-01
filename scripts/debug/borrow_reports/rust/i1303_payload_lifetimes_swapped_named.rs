struct Pair<'a, 'b> { first: &'a i32, second: &'b i32 }
enum Choice<'a, 'b> { Some(Pair<'a, 'b>) }
fn make<'a, 'b>(x: &'a i32, y: &'b i32) -> Pair<'a, 'b> { Pair { first: x, second: y } }
fn wrap<'a, 'b>(x: &'a i32, y: &'b i32) -> Choice<'a, 'b> { let pair = make(y, x); Choice::Some(pair) }
fn main() { let x = 0; let y = 0; let _value = wrap(&x, &y); std::process::exit(0); }
