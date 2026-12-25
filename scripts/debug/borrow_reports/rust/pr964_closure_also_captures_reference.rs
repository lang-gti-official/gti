struct Shelf<'a> { names: Vec<&'a str> }
fn main() {
    let mut kept = "";
    {
        let owner = String::from("text");
        let mut shelf = Shelf { names: vec![] };
        shelf.names.push(&owner);
        let count = 0usize;
        let count = &count;
        let first = move || shelf.names[*count];
        kept = first();
    }
    std::process::exit(if kept == "text" { 0 } else { 1 });
}
