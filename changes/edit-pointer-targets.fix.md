An edit that changes what a function or lambda called through a pointer can do
to program storage now compiles the whole application, so a rebuild rejects
what a clean build rejects. Rebuilds of applications that call through
function pointers or abstract views now compile only the edited functions in
more cases, instead of every function.
