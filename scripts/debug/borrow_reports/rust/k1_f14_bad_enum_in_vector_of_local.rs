#[derive(Clone, Copy)]
enum Maybe<'a> { One(&'a i32), Nothing }
fn read(m: Maybe) -> i32 { match m { Maybe::One(r) => *r, Maybe::Nothing => 0 } }
fn main() {
    let mut all = Vec::new(); { let local = 2; all.push(Maybe::One(&local)); }
    std::process::exit(read(all[0]) - 2);
}
