#[allow(dead_code)]
enum Cursor<'a> { At(&'a mut i32), Done }
struct Writer<'a> { cursor: Cursor<'a> }
impl Writer<'_> {
    fn write(&mut self, value: i32) {
        match &mut self.cursor { Cursor::At(target) => **target = value, Cursor::Done => {} }
    }
}
fn main() {
    let mut value = 3;
    let mut first = Writer { cursor: Cursor::At(&mut value) };
    first.write(5);
    let mut second = Writer { cursor: Cursor::At(&mut value) };
    second.write(6);
    std::process::exit(value - 6);
}
