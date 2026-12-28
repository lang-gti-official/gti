Share the optimizer source MIR through a const owner so checked source consumers can retain one snapshot without another graph copy. Preserve move-only handback when the driver is its sole owner.
