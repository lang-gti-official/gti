from pathlib import Path

html = Path("reference.html").read_text()
assert '<input id="search"' in html
assert "documented" in html
assert 'href="#decl-' in html
assert "<strong>documented</strong>" in html
assert 'href="javascript:' not in html
assert "<script>alert(1)</script>" not in html
assert "&lt;script&gt;alert(1)&lt;/script&gt;" in html
assert "<ul>" in html
assert "<pre><code>" in html
assert "Ambiguous Widget remains plain text." in html
