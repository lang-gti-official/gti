#![allow(unused)]
struct Book { title: String }
impl Book {
  fn pick<'a>(&self, other: &'a String) -> &'a str { other.as_str() }
  fn rename(&mut self) { self.title.push('x'); }
}
fn main() { let mut b = Book { title: String::from("ab") }; let s = String::from("cd"); let v = b.pick(&s); b.rename(); std::process::exit(v.len() as i32 - 2); }
