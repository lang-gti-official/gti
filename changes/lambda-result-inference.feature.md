Lambdas can omit the return annotation when all returns agree on one
value type or the body returns nothing. Use `-> T&` or `-> mut T&` to return
a checked reference.
