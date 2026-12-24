struct Two<'a, 'b> { first: &'a i32, second: &'b i32 }
fn keep<'a, 'b>(twos: &mut Vec<Two<'a, 'b>>, left: &'a i32, right: &'b i32) { twos.push(Two { first: left, second: right }); }
fn main() {
    let x = 0;
    let y = 0;
    let mut twos = vec![];
    keep(&mut twos, &x, &y);
    std::process::exit(twos.len() as i32 - 1);
}
