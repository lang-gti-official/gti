struct Guard<'a> { value: &'a String }
impl<'a> Drop for Guard<'a> { fn drop(&mut self) { let _n = self.value.len(); } }
struct Sink<'a> { out: &'a mut Vec<Guard<'a>>, s: &'a String }
impl<'a> Sink<'a> { fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.s }); 0 } }
struct Wrapper<'w, 'a> { sink: &'w mut Sink<'a> }
impl<'w, 'a> Wrapper<'w, 'a> { fn flush(&mut self) -> i32 { self.sink.flush() } }
fn run(sink: &mut Sink) -> i32 { let mut w = Wrapper { sink }; w.flush() }
fn main() {}
