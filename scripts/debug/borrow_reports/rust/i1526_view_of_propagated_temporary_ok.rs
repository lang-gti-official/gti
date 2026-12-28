struct View<'a> { value: &'a i32 }
struct Owner { number: i32 }
impl Owner {
    fn view(&self) -> View<'_> { View { value: &self.number } }
}
fn make(n: i32) -> Result<Owner, i32> { Ok(Owner { number: n }) }
fn read(n: &i32) -> Result<i32, i32> {
    let mut kept = View { value: n };
    let _ = kept.value;
    let owner = make(4)?;
    kept = owner.view();
    Ok(*kept.value)
}
fn main() {
    let n = 1;
    std::process::exit(if read(&n) == Ok(4) { 0 } else { 1 });
}
