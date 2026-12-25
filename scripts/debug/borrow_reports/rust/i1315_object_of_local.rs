struct V<'a> { value: &'a i32 }
fn bad(list: &mut Vec<V<'_>>) { let local = 0; list.push(V { value: &local }); }
fn main() {
    let mut list = vec![];
    bad(&mut list);
    std::process::exit(*list[0].value);
}
