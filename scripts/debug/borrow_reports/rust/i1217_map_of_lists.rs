use std::collections::HashMap;
struct Plain<'a> { value: &'a i32 }
fn main() {
    let mut owner = vec![0];
    let inner = vec![Plain { value: &owner[0] }];
    let mut outer: HashMap<i32, Vec<Plain>> = HashMap::new();
    outer.insert(1, inner);
    owner.clear();
    std::process::exit(*outer[&1][0].value);
}
