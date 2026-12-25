trait Sink { fn add(&mut self, text: &str); }
struct Recorder<'a> { lines: Vec<&'a str> }
impl<'a> Sink for Recorder<'a> { fn add(&mut self, text: &str) { self.lines.push(text); } }
fn write(sink: &mut dyn Sink) {
    let text = String::from("text");
    sink.add(&text);
}
fn main() {
    let mut recorder = Recorder { lines: vec![] };
    write(&mut recorder);
    std::process::exit(if recorder.lines[0] == "text" { 0 } else { 1 });
}
