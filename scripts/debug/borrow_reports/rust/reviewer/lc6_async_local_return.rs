async fn tick() -> usize { 1 }
async fn leak() -> &'static str {
    let local = String::from("text");
    let _one = tick().await;
    &local
}
#[allow(dead_code)]
async fn run() -> i32 {
    leak().await.len() as i32
}
fn main() {}
