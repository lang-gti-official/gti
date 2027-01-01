fn main() {
    let items = vec![1]; let mut n = 0; for e in &items { n += *e; }
    std::process::exit(n - 1);
}
