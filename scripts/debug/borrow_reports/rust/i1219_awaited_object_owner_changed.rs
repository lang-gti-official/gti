struct Guard<'a> { value: &'a str }
impl<'a> Guard<'a> { fn good(&self) -> bool { self.value == "text" } }
async fn collect<'a>(x: &'a str) -> Guard<'a> { Guard { value: x } }
#[allow(dead_code)]
async fn run() -> i32 {
    let mut owner = String::from("text");
    let item = collect(&owner).await;
    owner = String::from("a new text");
    if item.good() { 0 } else { 1 }
}
fn main() {}
