struct Reader<'a> { list: Vec<&'a str> }
impl Drop for Reader<'_> { fn drop(&mut self) { if !self.list.is_empty() { println!("{}", self.list[0]); } } }
fn main() {
    let mut r = Reader { list: vec![] };
    let owner = String::from("text");
    r.list.push(&owner);
}
