struct Guard<'a> { value: &'a str }
impl<'a> Guard<'a> { fn good(&self) -> bool { self.value == "text" } }
async fn collect<'a>(x: &'a str) -> Vec<Guard<'a>> { let mut items = vec![]; items.push(Guard { value: x }); items }
#[allow(dead_code)]
async fn run() -> i32 {
    let owner = String::from("text");
    let items = collect(&owner).await;
    if items[0].good() { 0 } else { 1 }
}
fn main() {}
