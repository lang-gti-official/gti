struct Peek<'a> {
    value: &'a i32,
}
impl<'a> Drop for Peek<'a> {
    fn drop(&mut self) {
        let _last = *self.value;
    }
}
struct D0<'a>(Peek<'a>);
struct D1<'a>(D0<'a>);
struct D2<'a>(D1<'a>);
struct D3<'a>(D2<'a>);
struct D4<'a>(D3<'a>);
struct D5<'a>(D4<'a>);
struct D6<'a>(D5<'a>);
struct D7<'a>(D6<'a>);
struct D8<'a>(D7<'a>);
struct D9<'a>(D8<'a>);
struct D10<'a>(D9<'a>);
struct D11<'a>(D10<'a>);
struct D12<'a>(D11<'a>);
struct D13<'a>(D12<'a>);
struct D14<'a>(D13<'a>);
struct D15<'a>(D14<'a>);
struct D16<'a>(D15<'a>);
struct D17<'a>(D16<'a>);
struct D18<'a>(D17<'a>);
struct D19<'a>(D18<'a>);
struct D20<'a>(D19<'a>);
struct D21<'a>(D20<'a>);
struct D22<'a>(D21<'a>);
struct D23<'a>(D22<'a>);
struct D24<'a>(D23<'a>);
struct D25<'a>(D24<'a>);
struct D26<'a>(D25<'a>);
fn main() {
    let mut x = 1;
    { let _deep = D26(D25(D24(D23(D22(D21(D20(D19(D18(D17(D16(D15(D14(D13(D12(D11(D10(D9(D8(D7(D6(D5(D4(D3(D2(D1(D0(Peek { value: &x }))))))))))))))))))))))))))); }
    x = 0;
    std::process::exit(x);
}
