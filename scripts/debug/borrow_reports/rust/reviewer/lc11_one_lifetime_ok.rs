fn pick<'a>(x: &'a i32, y: &'a i32, k: bool) -> &'a i32 { if k { return x; } y }
fn main() {
    let only = 0;
    std::process::exit(*pick(&only, &only, false));
}
