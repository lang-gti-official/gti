// #1515: A destructor reads the payload of an enum that ended before. The enum itself needs no destructor.
enum Pay { #[allow(dead_code)] None, Some(i32) }
fn inner<'a>(pay: &'a Pay, other: &'a i32) -> &'a i32 { match pay { Pay::Some(v) => v, Pay::None => other } }
struct Holds<'a> { value: &'a i32 }
struct Reads<'a> { item: Holds<'a>, seen: &'a mut i32 }
impl<'a> Drop for Reads<'a> { fn drop(&mut self) { *self.seen = *self.item.value; } }
fn run(other: &i32, seen: &mut i32) {
    let mut late = Reads { item: Holds { value: other }, seen };
    let pay = Pay::Some(3);
    late.item = Holds { value: inner(&pay, other) };
}
fn main() {
    let other = 1;
    let mut seen = 0;
    run(&other, &mut seen);
    std::process::exit(seen - 3);
}
