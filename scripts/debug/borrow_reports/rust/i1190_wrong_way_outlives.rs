struct Pair<'a, 'b> { first: &'a i32, second: &'b i32 }
fn f<'a: 'b, 'b>(p: &Pair<'a, 'b>) -> &'a i32 { p.second }
fn main() { let o = 1; let q = 0; std::process::exit(*f(&Pair { first: &o, second: &q })); }
