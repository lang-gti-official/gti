Parallel builds no longer repeat the same borrow-store analysis in every
worker thread. A clean build of a large application does about a tenth less
work, with identical output.
