#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
struct Pair<'a, 'b> { view: View<'a>, second: View<'b> }
fn store<'a,'b>(pair: &Pair<'a,'b>) -> i32 where 'b:'a {
    let result: &'a i32 = pair.second.value;
    *result
}
fn gti_main() -> i32 {
    let x = 0;
    let y = 1;
    let pair = Pair { view: View { value: &x }, second: View { value: &y } };
    store(&pair) - 1
}
fn main() { std::process::exit(gti_main()); }
