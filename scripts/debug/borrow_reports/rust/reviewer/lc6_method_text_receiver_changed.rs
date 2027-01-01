#![allow(unused)]
struct Book { title: String }
impl Book {
  fn name(&self, _hint: &str) -> &str { self.title.as_str() }
  fn rename(&mut self) { self.title.push('x'); }
}
fn main() { let mut b = Book { title: String::from("ab") }; let s = String::from("cd"); let v = b.name(&s); b.rename(); std::process::exit(v.len() as i32 - 2); }
