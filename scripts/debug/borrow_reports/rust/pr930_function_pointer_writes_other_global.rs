struct Named { name: String }
fn clobber(count: &mut i32) { *count = 1; }
fn read<T>(object: &Named, state: &mut T, call: fn(&mut T)) -> bool {
    let view = object.name.as_str();
    call(state);
    view == "text"
}
fn main() {
    let global = Named { name: String::from("text") };
    let mut count = 0;
    std::process::exit(if read(&global, &mut count, clobber) { 0 } else { 1 });
}
