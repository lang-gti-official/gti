from pathlib import Path

trace = Path("query-inputs.log").read_text()
rows = [entry.splitlines() for entry in trace.split("\nend\n") if entry]
checks = [row for row in rows if row[0].startswith('query check "multiply" ')]
assert any(
    'lookup "choose"' in row
    and any(item.startswith("evaluate ") and item.endswith(' "factor"') for item in row)
    and any(item.startswith("class ") and item.endswith(' "Record"') for item in row)
    for row in checks
), "multiply should observe the overload name, constexpr definition, and record"
assert any(row[0].startswith('query hir "multiply" ') for row in rows)
