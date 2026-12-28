struct Guard<'a> { value: &'a String }
impl Drop for Guard<'_> { fn drop(&mut self) { println!("{}", self.value); } }
trait Bin { fn flush(&mut self) -> i32; }
struct Sink<'a, 'b> { out: &'b mut Vec<Guard<'a>>, text: &'a String }
impl Bin for Sink<'_, '_> {
    fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.text }); 0 }
}
struct Flushes<'x> { bin: &'x mut dyn Bin }
impl<'x> Flushes<'x> {
    fn new(bin: &'x mut dyn Bin) -> Self { let this = Flushes { bin }; this.bin.flush(); this }
}
fn build(bin: &mut dyn Bin) -> i32 { let _flushes = Flushes::new(bin); 0 }
fn main() {
    let mut names = Vec::new();
    names.push(String::from("a heap allocated element name"));
    let mut out = Vec::new();
    {
        let mut sink = Sink { out: &mut out, text: &names[0] };
        build(&mut sink);
    }
    names.clear();
}
