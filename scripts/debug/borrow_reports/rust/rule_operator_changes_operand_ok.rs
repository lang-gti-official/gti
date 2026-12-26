struct Num {
    n: i32,
}
impl std::ops::AddAssign<&Num> for Num {
    fn add_assign(&mut self, o: &Num) {
        self.n += o.n;
    }
}
fn main() {
    let mut x = Num { n: 1 };
    let y = Num { n: 1 };
    x += &y;
    std::process::exit(x.n - 2);
}
