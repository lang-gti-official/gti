struct View<'a> { value: &'a i32 }
struct Keeper<'a> { item: &'a i32, own: Vec<i32> }
fn get<'k, 'a>(k: &'k Keeper<'a>) -> &'k i32 { &k.own[0] }
fn main() {
    let n = 1;
    let first = &n;
    let mut out: Vec<View> = Vec::new();
    {
        let k = Keeper { item: first, own: vec![4] };
        out.push(View { value: get(&k) });
    }
    std::process::exit(if *out[0].value == 4 { 0 } else { 1 });
}
