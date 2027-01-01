The compiler now checks the number of arguments in async lambda signatures
  before inspecting them. Internal checks can trace which arguments an async
  task retains from the source call through lowering to MIR.
