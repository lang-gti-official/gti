struct View<'a> { value: &'a i32 }
fn read(v: &View) -> i32 { *v.value }
fn keep(list: &mut Vec<View<'_>>) {
    let local = 0;
    let mut inner = vec![];
    inner.push(View { value: &local });
    std::mem::swap(list, &mut inner);
}
fn main() {
    let mut list = vec![];
    keep(&mut list);
    std::process::exit(read(&list[0]));
}
