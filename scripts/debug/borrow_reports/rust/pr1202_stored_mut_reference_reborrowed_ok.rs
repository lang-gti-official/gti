struct Quiet<'a> { owner: &'a mut Vec<i32> }
fn through<'a, 'b>(object: &'b mut Quiet<'a>) -> &'b i32 { &object.owner[0] }
fn main() {
    let mut list = vec![7];
    let mut object = Quiet { owner: &mut list };
    std::process::exit(*through(&mut object) - 7);
}
