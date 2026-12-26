use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::LazyLock;
use std::thread;
static NAME: LazyLock<String> = LazyLock::new(|| String::from("a text"));
static STARTED: AtomicBool = AtomicBool::new(false);
fn watch() {
    STARTED.store(true, Ordering::SeqCst);
    for _ in 0..100_000 {
        if NAME.len() != 6 { std::process::abort(); }
    }
}
fn main() {
    // Nobody joins the thread.
    std::mem::forget(thread::spawn(watch));
    while !STARTED.load(Ordering::SeqCst) {}
}
