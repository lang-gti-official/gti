enum Opt<T> { Some(T) }
type Pay<'a> = Opt<&'a str>;
fn good(pay: &Pay) -> bool { match pay { Opt::Some(value) => *value == "text" } }
fn main() {
    let owner = String::from("text");
    let mut items: Vec<Pay> = Default::default();
    {
        items.push(Opt::Some(owner.as_str()));
    }
    std::process::exit(if good(&items[0]) { 0 } else { 1 });
}
