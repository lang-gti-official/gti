struct Num<'a> { value: &'a i32 }
impl<'a> Clone for Num<'a> { fn clone(&self) -> Self { Num { value: self.value } } }
trait Made<'s> { fn make(from: &'s i32) -> Self; }
impl<'a> Made<'a> for Num<'a> { fn make(from: &'a i32) -> Self { Num { value: from } } }
struct Cell<T> { item: T }
impl<T> Cell<T> { fn set(&mut self, next: T) { self.item = next; } fn peek(&self) -> &T { &self.item } }
struct Source<T> { own: Box<i32>, held: T }
impl<T: Clone> Source<T> { fn get<'s>(&'s self) -> T where T: Made<'s> { T::make(&self.own) } }
fn mix<'s, T: Clone + Made<'s>>(to: &mut Cell<T>, from: &'s Source<T>) { to.set(from.get()); }
fn main() { let number = 4; let mut to = Cell { item: Num { value: &number } }; { let from = Source { own: Box::new(7), held: Num { value: &number } }; mix(&mut to, &from); } std::process::exit(*to.peek().value - 4); }
