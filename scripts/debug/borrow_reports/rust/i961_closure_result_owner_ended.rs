struct Shelf<'a> { names: Vec<&'a str> }
fn main() {
    let mut kept = "";
    {
        let owner = String::from("text");
        let mut shelf = Shelf { names: vec![] };
        shelf.names.push(&owner);
        let first = move || shelf.names[0];
        kept = first();
    }
    std::process::exit(if kept == "text" { 0 } else { 1 });
}
