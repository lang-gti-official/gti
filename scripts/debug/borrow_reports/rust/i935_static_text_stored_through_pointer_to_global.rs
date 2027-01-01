static mut KEPT: &str = "none";
fn keep<'a>(target: *mut &'a str, text: &'a str) { unsafe { *target = text; } }
fn main() {
    {
        keep(&raw mut KEPT, "text");
    }
    let kept = unsafe { *(&raw const KEPT) };
    std::process::exit(if kept == "text" { 0 } else { 1 });
}
