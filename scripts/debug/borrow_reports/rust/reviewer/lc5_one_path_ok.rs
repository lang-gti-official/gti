struct Text { text: String }
impl Text {
    fn get(&mut self, k: bool) -> &str {
        if k {
            let hit = self.text.as_str();
            if hit.len() > 0 { return hit; }
        }
        self.text.push_str("x");
        &self.text
    }
}
fn main() { let mut t = Text { text: String::from("ab") }; std::process::exit(if t.get(true).len() == 2 { 0 } else { 1 }); }
