struct Guard<'a> { value: &'a String }
impl Drop for Guard<'_> { fn drop(&mut self) { println!("{}", self.value); } }
trait Bin { fn flush(&mut self) -> i32; }
struct Sink<'a, 'b> { out: &'b mut Vec<Guard<'a>>, text: &'a String }
impl Bin for Sink<'_, '_> {
    fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.text }); 0 }
}
struct Again { kept: i32 }
impl Again {
    fn new(bin: &mut dyn Bin, depth: i32) -> Self {
        if depth == 0 { bin.flush(); } else { Again::new(bin, depth - 1); }
        Again { kept: 0 }
    }
}
fn main() {
    let mut names = Vec::new();
    names.push(String::from("a heap allocated element name"));
    let mut out = Vec::new();
    {
        let mut sink = Sink { out: &mut out, text: &names[0] };
        let _again = Again::new(&mut sink, 2);
    }
    names.clear();
}
