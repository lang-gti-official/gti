#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
struct Box { all: Vec<View<'static>> }
fn run(local: &'static i32) -> i32 { let mut b = Box { all: vec![] }; b.all.push(View { value: local }); *b.all[0].value }
static ONE: i32 = 1;
fn main() { std::process::exit(run(&ONE) - 1); }
