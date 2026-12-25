struct View<'a> { value: &'a i32 }
fn main() {
    let mut owner = 0;
    let mut list: Vec<View> = vec![];
    let mut other = vec![];
    other.push(View { value: &owner });
    let _previous = std::mem::replace(&mut list, other);
    owner = 1;
    std::process::exit(*list[0].value);
}
