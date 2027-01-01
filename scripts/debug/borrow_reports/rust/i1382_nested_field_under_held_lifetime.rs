struct In { n: i32 }
struct Own<'a> { r#in: In, held: &'a i32 }
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn f<'a>(h: &Own<'a>) -> &'a i32 { &h.r#in.n }
fn main() {
    let s = 5;
    let mut l = Vec::new();
    {
        let h = Own { r#in: In { n: 3 }, held: &s };
        l.push(View { value: f(&h) });
    }
    std::process::exit(l[0].get() - 3);
}
