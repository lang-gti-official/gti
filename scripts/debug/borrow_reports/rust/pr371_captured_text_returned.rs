fn main() {
    let mut owner = String::from("text");
    let view = owner.as_str();
    let captured = move || view;
    let held = captured();
    owner = String::from("a new text");
    std::process::exit(if held == "text" { 0 } else { 1 });
}
