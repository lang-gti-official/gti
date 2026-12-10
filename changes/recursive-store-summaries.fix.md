Checking a program whose calls lead to a recursive function no longer takes
time exponential in the depth of those calls. `gti check` on a Glazier app
stalled after type checking.
Building Glazier itself is about four times faster again: store summaries for
finished callees are now kept between groups of functions instead of being
derived again for each group.
