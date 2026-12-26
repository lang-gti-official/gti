struct View<'a> { text: &'a str }
trait Taker {
    fn take(&mut self, view: View<'_>);
    fn same(&self) -> bool;
}
struct Holder<'a> { kept: Vec<View<'a>> }
impl<'a> Taker for Holder<'a> {
    fn take(&mut self, view: View<'_>) { self.kept.push(view); }
    fn same(&self) -> bool { self.kept[0].text == "a text long enough for the heap, yes" }
}
fn feed(taker: &mut dyn Taker, view: View<'_>) { taker.take(view); }
fn main() {
    let mut holder = Holder { kept: Vec::new() };
    {
        let owner = String::from("a text long enough for the heap, yes");
        feed(&mut holder, View { text: &owner });
    }
    std::process::exit(if holder.same() { 0 } else { 1 });
}
