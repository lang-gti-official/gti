struct View<'a> { table: &'a Vec<i32> }
impl<'a> View<'a> {
    fn either<'b>(&self, _keep: &'a i32, fallback: &'b i32) -> &'a i32 {
        if self.table.len() > 0 { return &self.table[0]; }
        let result = fallback;
        result
    }
}
fn main() {
    let table = vec![];
    let keep = 1;
    let fallback = 0;
    std::process::exit(*View { table: &table }.either(&keep, &fallback));
}
