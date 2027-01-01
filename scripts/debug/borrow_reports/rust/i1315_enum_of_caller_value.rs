enum V<'a> { Some(&'a i32) }
fn read(v: &V) -> i32 { match v { V::Some(value) => **value } }
fn add<'a>(list: &mut Vec<V<'a>>, owner: &'a i32) { list.push(V::Some(owner)); }
fn main() {
    let owner = 0;
    let mut list = vec![];
    add(&mut list, &owner);
    std::process::exit(read(&list[0]));
}
