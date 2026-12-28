#[allow(dead_code)]
enum Cursor<'a> { At(&'a mut i32), Done }
struct Writer<'a> { cursor: Cursor<'a> }
impl Writer<'_> {
    fn write(&mut self, value: i32) {
        match &mut self.cursor { Cursor::At(target) => **target = value, Cursor::Done => {} }
    }
}
fn make(value: &mut i32) -> Cursor<'_> { Cursor::At(value) }
fn main() {
    let mut value = 3;
    let mut writer = Writer { cursor: make(&mut value) };
    writer.write(5);
    let seen = value;
    std::process::exit(seen - 5);
}
