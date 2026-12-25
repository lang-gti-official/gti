async fn tick() -> usize { 1 }
async fn own() -> usize {
    let local = String::from("text");
    let view = local.as_str();
    let one = tick().await;
    view.len() + one - 5
}
#[allow(dead_code)]
async fn run() -> i32 {
    own().await as i32
}
fn main() {}
