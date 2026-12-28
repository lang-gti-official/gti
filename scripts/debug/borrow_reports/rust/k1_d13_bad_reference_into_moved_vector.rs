fn main() {
    let mut a = vec![1]; let r = &a[0]; let b = a; a = Vec::new();
    std::process::exit(*r - 1 + b.len() as i32 - 1);
}
