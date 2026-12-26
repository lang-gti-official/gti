#[derive(Clone, Copy)]
struct V<'a> {
    n: &'a i32,
}
impl<'a> V<'a> {
    fn read(x: &'a i32) -> i32 {
        *x
    }
}
type Fixed = V<'static>;
static ZERO: i32 = 0;
fn main() {
    let y = 0;
    std::process::exit(Fixed::read(&ZERO) + y);
}
