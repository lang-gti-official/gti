from pathlib import Path
import sys

if sys.argv[1] == "setup":
    calls = []
    imports = []
    for i in range(8):
        name = f"src{i}"
        private = (
            "[[noinline]] T extra<T>(T value) { return value; }\n" if i == 0 else ""
        )
        expression = f"plain{i}(v)"
        if i == 0:
            # Demand two distinct instances of the same source declaration.
            expression = f"int(plain{i}(uint64_t(v))) - v + " + expression
        verify = ""
        if i == 7:
            private += """
interface Operation { int run(int value); };
class Up : public Operation {
public:
    Up() = default;
    int run(int value) override { return value + 1; }
};
class Down : public Operation {
public:
    Down() = default;
    int run(int value) override { return value - 1; }
};
int dispatch(Operation& operation, int value) { return operation.run(value); }
"""
            verify = (
                "Up up{}; Down down{}; "
                "if (dispatch(up, v) != v + 1 || dispatch(down, v) != v - 1) { return 99; } "
            )
        Path(f"{name}.gti").write_text(
            f"export module {name};\n"
            + private
            + f"[[noinline]] T plain{i}<T>(T value) {{ return value; }}\n"
            + f"export [[noinline]] int wrapper{i}(int v) {{ {verify}return {expression}; }}\n"
        )
        calls.append(f"wrapper{i}(1)")
        imports.append(f'import "{name}.gti";\n')
    Path("main.gti").write_text(
        "".join(imports)
        + 'extern "C" { [[link_name("app_codegen_0")]] c_int native_bump(c_int x); }\n'
        + "int main() { return int(native_bump(c_int("
        + " + ".join(calls)
        + "))); }\n"
    )
elif sys.argv[1] == "edit":
    source = Path("src0.gti")
    text = source.read_text()
    assert text.count("plain0(v)") == 1
    text = text.replace("plain0(v)", "plain0(extra(v))")
    # A change outside functions compiles the whole program.
    source.write_text(text + "constexpr int revision = 1;\n")
