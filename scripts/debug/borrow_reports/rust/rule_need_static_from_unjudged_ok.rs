struct State {
    last: &'static str,
}
fn look(state: &mut State, text: &'static str) -> i32 {
    state.last = text;
    let count = |n: i32| text.len() as i32 + n;
    count(1)
}
struct Shelf<'a> {
    one: &'a str,
    seen: i32,
}
impl<'a> Shelf<'a> {
    fn put(&mut self, state: &mut State, next: &'static str) {
        self.seen = look(state, next);
        self.one = next;
    }
}
fn main() {
    let mut state = State { last: "none" };
    let mut shelf = Shelf { one: "first", seen: 0 };
    shelf.put(&mut state, "second");
    std::process::exit(shelf.one.len() as i32 - 6);
}
