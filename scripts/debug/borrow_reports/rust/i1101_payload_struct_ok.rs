struct View<'a> { value: &'a str }
enum Pay<'a> { View(View<'a>) }
fn good(pay: &Pay) -> bool { match pay { Pay::View(view) => view.value == "text" } }
fn main() {
    let owner = String::from("text");
    let mut items: Vec<Pay> = Default::default();
    {
        items.push(Pay::View(View { value: &owner }));
    }
    std::process::exit(if good(&items[0]) { 0 } else { 1 });
}
