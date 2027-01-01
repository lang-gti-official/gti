struct Keep<'a> { text: &'a str }
impl<'a> Keep<'a> { fn get(&self) -> &'a str { self.text } }
fn size(text: &&str) -> i32 { text.len() as i32 }
fn main() {
    let mut v: Vec<Keep> = Vec::new();
    v.push(Keep { text: "abc" });
    std::process::exit(size(&v[0].get()) - 3);
}
