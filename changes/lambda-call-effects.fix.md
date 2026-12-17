Refuse a view stored through a lambda that calls back into its own recursive
group when the view's owner ends first. Such programs used to be accepted and
read freed memory. Parallel builds also no longer repeat that analysis in
every worker thread.
