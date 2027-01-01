#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
struct Box { all: Vec<View<'static>> }
fn run<'a>(local: &'a i32) -> i32 { let mut b = Box { all: vec![] }; b.all.push(View { value: local }); *b.all[0].value }
fn main() { let seen; { let local = 1; seen = run(&local); } std::process::exit(seen - 1); }
