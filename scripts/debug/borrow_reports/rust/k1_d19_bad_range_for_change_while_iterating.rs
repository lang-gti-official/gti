fn main() {
    let mut items = vec![1]; let mut n = 0; for e in &items { items.push(2); n += *e; }
    std::process::exit(n);
}
