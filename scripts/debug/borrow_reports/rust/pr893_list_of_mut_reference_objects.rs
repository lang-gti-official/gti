struct Writer<'a> { target: &'a mut i32 }
impl<'a> Writer<'a> { fn get(&self) -> i32 { *self.target } }
fn main() {
    let mut list = vec![];
    {
        let mut owner = 0;
        list.push(Writer { target: &mut owner });
    }
    std::process::exit(list[0].get());
}
