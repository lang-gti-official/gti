struct View<'a> { value: &'a i32 }
fn put<'a>(kept: &mut Vec<View<'a>>, x: &'a i32) { kept.push(View { value: x }); }
fn main() {
    let mut list = vec![];
    {
        let owner = 0;
        put(&mut list, &owner);
    }
    std::process::exit(*list[0].value);
}
