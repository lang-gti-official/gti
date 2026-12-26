#![allow(warnings)]
use std::marker::PhantomData;
struct Handle<'a> { address: *mut (), marker: PhantomData<*mut &'a str> }
impl<'a> Handle<'a> {
  fn new(target: &mut &'a str) -> Self { Handle { address: target as *mut _ as *mut (), marker: PhantomData } }
  fn put(&self, value: &'a str) { unsafe { *(self.address as *mut &'a str) = value } }
}

fn main() {
  let mut seen = "none";
  let handle = Handle::new(&mut seen);
  {
  let owner = String::from("a text that is long enough for the heap");
  handle.put(owner.as_str());
  }
  std::process::exit(if seen.as_bytes()[0] == b'a' { 0 } else { 1 });
}
