struct Note { body: String }
impl Note {
    fn text(&mut self) -> &str { &self.body }
    fn change(&mut self) { self.body = String::from("a new text"); }
}
fn texts(note: &mut Note) -> Vec<&str> { let mut result = vec![]; result.push(note.text()); result }
fn main() {
    let mut note = Note { body: String::from("text") };
    let list = texts(&mut note);
    note.change();
    std::process::exit(if list[0] == "text" { 0 } else { 1 });
}
