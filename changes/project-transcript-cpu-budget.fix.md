`gti-test` now rejects project transcripts whose combined command CPU exceeds
the transcript budget, including CPU from completed child processes. Wall
backstop failures report wall time rather than claiming a CPU limit.
