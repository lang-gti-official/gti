"""Run on a disposable device fixture prepared by the declaration CTest."""
import os
import pathlib

from exercise import build, invoke, run


def operations(app):
    # Exercise the same GTI macro executor as the positive cases. Splice bad
    # operations into one batch so registration and contract identity stay fixed.
    generator = app.parent / "codegen/src/generator.gti"
    text = generator.read_text()
    start = text.index('    output = std::syntax::join(output, std::syntax::identifier("provide"')
    end = text.index("  } else if", start)
    provider = text[start:end]
    comma = '    output = std::syntax::join(output, std::syntax::punctuation(",", at));\n'

    def add(decl):
        return f'''    output = std::syntax::join(output, std::syntax::identifier("add", at));
    output = std::syntax::join(output, std::syntax::punctuation("(", at));
    output = std::syntax::join(output, std::syntax::string_literal("{decl}", at));
    output = std::syntax::join(output, std::syntax::punctuation(")", at));
'''

    for batch in [
        "", provider + comma + provider,
        provider.replace("body.view()", '"async int read_temperature() { return 0; }"'),
        provider.replace("body.view()", '"{ return sample_driver(); }"'),
        provider + comma + add("export int& leak() { int n = 1; return n; }"),
        provider + comma + add("export int sample() { return 3; }"),
        provider + comma + add("export int sample_driver() { return 3; }"),
        provider + comma + add("[[device::channel(9)]] export int nested() { return 1; }"),
        provider + comma + add("import hidden;"),
        provider + comma + add("export int broken() { return unknown_name(); }"),
    ]:
        generator.write_text(text[:start] + batch + text[end:])
        log = invoke(app, "build", "simulator", error="error[")
        assert "sensors.gti:" in log and "generator.gti:" in log, (batch, log)
    generator.write_text(text)
    assert run(build(app, "simulator")) == b"19\n"


def selection_and_inputs(app):
    source = app / "src/sensors.gti"
    manifest = app / "gti.toml"
    generator = app.parent / "codegen/src/generator.gti"
    written, registration, implementation = (
        source.read_text(), manifest.read_text(), generator.read_text()
    )
    definition = "export int read_temperature() { return sample_driver(); }"
    prototype = "export int read_temperature();\n"
    assert definition in written
    source.write_text(written.replace(definition, prototype + definition))
    assert run(build(app, "simulator")) == b"19\n"
    invoke(app, "check", "hardware")

    manifest.write_text(registration.replace(', provide = ["simulator"]', ''))
    start = implementation.index("    auto reading =")
    end = implementation.index("  } else if", start)
    generator.write_text(implementation[:start] + implementation[end:])
    # A separate definition must leave the destination together with its
    # marked interface, even when no generator can provide it.
    source.write_text(written.replace(definition, prototype +
                                     "export int read_temperature() { return 31; }"))
    log = invoke(app, "check", "simulator", error="read_temperature")
    assert "sensors.gti:" in log, log

    addition = '''    output = std::syntax::join(output, std::syntax::identifier("add", at));
    output = std::syntax::join(output, std::syntax::punctuation("(", at));
    output = std::syntax::join(output, std::syntax::string_literal("export int read_temperature() { return 99; }", at));
    output = std::syntax::join(output, std::syntax::punctuation(")", at));
'''
    generator.write_text(implementation[:start] + addition + implementation[end:])
    invoke(app, "check", "simulator", error="A registered provider is required")

    source.write_text(written)
    manifest.write_text(registration)
    read = 'std::macro::definition().read("temperature.txt")'
    assert read in implementation
    for path in ["src/sensors.gti", "source-alias.txt"]:
        if path.endswith(".txt"):
            if os.name == "nt":
                continue
            (app / path).symlink_to("src/sensors.gti")
        generator.write_text(implementation.replace(
            read, f'std::macro::caller().read("{path}")'
        ))
        invoke(app, "check", "simulator", error="cannot read GTI source")
    generator.write_text(implementation)


if __name__ == "__main__":
    operations(pathlib.Path("app"))
    selection_and_inputs(pathlib.Path("app"))
