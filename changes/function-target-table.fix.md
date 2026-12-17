Parallel builds no longer repeat the same borrow-store analysis in every
worker thread. A clean build of a large application does about a sixth less
work, with identical output.
