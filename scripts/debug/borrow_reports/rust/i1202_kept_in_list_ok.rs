struct View<'a> { at: &'a i32 }
fn keep(e: &mut Vec<View>, x: &i32) { e.push(View { at: x }); }
fn main() { let x = 1; let mut e = vec![]; keep(&mut e, &x); std::process::exit(e.len() as i32 - 1); }
