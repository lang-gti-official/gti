from pathlib import Path

site = Path("build/doc")
manifest = (site / ".gti-doc-manifest").read_text().splitlines()
assert manifest[0] == "gti-doc-manifest 1"
assert "index.html" in manifest[1:]
assert all((site / name).is_file() for name in manifest[1:])
html = "\n".join(
    (site / name).read_text() for name in manifest[1:] if name.endswith(".html")
)
assert "documented" in html
assert 'href="javascript:' not in html
assert "<script>alert(1)</script>" not in html
