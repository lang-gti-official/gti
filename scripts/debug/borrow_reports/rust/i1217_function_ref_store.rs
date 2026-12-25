struct Plain<'a> { value: &'a i32 }
fn store<'a>(out: &mut Vec<Vec<Plain<'a>>>, v: Vec<Plain<'a>>) { out.push(v); }
fn main() {
    let mut owner = vec![0];
    let inner = vec![Plain { value: &owner[0] }];
    let mut outer: Vec<Vec<Plain>> = Vec::new();
    let call: &dyn for<'a> Fn(&mut Vec<Vec<Plain<'a>>>, Vec<Plain<'a>>) = &store;
    call(&mut outer, inner);
    owner.clear();
    std::process::exit(*outer[0][0].value);
}
