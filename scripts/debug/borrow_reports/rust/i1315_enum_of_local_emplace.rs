enum V<'a> { Some(&'a i32) }
fn read(v: &V) -> i32 { match v { V::Some(value) => **value } }
fn bad(list: &mut Vec<V<'_>>) { let local = 0; list.push(V::Some(&local)); }
fn main() {
    let mut list = vec![];
    bad(&mut list);
    std::process::exit(list.len() as i32 - 1);
}
