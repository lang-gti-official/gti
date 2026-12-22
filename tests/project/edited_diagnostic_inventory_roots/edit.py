from pathlib import Path
import sys

source = Path("src/main.gti")
text = source.read_text()
formation = """  auto slot = std::upcast_unique<Slot, Names<int>>(std::make_unique<Names<int>>());
  return slot->kind();"""
assert text.count(formation) == 2
# live_root is first; diagnostic_root forms the same specialization but is never called.
copies = {"remove-live": 1, "remove-both": 2}[sys.argv[1]]
text = text.replace(formation, "  return 0;", copies)
old_probe = "int probe() { return 0; }"
assert text.count(old_probe) == 1
source.write_text(text.replace(old_probe, """int probe() {
  mut Slots slots{};
  mut Pass pass{slots};
  bool empty = pass.check();
  pass.commit();
  return empty ? 7 : 9;
}"""))
