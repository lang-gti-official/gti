struct Named { name: String }
fn clobber(global: &mut Named) { global.name = String::from("a new text that needs another buffer on the heap"); }
fn read<T>(object: &Named, state: &mut T, call: fn(&mut T)) -> bool {
    let view = object.name.as_str();
    call(state);
    view == "text"
}
fn main() {
    let mut global = Named { name: String::from("text") };
    std::process::exit(if read(&global, &mut global, clobber) { 0 } else { 1 });
}
