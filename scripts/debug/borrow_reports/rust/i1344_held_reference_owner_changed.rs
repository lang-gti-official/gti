#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
struct Pair<'a> { view: View<'a> }
fn store<'a>(out: &mut View<'a>, pair: &Pair<'a>) {
    let view = View { value: pair.view.value };
    *out = view;
}
fn main() {
    let mut x = 0;
    let y = 1;
    let pair = Pair { view: View { value: &x } };
    let mut out = View { value: &y };
    store(&mut out, &pair);
    x = 2;
    std::process::exit(*out.value);
}
