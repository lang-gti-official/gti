struct View<'a> { at: &'a i32 }
fn keep(e: &mut Vec<Vec<View>>, x: &i32) { let mut l = vec![]; l.push(View { at: x }); e.push(l); }
fn main() { let x = 1; let mut e = vec![]; keep(&mut e, &x); std::process::exit(e.len() as i32 - 1); }
