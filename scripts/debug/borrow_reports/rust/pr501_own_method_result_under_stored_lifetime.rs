struct View<'a> { held: &'a i32, own: i32 }
#[allow(dead_code)]
impl<'a> View<'a> { fn mine(&self) -> &i32 { &self.own } }
fn get<'a>(view: &View<'a>) -> &'a i32 { view.mine() }
fn main() {
    let owner = 1;
    let r = get(&View { held: &owner, own: 0 });
    std::process::exit(*r);
}
