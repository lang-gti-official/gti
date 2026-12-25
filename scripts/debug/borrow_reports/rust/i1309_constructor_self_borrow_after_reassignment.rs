#[derive(Clone, Copy)]
struct Reading<'a> { value: &'a i32 }
struct Entry<'a> { reading: Reading<'a>, number: i32 }
fn refer<'a>(entry: &'a mut Entry<'a>) { entry.reading = Reading { value: &entry.number }; }
fn make<'a>(x: &'a i32) -> Entry<'a> {
    let mut entry = Entry { reading: Reading { value: x }, number: 2 };
    entry = Entry { reading: Reading { value: x }, number: 3 };
    refer(&mut entry);
    entry
}
fn main() {
    let a = 0;
    let mut entry = make(&a);
    entry.number = 50;
    std::process::exit(*entry.reading.value);
}
