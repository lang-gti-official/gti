A long-running compiler process, such as the language server or a test
runner, no longer reports an occasional internal compiler error ("loan is used
after its borrow has ended") for a valid or correctly rejected program. Loan
liveness could reuse the statement index of an earlier function whose memory a
later function happened to occupy.
