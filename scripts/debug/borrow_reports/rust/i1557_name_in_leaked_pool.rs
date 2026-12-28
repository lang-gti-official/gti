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
    // Nobody ends the pool.
    let (send, tasks) = std::sync::mpsc::channel::<fn()>();
    let pool = thread::spawn(move || for task in tasks { task() });
    send.send(watch).unwrap();
    std::mem::forget((send, pool));
    while !STARTED.load(Ordering::SeqCst) {}
}
