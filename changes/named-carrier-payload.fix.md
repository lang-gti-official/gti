Moving or copying a named object that stores references from several owners into
an enum payload no longer crashes the compiler, and neither does changing its
owned fields first. An object holding both a reference and text assigned later
is now reported as `GTI-S2045` when it goes into an enum payload.
