struct Keep<'a> { kept: &'a i32 }
struct Store<'a> { keep: Keep<'a> }
impl<'a> Store<'a> {
    fn new(first: &'a i32) -> Self { Store { keep: Keep { kept: first } } }
    fn add(&mut self, item: &'a i32) { self.keep = Keep { kept: item }; }
}
fn good() -> i32 { let first = 1; let mut s = Store::new(&first); let other = 2; s.add(&other); *s.keep.kept }
fn main() {
    
    std::process::exit(good() - 2);
}
