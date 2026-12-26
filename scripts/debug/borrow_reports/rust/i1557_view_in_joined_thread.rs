use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::LazyLock;
use std::thread;
static NAME: LazyLock<String> = LazyLock::new(|| String::from("a text"));
static STARTED: AtomicBool = AtomicBool::new(false);
fn watch() {
    let text: &str = NAME.as_str();
    STARTED.store(true, Ordering::SeqCst);
    for _ in 0..100_000 {
        if text.as_bytes()[0] != b'a' { std::process::abort(); }
    }
}
fn main() {
    thread::spawn(watch).join().unwrap();
}
