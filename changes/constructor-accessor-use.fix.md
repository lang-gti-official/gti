Constructor arguments now select read-only accessor overloads when their
parameters only read the result, allowing other shared reads of the owner
while a constructed value retains the reference.
