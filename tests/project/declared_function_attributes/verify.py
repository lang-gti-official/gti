"""Check that declaration-only discovery evaluates earlier constants."""
import json
import subprocess
import sys

output = subprocess.check_output(
    [sys.argv[1], "contracts", "service", "--module", "api",
     "--attribute", "markers:feature::channel"]
)
inventory = json.loads(output)
contracts = {item["name"]: item for item in inventory["functions"]}
assert set(contracts) == {"project", "service_only", "twice"}
attribute = contracts["project"]["attributes"][0]
assert attribute["source"]["file"].endswith("/src/api.gti")
field = attribute["value"]["fields"][0]
assert (field["name"], field["magnitude"], field["width"]) == ("number", 5, 64)
