fn main() {
    let owner = String::from("text");
    let view = owner.as_str();
    let captured = move || view;
    let held = captured();
    std::process::exit(if held == "text" { 0 } else { 1 });
}
