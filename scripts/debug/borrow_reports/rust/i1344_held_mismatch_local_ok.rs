#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
struct Pair<'a, 'b> { view: View<'a>, second: View<'b> }
fn store<'a,'b>(out: &mut View<'a>, pair: &Pair<'a,'b>) where 'b:'a {
    let temp = View { value: pair.second.value };
    *out = temp;
}
fn gti_main() -> i32 {
    let x = 0;
    let y = 1;
    let pair = Pair { view: View { value: &x }, second: View { value: &y } };
    let mut out = View { value: &y };
    store(&mut out, &pair);
    *out.value - 1
}
fn main() { std::process::exit(gti_main()); }
