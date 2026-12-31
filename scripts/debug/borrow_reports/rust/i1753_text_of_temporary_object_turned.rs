struct Pair<T> {
    left: T,
    right: T,
}
fn turn<T: Copy>(d: &Pair<T>) -> Pair<T> {
    Pair { left: d.right, right: d.left }
}

fn main() {
    let mut out: &str = "n";
    let a = String::from("aaaaaaaa");
    {
        let b = String::from("bbbbbbbb");
        out = turn(&Pair { left: b.as_str(), right: a.as_str() }).right;
    }
    let _c = String::from("cccccccc");
    std::process::exit(if out == "bbbbbbbb" { 0 } else { 1 });
}
