use std::sync::{LazyLock, Mutex};
struct Late<'a> { of: &'a i32 }
impl Drop for Late<'_> {
    fn drop(&mut self) {
        if *self.of != 41 { std::process::abort(); }
    }
}
static HELD: Mutex<Vec<Late<'static>>> = Mutex::new(Vec::new());
static NAME: LazyLock<Vec<i32>> = LazyLock::new(|| vec![41]);
fn main() {
    HELD.lock().unwrap().push(Late { of: &NAME[0] });
}
