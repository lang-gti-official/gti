fn keep<'a>(list: &mut Vec<&'a [i32]>, values: &'a Vec<i32>) { list.push(values.as_slice()); }
fn main() {
    let mut list: Vec<&[i32]> = vec![];
    {
        let mut values = vec![];
        values.push(0);
        keep(&mut list, &values);
    }
    std::process::exit(list[0][0]);
}
