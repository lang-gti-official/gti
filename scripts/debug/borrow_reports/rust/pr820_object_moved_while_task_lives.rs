struct Reader<'a> { text: &'a str }
impl<'a> Reader<'a> { async fn read(&self, extra: &i32) -> i32 { if self.text == "text" { *extra } else { 1 } } }
#[allow(dead_code)]
async fn run() -> i32 {
    let owner = String::from("text");
    let extra = 0;
    let reader = Reader { text: &owner };
    let task = reader.read(&extra);
    let _moved = reader;
    task.await
}
fn main() {}
