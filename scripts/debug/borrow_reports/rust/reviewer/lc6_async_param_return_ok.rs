async fn tick() -> usize { 1 }
async fn same<'a>(text: &'a str) -> &'a str { let _one = tick().await; text }
#[allow(dead_code)]
async fn run() -> i32 {
    let owner = String::from("text");
    same(&owner).await.len() as i32 - 4
}
fn main() {}
