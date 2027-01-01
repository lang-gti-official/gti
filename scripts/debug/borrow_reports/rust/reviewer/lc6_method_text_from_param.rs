#![allow(unused)]
struct Book { title: String }
impl Book {
  fn pick(&self, other: &String) -> &str { other.as_str() }
  fn rename(&mut self) { self.title.push('x'); }
}
fn main() { let mut b = Book { title: String::from("ab") }; let s = String::from("cd"); let v = b.pick(&s); std::process::exit(v.len() as i32 - 2); }
