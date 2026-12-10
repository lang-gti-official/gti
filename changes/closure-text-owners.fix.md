A closure's text result now keeps the owner of the text its captures hold,
  as in Rust: using it after that owner ends is rejected (it read freed text
  before), while uses after only the closure ends stay valid.
