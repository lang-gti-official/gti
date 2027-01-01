struct Quiet<'a> { owner: &'a Vec<i32> }
fn through<'a, 'b>(object: &'b Quiet<'a>) -> &'a i32 { &object.owner[0] }
fn main() {
    let mut list = vec![7];
    let object = Quiet { owner: &list };
    std::process::exit(*through(&object) - 7);
}
