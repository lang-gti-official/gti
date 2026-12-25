async fn tick() -> usize { 1 }
async fn measure<'a>(text: &'a str) -> usize { let one = tick().await; text.len() + one - 1 }
#[allow(dead_code)]
async fn run() -> i32 {
    let mut owner = String::from("text");
    let task = measure(&owner);
    owner = String::from("a new text that needs another buffer");
    let n = task.await;
    if n == 4 { 0 } else { 1 }
}
fn main() {}
