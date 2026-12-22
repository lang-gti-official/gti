from pathlib import Path

# Fill the 256-entry local cache with tiny distinct calls, then add one more.
lines = ["import \"identity.gti\";", "int main() {", "  mut int total = 0;"]
lines.extend(f"  total += unchanged!({{{value}}});" for value in range(257))
lines.extend(["  return total % 100 + 0;", "}"])
Path("main.gti").write_text("\n".join(lines) + "\n")
