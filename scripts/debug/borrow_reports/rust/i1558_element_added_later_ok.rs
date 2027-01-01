use std::sync::{LazyLock, Mutex};
struct Last;
impl Drop for Last {
    fn drop(&mut self) { check(); }
}
static NAME: LazyLock<Vec<i32>> = LazyLock::new(|| vec![41]);
static HELD: Mutex<Vec<Last>> = Mutex::new(Vec::new());
fn check() {
    if NAME.len() != 1 { std::process::abort(); }
}
fn main() {
    HELD.lock().unwrap().push(Last);
}
