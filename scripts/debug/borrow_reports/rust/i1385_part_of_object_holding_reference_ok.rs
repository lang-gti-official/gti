struct Own<'a> { name: String, link: &'a i32 }
fn name_of<'n>(own: &'n Own<'_>) -> &'n str { &own.name }
fn main() {
    let x = 1;
    let mut own = Own { name: String::from("a name long enough to live on the heap"), link: &x };
    let seen = name_of(&own);
    let result = if seen == "a name long enough to live on the heap" { 0 } else { 1 };
    own.name = String::from("another text, which is longer than the first one was, so it needs new storage");
    std::process::exit(result);
}
