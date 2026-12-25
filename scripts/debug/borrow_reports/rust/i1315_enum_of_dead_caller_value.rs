enum V<'a> { Some(&'a i32) }
fn read(v: &V) -> i32 { match v { V::Some(value) => **value } }
fn bad<'a>(list: &mut Vec<V<'a>>, owner: &'a i32) { list.push(V::Some(owner)); }
fn main() {
    let mut list = vec![];
    { let inner = 0; bad(&mut list, &inner); }
    std::process::exit(read(&list[0]));
}
