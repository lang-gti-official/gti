struct View<'a> { value: &'a i32 }
fn main() {
    let owner = 0;
    let mut list: Vec<View> = vec![];
    let mut other = vec![];
    other.push(View { value: &owner });
    let _previous = std::mem::replace(&mut list, other);
    std::process::exit(*list[0].value);
}
