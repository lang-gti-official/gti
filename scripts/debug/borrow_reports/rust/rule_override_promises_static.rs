trait Name {
    fn name(&self) -> &'static str;
}
struct Own<'a> {
    text: &'a str,
}
impl<'a> Name for Own<'a> {
    fn name(&self) -> &'a str {
        self.text
    }
}
fn main() {
    let own = Own { text: "ab" };
    std::process::exit(own.name().len() as i32 - 2);
}
