use std::sync::LazyLock;
extern "C" { fn atexit(f: extern "C" fn()) -> i32; }
static NAME: LazyLock<String> = LazyLock::new(|| String::from("a text"));
extern "C" fn last() {
    if NAME.len() != 6 { std::process::abort(); }
}
fn main() {
    assert_eq!(NAME.len(), 6);
    unsafe { atexit(last); }
}
