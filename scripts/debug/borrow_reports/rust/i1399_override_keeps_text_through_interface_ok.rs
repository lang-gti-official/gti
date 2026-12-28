struct View<'a> { text: &'a str }
trait Taker<'a> {
    fn take(&mut self, view: View<'a>);
    fn same(&self) -> bool;
}
struct Holder<'a> { kept: Vec<View<'a>> }
impl<'a> Taker<'a> for Holder<'a> {
    fn take(&mut self, view: View<'a>) { self.kept.push(view); }
    fn same(&self) -> bool { self.kept[0].text == "a text long enough for the heap, yes" }
}
fn feed<'a>(taker: &mut dyn Taker<'a>, view: View<'a>) { taker.take(view); }
fn main() {
    let owner = String::from("a text long enough for the heap, yes");
    let mut holder = Holder { kept: Vec::new() };
    feed(&mut holder, View { text: &owner });
    std::process::exit(if holder.same() { 0 } else { 1 });
}
