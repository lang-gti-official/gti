trait Sink { fn add(&mut self, text: &str); }
struct Recorder { lines: Vec<String> }
impl Sink for Recorder { fn add(&mut self, text: &str) { self.lines.push(text.to_string()); } }
fn write(sink: &mut dyn Sink) {
    let text = String::from("text");
    sink.add(&text);
}
fn main() {
    let mut recorder = Recorder { lines: vec![] };
    write(&mut recorder);
    std::process::exit(if recorder.lines[0] == "text" { 0 } else { 1 });
}
