#[allow(dead_code)]
struct View<'a> { borrowed: &'a i32, owned: i32 }
impl View<'_> {
    fn part(&mut self) -> &mut i32 {
        let mut local = View { borrowed: self.borrowed, owned: 1 };
        let r1 = &mut local.owned;
        r1
    }
}
fn main() {
    let a = 4;
    let mut view = View { borrowed: &a, owned: 1 };
    let r = view.part();
    *r = 9;
    std::process::exit(*r - 9);
}
