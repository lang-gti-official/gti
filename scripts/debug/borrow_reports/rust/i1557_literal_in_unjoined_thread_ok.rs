use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
static NAME: &str = "a text";
static STARTED: AtomicBool = AtomicBool::new(false);
fn watch() {
    let text: &str = NAME;
    STARTED.store(true, Ordering::SeqCst);
    for _ in 0..100_000 {
        if text.as_bytes()[0] != b'a' { std::process::abort(); }
    }
}
fn main() {
    // Nobody joins the thread.
    std::mem::forget(thread::spawn(watch));
    while !STARTED.load(Ordering::SeqCst) {}
}
