fn f(x: &i32) -> &i32 { let _local = 1; x }
fn main() { let v = 0; let r = f(&v); std::process::exit(*r); }
