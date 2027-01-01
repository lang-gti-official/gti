struct View<'a> { value: &'a i32 }
fn f<'a, 'b>(v: &'b View<'a>) -> &'b i32 { v.value }
fn main() { let x = 0; let v = View { value: &x }; std::process::exit(*f(&v)); }
