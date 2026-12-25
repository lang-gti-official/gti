struct Reader<'a> { list: Vec<&'a str> }
impl Drop for Reader<'_> { fn drop(&mut self) { if !self.list.is_empty() { println!("{}", self.list[0]); } } }
fn main() {
    let owner = String::from("text");
    let mut r = Reader { list: vec![] };
    r.list.push(&owner);
}
