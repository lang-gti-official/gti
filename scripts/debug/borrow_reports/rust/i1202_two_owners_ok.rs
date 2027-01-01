struct Two<'a, 'b> { left: &'a i32, right: &'b i32 }
fn add<'a, 'b>(list: &mut Vec<Vec<Two<'a, 'b>>>, x: &'a i32, y: &'b i32) { let mut row = vec![]; row.push(Two { left: x, right: y }); list.push(row); }
fn main() { let (x, y) = (1, 1); let mut list = vec![]; add(&mut list, &x, &y); let _r = list[0][0].right; std::process::exit(*list[0][0].left - 1); }
