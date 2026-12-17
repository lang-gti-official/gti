"""A procedural macro whose helper calls a method that is not constexpr,
with a mutable receiver: the closure stages, an unreached call costs
nothing, and a reached one fails naming the callee."""
import os
import subprocess
import sys


def run(main):
    env = dict(os.environ, GTI_MACRO_DISABLE_REPLAY="1")
    return subprocess.run([sys.argv[1], main, "--emit-mir", "-o", os.devnull],
                          capture_output=True, text=True, env=env, timeout=60)


unreached = run("unreached.gti")
assert unreached.returncode == 0, unreached.stderr
reached = run("reached.gti")
assert reached.returncode == 65, reached.stderr
assert "'Inner::bump' is not constexpr." in reached.stderr, reached.stderr
assert "could not be staged" not in reached.stderr, reached.stderr
