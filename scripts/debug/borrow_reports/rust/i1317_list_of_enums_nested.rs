enum View<'a> { Some(&'a i32) }
fn read(v: &View) -> i32 { match v { View::Some(value) => **value } }
fn keep(list: &mut Vec<Vec<View<'_>>>) {
    let local = 0;
    let mut inner = vec![];
    inner.push(View::Some(&local));
    list.push(inner);
}
fn main() {
    let mut list = vec![];
    keep(&mut list);
    std::process::exit(read(&list[0][0]));
}
