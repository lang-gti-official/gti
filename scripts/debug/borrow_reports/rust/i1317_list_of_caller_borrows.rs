struct View<'a> { value: &'a i32 }
fn read(v: &View) -> i32 { *v.value }
fn keep<'a>(list: &mut Vec<Vec<View<'a>>>, local: &'a i32) {
    let mut inner = vec![];
    inner.push(View { value: local });
    list.push(inner);
}
fn main() {
    let owner = 0;
    let mut list = vec![];
    keep(&mut list, &owner);
    std::process::exit(read(&list[0][0]));
}
