struct View<'a> {
    value: &'a i32,
}
struct Own<'a> {
    link: &'a i32,
}
impl<'a> Own<'a> {
    fn get<'b>(&self, x: &'b i32) -> View<'b>
    where
        'a: 'b,
    {
        let _ = self.link;
        View { value: x }
    }
}
fn use_<'a, 'c>(o: &Own<'a>, x: &'c i32, last: &mut &'static str, text: &'static str) -> View<'c>
where
    'a: 'c,
{
    *last = text;
    o.get(x)
}
fn main() {
    let n = 1;
    let o = Own { link: &n };
    let mut last = "none";
    std::process::exit(use_(&o, &n, &mut last, "text").value - 1);
}
