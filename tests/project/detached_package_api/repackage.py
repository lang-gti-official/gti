"""Give a semantically identical package a new archive identity and no local receipt."""
from hashlib import sha256
from pathlib import Path

artifact = Path("forms.gtilib")
data = artifact.read_bytes()
payload, checksum = data[:-64], data[-64:]
assert sha256(payload).hexdigest().encode() == checksum
comment = b"// Package interface comment A."
assert payload.count(comment) == 1
payload = payload.replace(comment, b"// Package interface comment B.")
artifact.write_bytes(payload + sha256(payload).hexdigest().encode())
