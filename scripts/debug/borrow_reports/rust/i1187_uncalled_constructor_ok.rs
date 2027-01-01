struct E { k: i32 }
#[allow(dead_code)]
impl E {
    fn new() -> E {
        let mut v = 1;
        let q = &v;
        let e = E { k: *q };
        v = 2;
        let _ = v;
        e
    }
}
fn main() { std::process::exit(0); }
