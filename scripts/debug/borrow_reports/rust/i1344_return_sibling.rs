#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
struct Pair<'a, 'b> { view: View<'a>, second: View<'b> }
fn store<'a,'b>(pair: &Pair<'a,'b>) -> &'a i32 {
    (pair).view.value
}
fn gti_main() -> i32 {
    let x = 0;
    let y = 1;
    let pair = Pair { view: View { value: &x }, second: View { value: &y } };
    *store(&pair)
}
fn main() { std::process::exit(gti_main()); }
