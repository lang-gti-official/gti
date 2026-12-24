struct E { k: i32 }
#[allow(dead_code)]
impl E {
    fn new() -> E {
        let mut v = 1;
        let q = &v;
        v = 2;
        E { k: *q }
    }
}
fn main() { std::process::exit(0); }
