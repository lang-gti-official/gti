#[derive(Clone, Copy)]
struct V<'a> {
    n: &'a i32,
}
struct Own {
    n: i32,
}
fn take<T>(_x: T) -> i32 {
    0
}
static ZERO: i32 = 0;
struct Fields {
    k: i32,
}
impl Fields {
    fn new() -> Fields {
        let own = Own { n: 0 };
        Fields { k: take::<V<'static>>(V { n: &own.n }) + own.n }
    }
}
fn main() {
    std::process::exit(Fields::new().k);
}
