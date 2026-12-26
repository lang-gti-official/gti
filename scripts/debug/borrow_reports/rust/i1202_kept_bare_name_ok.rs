struct View<'a> { value: &'a i32 }
fn keep(list: &mut Vec<Vec<View>>, x: &i32) { let mut row = vec![]; row.push(View { value: x }); list.push(row); }
fn main() { let x = 1; let mut list = vec![]; keep(&mut list, &x); std::process::exit(*list[0][0].value - 1); }
