struct View<'a> { value: &'a String }
struct Own<'a> { text: String, link: &'a i32 }
impl<'a> Own<'a> {
    fn new(link: &'a i32) -> Self { Own { text: String::from("a text long enough for the heap, not inline"), link } }
}
fn part_of<'a, 'h>(own: &'a Own<'h>) -> &'a String { &own.text }
fn main() {
    let number = 1;
    let mut own = Own::new(&number);
    let mut out: Vec<View> = Vec::new();
    out.push(View { value: part_of(&own) });
    let size = out[0].value.len();
    own.text = String::from("short");
    std::process::exit(if size == 43 { 0 } else { 1 });
}
