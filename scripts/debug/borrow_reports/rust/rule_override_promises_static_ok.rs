trait Name {
    fn name(&self) -> &'static str;
}
struct Own<'a> {
    text: &'a str,
}
impl<'a> Name for Own<'a> {
    fn name(&self) -> &'static str {
        "ab"
    }
}
fn main() {
    let own = Own { text: "ab" };
    std::process::exit(own.name().len() as i32 - 2);
}
