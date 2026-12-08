import json
from pathlib import Path

# Nested constexpr work (such as type traits) gets its own lowering. Count
# only the direct lowerings of the macro, independent of their duration.
events = json.loads(Path("trace.json").read_text())["traceEvents"]
calls = [e for e in events if e.get("ph") == "X" and e["name"] == "constexpr-staged-mir"]


def contains(call, phase):
    return (
        call["tid"] == phase["tid"]
        and call["ts"] <= phase["ts"]
        and phase["ts"] + phase["dur"] <= call["ts"] + call["dur"]
    )


count = 0
for event in events:
    if event.get("ph") != "X" or event["name"] != "constexpr-staged-mir-lower":
        continue
    owner = min((e for e in calls if contains(e, event)), key=lambda e: e["dur"])
    if owner.get("args", {}).get("detail") == "first args=0":
        count += 1
assert count == 1, f"expected one complete macro lowering, saw {count}"
