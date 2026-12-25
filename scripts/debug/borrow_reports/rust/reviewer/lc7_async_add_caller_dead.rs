async fn tick() -> usize { 1 }
async fn add<'a>(list: &mut Vec<&'a str>, text: &'a str) -> i32 { let one = tick().await; list.push(text); one as i32 }
#[allow(dead_code)]
async fn run() -> i32 {
    let mut list = vec![];
    { let owner = String::from("text"); add(&mut list, &owner).await; }
    if list[0].len() == 4 { 0 } else { 1 }
}
fn main() {}
