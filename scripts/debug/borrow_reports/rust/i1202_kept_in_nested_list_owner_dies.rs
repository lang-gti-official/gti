struct View<'a> { at: &'a i32 }
fn keep<'a>(e: &mut Vec<Vec<View<'a>>>, x: &'a i32) { let mut l = vec![]; l.push(View { at: x }); e.push(l); }
fn main() { let mut e = vec![]; { let x = 1; keep(&mut e, &x); } std::process::exit(*e[0][0].at - 1); }
