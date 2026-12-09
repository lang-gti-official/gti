A transitive build-script approval recorded by `gti add` now survives a new
release of the approved dependency when the build scripts it reaches are
unchanged: bumping `glazier` from 0.2.0 to 0.3.0 no longer fails with
`GTI-B2002` when the GLFW script it uses is the same pinned source. `gti fetch`
records the newly locked release in the approval and, in a terminal, offers new
or changed scripts for review, so a dependency bump needs only `gti fetch`.
`gti fetch --locked` still edits nothing.
