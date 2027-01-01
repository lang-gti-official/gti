struct View<'a> { value: &'a i32 }
fn main() {
    let mut owner = 0;
    let mut list: Vec<View> = vec![];
    let mut other = vec![];
    other.push(View { value: &owner });
    std::mem::swap(&mut list, &mut other);
    owner = 1;
    std::process::exit(*list[0].value);
}
