struct View<'a> { value: &'a i32 }
fn f<'a, 'b>(v: &'b View<'a>, y: &'b i32) -> &'a i32 { y }
fn main() { let x = 0; let v = View { value: &x }; std::process::exit(*f(&v, &x)); }
