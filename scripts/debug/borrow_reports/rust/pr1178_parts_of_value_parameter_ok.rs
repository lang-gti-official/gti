struct Pair<'a, 'b> { first: &'a i32, second: &'b i32 }
fn same<'a, 'b>(q: Pair<'a, 'b>) -> Pair<'a, 'b> { Pair { first: q.first, second: q.second } }
fn main() {
    let x = 1;
    let y = 0;
    std::process::exit(*same(Pair { first: &x, second: &y }).second);
}
