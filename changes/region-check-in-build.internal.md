The borrow check of RFC 0021 judges a build from source in the build's own
  analysis instead of in a second one, and it judges temporaries, consumed
  objects and lifetimes in the signatures of closures. It stays a report for
  compiler developers: what compiles and what it compiles to do not change.
