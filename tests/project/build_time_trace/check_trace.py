import json
import sys
from pathlib import Path

events = json.loads(Path(sys.argv[1]).read_text())["traceEvents"]
names = {event["name"] for event in events if event.get("ph") == "X"}
base = {
    "gti-build-project",
    "gti-build-project-resolution",
    "gti-build-target",
    "gti-build-executable",
    "gti-build-source-inputs",
    "gti-build-cache-validation",
    "gti-build-native-identity",
    "gti-build-native-inputs-identity",
}
assert base <= names, sorted(base - names)
if sys.argv[2] == "checked":
    assert "region-check" in names
if sys.argv[2] != "warm":
    cold = {"gti-build-frontend-backend", "gti-parse", "gti-semantics",
            "gti-hir-lowering", "gti-mir-lowering", "llvm-codegen",
            "gti-build-native-link", "mir-borrow-contracts"}
    assert cold <= names, sorted(cold - names)
else:
    assert "gti-build-frontend-backend" not in names
