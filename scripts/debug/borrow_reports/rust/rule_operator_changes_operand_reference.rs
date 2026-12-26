struct Num {
    n: i32,
}
impl std::ops::AddAssign<&Num> for Num {
    fn add_assign(&mut self, o: &Num) {
        self.n += o.n;
    }
}
fn twice(x: &mut Num) {
    *x += &*x;
}
fn main() {
    let mut x = Num { n: 1 };
    twice(&mut x);
    std::process::exit(x.n - 2);
}
