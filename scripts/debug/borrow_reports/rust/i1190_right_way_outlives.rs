struct Pair<'a, 'b> { first: &'a i32, second: &'b i32 }
fn f<'a, 'b: 'a>(p: &Pair<'a, 'b>) -> &'a i32 { p.second }
fn main() { let o = 1; let q = 0; let p = Pair { first: &o, second: &q }; std::process::exit(*f(&p)); }
