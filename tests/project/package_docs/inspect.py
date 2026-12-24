from html.parser import HTMLParser
from os.path import dirname, join, normpath
from pathlib import Path
from urllib.parse import unquote, urlsplit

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

# Every item has its own page, reachable from a sidebar on every page.
pages = {name for name in manifest[1:] if name.endswith(".html")}
assert "package-docs/struct.Widget.html" in pages
assert "package-docs/fn.make.html" in pages
assert "package-docs/module.docs.html" in pages
assert "package-docs/extra/struct.Widget.html" in pages
assert all("<nav" in (site / name).read_text() for name in pages)


class Page(HTMLParser):
    def __init__(self, name):
        super().__init__()
        self.ids, self.links = set(), []
        self.feed((site / name).read_text())

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if "id" in attrs:
            assert attrs["id"] not in self.ids, attrs["id"]
            self.ids.add(attrs["id"])
        self.links += [attrs[key] for key in ("href", "src") if attrs.get(key)]


parsed = {name: Page(name) for name in pages}
for name, page in parsed.items():
    for link in page.links:
        if urlsplit(link).scheme:
            continue
        path, _, fragment = link.partition("#")
        target = normpath(join(dirname(name), unquote(path))) if path else name
        assert target in manifest[1:], (name, link)
        if fragment and target in parsed:
            assert unquote(fragment) in parsed[target].ids, (name, link)
