use std::mem::MaybeUninit;
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
struct Slot<T> { bytes: MaybeUninit<T>, live: bool }
impl<T> Slot<T> {
    fn new() -> Self { Slot { bytes: MaybeUninit::uninit(), live: false } }
    fn put(&mut self, value: T) {
        if self.live { panic!("occupied"); }
        self.bytes.write(value);
        self.live = true;
    }
    fn get(&self) -> &T {
        if !self.live { panic!("empty"); }
        unsafe { self.bytes.assume_init_ref() }
    }
    fn clear(&mut self) {
        if self.live { self.live = false; unsafe { self.bytes.assume_init_drop(); } }
    }
}
impl<T> Drop for Slot<T> { fn drop(&mut self) { self.clear(); } }
fn main() {
    let status;
    {
        let x = 7;
        let mut held = Slot::new();
        held.put(View { value: &x });
        status = held.get().get() - 7;
    }
    std::process::exit(status);
}
