A function that loops over or otherwise views one container can again pass
literal text to a call that stores it, such as `node.style(Rule("bold"))`. It was
wrongly rejected as borrowed text (`GTI-S2045`).
