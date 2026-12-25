fn f<'a, 'b>(x: &'a i32, _y: &'b i32) -> &'a i32 { x }
fn main() { let v = 0; let w = 1; let r = f(&v, &w); std::process::exit(*r); }
