#![allow(warnings)]
use std::ffi::CStr;
fn strstr<'a>(text: &'a CStr, part: &CStr) -> &'a CStr { CStr::from_bytes_with_nul(&text.to_bytes_with_nul()[1..]).unwrap() }
struct Text { bytes: [u8; 3] }
impl Text { fn native(&self) -> &CStr { CStr::from_bytes_with_nul(&self.bytes).unwrap() } }

fn main() {
  let mut seen: &CStr;
  {
  let owner = Text { bytes: *b"ab\0" };
  seen = strstr(owner.native(), c"b");
  }
  std::process::exit(if seen.to_bytes()[0] == 98 { 0 } else { 1 });
}
