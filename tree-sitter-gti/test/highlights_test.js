const { spawnSync } = require("node:child_process");
const fs = require("node:fs");
const path = require("node:path");

const root = path.resolve(__dirname, "..");
const executable =
  process.env.TREE_SITTER_CLI ??
  path.join(
    root,
    "node_modules",
    ".bin",
    process.platform === "win32" ? "tree-sitter.cmd" : "tree-sitter",
  );
const fixture = path.join(__dirname, "highlights.gti");
const capturePattern =
  /capture:\s+\d+ - ([^,]+), start: \((\d+), (\d+)\), end: \((\d+), (\d+)\), text: `(.*)$/;

function queryCaptures(name, input = fixture) {
  const query = path.resolve(root, "..", "queries", "gti", `${name}.scm`);
  const result = spawnSync(
    executable,
    ["query", query, input, "--captures"],
    { cwd: root, encoding: "utf8" },
  );

  if (result.status !== 0) {
    process.stderr.write(result.stderr);
    process.stderr.write(result.stdout);
    process.exit(result.status ?? 1);
  }

  const captures = [];
  for (const line of result.stdout.split("\n")) {
    const match = line.match(capturePattern);
    if (match) {
      captures.push({
        name: match[1],
        row: Number(match[2]),
        column: Number(match[3]),
        endRow: Number(match[4]),
        endColumn: Number(match[5]),
        text: match[6].endsWith("`") ? match[6].slice(0, -1) : match[6],
      });
    }
  }
  return captures;
}

const captures = queryCaptures("highlights");
if (!captures.some((capture) => capture.text === "embed_bytes" &&
    capture.name === "function.builtin")) {
  throw new Error("Missing builtin function capture for embed_bytes");
}
const moduleCaptures = queryCaptures("highlights", path.join(__dirname, "modules.gti"));
for (const [text, name] of [
  ["export", "keyword.modifier"], ["module", "keyword.type"],
  ["import", "keyword.import"], ["geometry", "module"], ["math", "module"],
]) {
  if (!moduleCaptures.some((capture) => capture.text === text && capture.name === name)) {
    throw new Error(`Missing module @${name} capture for ${text}`);
  }
}
const lifetimeCaptures = queryCaptures("highlights", path.join(__dirname, "lifetimes.gti"));
for (const [row, text, name] of [
  [0, "lifetime", "keyword.type"], [0, "a", "type.lifetime"],
  [1, "a", "type.lifetime"], [2, "a", "type.lifetime"],
  [3, "_", "type.lifetime"], [4, "static", "type.lifetime"],
  [5, "a", "type.lifetime"], [6, "lifetime", "variable"],
  [7, "static", "type.lifetime"], [8, "for", "keyword.type"],
  [8, "a", "type.lifetime"], [9, "this", "type.lifetime"],
]) {
  if (!lifetimeCaptures.some((capture) =>
    capture.row === row && capture.text === text && capture.name === name)) {
    throw new Error(`Missing lifetime @${name} capture for ${text} on row ${row + 1}`);
  }
}
if (lifetimeCaptures.some((capture) => capture.row === 6 &&
    capture.text === "lifetime" && capture.name === "keyword.type")) {
  throw new Error("Contextual lifetime spelling must remain an ordinary variable");
}
const fixtureLines = fs.readFileSync(fixture, "utf8").split("\n");

function requireCapture(row, text, name) {
  if (
    !captures.some(
      (capture) =>
        capture.row === row && capture.text === text && capture.name === name,
    )
  ) {
    throw new Error(
      `Missing @${name} capture for ${JSON.stringify(text)} on row ${row + 1}`,
    );
  }
}

function requireCaptureCount(row, text, name, count) {
  const actual = captures.filter(
    (capture) =>
      capture.row === row && capture.text === text && capture.name === name,
  ).length;
  if (actual !== count) {
    throw new Error(
      `Expected ${count} @${name} capture(s) for ${JSON.stringify(text)} on row ${row + 1}, found ${actual}`,
    );
  }
}

requireCapture(0, "left", "variable.parameter");
requireCapture(1, "if", "keyword.conditional");
requireCapture(1, "left", "variable");
requireCapture(1, "&&", "operator");
requireCapture(1, "||", "operator");
requireCapture(1, "or", "keyword.operator");
requireCapture(1, "and", "keyword.operator");
requireCapture(2, "return", "keyword.return");
requireCapture(3, "else", "keyword.conditional");
requireCapture(8, "...", "punctuation.special");
requireCapture(9, "for", "keyword.repeat");
requireCapture(10, "values", "variable");
requireCapture(0, "::", "punctuation.delimiter");
requireCapture(0, "<", "punctuation.bracket");
requireCapture(14, "State", "type.definition");
requireCapture(15, "idle", "constant");
requireCapture(16, "running", "constant");
requireCapture(19, "State", "type");
requireCapture(22, "switch", "keyword.conditional");
requireCapture(23, "case", "keyword.conditional");
requireCapture(25, "default", "keyword.conditional");
requireCapture(30, "no_transfer", "attribute");
requireCapture(30, "unsafe_share", "attribute");
requireCapture(185, "c_abi", "attribute");
requireCapture(190, "c_opaque", "attribute");
const nativeArrayRow = fixtureLines.findIndex((line) =>
  line.includes("[[c_array(count)]]"),
);
requireCapture(nativeArrayRow, "c_array", "attribute");
requireCapture(nativeArrayRow, "count", "variable.parameter");
const nativeLinkNameRow = fixtureLines.findIndex((line) =>
  line.includes("[[link_name(\"gti_native_handles\")]]"),
);
requireCapture(nativeLinkNameRow, "link_name", "attribute");
requireCapture(nativeLinkNameRow, '"gti_native_handles"', "string");
const nativeCallbackRow = fixtureLines.findIndex((line) =>
  line.includes("using NativeCallback"),
);
requireCapture(nativeCallbackRow, "NativeCallback", "type.definition");
requireCapture(nativeCallbackRow, "int32_t", "type.builtin");
requireCapture(nativeCallbackRow, "c_string", "type");
requireCapture(nativeCallbackRow, "->", "operator");
const classAliasRow = fixtureLines.findIndex((line) =>
  line.includes("using value_type"),
);
const qualifiedClassAliasRow = fixtureLines.findIndex((line) =>
  line.includes("using HighlightValue"),
);
requireCapture(classAliasRow, "value_type", "type.definition");
requireCapture(classAliasRow, "int32_t", "type.builtin");
requireCapture(qualifiedClassAliasRow, "HighlightValue", "type.definition");
requireCapture(qualifiedClassAliasRow, "AliasHighlight", "module");
requireCapture(qualifiedClassAliasRow, "value_type", "type");
requireCapture(33, "this", "variable.builtin");
requireCapture(33, "self", "variable");
requireCapture(36, "Counter", "type");
requireCapture(36, "counter", "variable");
requireCapture(38, "static", "keyword.modifier");
requireCapture(38, "file_value", "variable");
requireCapture(42, "static", "keyword.modifier");
requireCapture(42, "count", "variable.member");
requireCapture(43, "static", "keyword.modifier");
requireCapture(43, "current", "function.method");
requireCapture(46, "0x20", "number");
requireCapture(46, "0b10", "number");
requireCapture(46, "*", "operator");
requireCapture(48, "uint64_t", "type.builtin");
requireCapture(48, "N", "variable.parameter");
requireCapture(49, "uint64", "type.builtin");
requireCapture(49, "N", "variable.parameter");
requireCapture(51, "interface", "keyword.type");
requireCapture(51, "Renderable", "type.definition");
requireCapture(52, "render", "function.method");
requireCapture(58, "virtual", "keyword.modifier");
requireCapture(61, "Base", "type");
requireCapture(61, "Renderable", "type");
requireCapture(63, "Base", "variable.member");
requireCapture(64, "override", "keyword.modifier");
requireCapture(65, "override", "keyword.modifier");
requireCapture(72, "++", "operator");
requireCapture(84, "for", "keyword.repeat");
requireCapture(84, "value", "variable");
requireCapture(92, "LifecycleValue", "constructor");
requireCapture(92, "&", "operator");
requireCapture(92, "default", "keyword.modifier");
requireCapture(93, "&&", "operator");
requireCapture(93, "delete", "keyword.modifier");
requireCapture(97, "#error", "keyword.directive");
requireCapture(100, "import", "keyword.import");
requireCapture(100, "std", "module");
requireCapture(100, "array", "module");
requireCapture(103, "first", "variable");
requireCapture(103, "second", "variable");
requireCapture(107, "concept", "keyword.type");
// Protocol concept bodies and conformance blocks.
requireCapture(338, "typename", "keyword.type");
requireCapture(338, "measure_type", "type.definition");
requireCapture(341, "for", "keyword.type");
requireCapture(341, "concept", "keyword.type");
requireCapture(107, "sortable", "type.definition");
requireCapture(107, "T", "type.parameter");
requireCapture(107, "totally_ordered", "type");
requireCapture(107, "&&", "operator");
requireCapture(107, "movable", "type");
requireCapture(107, "||", "operator");
requireCapture(107, "copyable", "type");
requireCapture(109, "sortable", "type");
requireCapture(114, "do", "keyword.repeat");
requireCapture(116, "while", "keyword.repeat");
requireCaptureCount(120, "?", "operator", 1);
requireCapture(120, ":", "operator");
requireCapture(120, "condition", "variable");
requireCapture(124, "*=", "operator");
requireCapture(125, "/=", "operator");
requireCapture(126, "%=", "operator");
requireCapture(127, "&=", "operator");
requireCapture(128, "|=", "operator");
requireCapture(129, "^=", "operator");
requireCapture(130, "<<=", "operator");
requireCapture(131, ">>=", "operator");
requireCapture(134, "extern", "keyword.modifier");
requireCapture(134, '"C"', "string");
requireCapture(135, "native_close", "function");
requireCapture(135, "descriptor", "variable.parameter");
requireCapture(139, "native_close", "function.call");
requireCapture(142, "raw", "function");
requireCapture(142, "*", "operator");
requireCapture(142, "writable", "variable.parameter");
requireCapture(142, "const", "keyword.modifier");
requireCapture(142, "readable", "variable.parameter");
requireCapture(143, "unsafe", "keyword");
requireCapture(144, "alias", "variable");
requireCapture(144, "&", "operator");
requireCapture(145, "*", "operator");
requireCapture(146, "->", "operator");
requireCapture(146, "value", "variable.member");
requireCapture(157, "constexpr", "keyword.modifier");
requireCapture(157, "compile_extent", "variable");
requireCapture(183, "double", "type.builtin");
requireCapture(183, "0.1d", "number.float");
requireCapture(161, "constexpr", "keyword.modifier");
requireCapture(161, "count", "variable.member");
requireCapture(162, "constexpr", "keyword.modifier");
requireCapture(162, "deferred", "function.method");
requireCapture(165, "constexpr", "keyword.modifier");
requireCapture(165, "deferred_twice", "function");
requireCapture(168, "constexpr", "keyword.modifier");
requireCapture(175, "compatible", "type.definition");
requireCapture(175, "Left", "type.parameter");
requireCapture(175, "Right", "type.parameter");
requireCapture(175, "same_pair", "type");
requireCapture(178, "requires", "keyword");
requireCapture(178, "input_iterator", "type");
requireCapture(178, "Left", "type.parameter");
requireCapture(179, "&&", "operator");
requireCapture(179, "sentinel_for", "type");
requireCapture(179, "Right", "type.parameter");
requireCapture(179, "Left", "type.parameter");
requireCapture(181, "sizeof", "keyword.operator");
requireCapture(181, "int32_t", "type.builtin");
requireCapture(182, "alignof", "keyword.operator");
requireCapture(182, "const", "keyword.modifier");
requireCapture(182, "*", "operator");
requireCapture(194, "operator", "keyword.operator");
requireCapture(194, "&&", "operator");
requireCapture(202, "union", "keyword.type");
requireCapture(202, "Bits", "type.definition");
requireCapture(203, "integer", "variable.member");
requireCapture(207, "Event", "type.definition");
requireCapture(209, "point", "constant");
requireCapture(209, "x", "variable.parameter");
requireCapture(209, "y", "variable.parameter");
requireCapture(212, "Event", "type");
requireCapture(212, "event", "variable.parameter");
requireCapture(226, "upcast", "function.method.call");
requireCapture(226, "Base", "type");

const constructorGenericRow = fixtureLines.findIndex((line) =>
  line.includes("HighlightText<Iterator>"),
);
const constructorRequiresRow = fixtureLines.findIndex((line) =>
  line.includes("requires std::input_iterator<Iterator>"),
);
const constructorClosedRequirementRow = fixtureLines.findIndex((line) =>
  line.includes("std::dereferences_to<Iterator, char>"),
);
requireCapture(constructorGenericRow, "HighlightText", "constructor");
requireCapture(constructorGenericRow, "Iterator", "type.parameter");
requireCapture(constructorRequiresRow, "requires", "keyword");
requireCapture(constructorRequiresRow, "input_iterator", "type");
requireCapture(constructorRequiresRow, "Iterator", "type.parameter");
requireCapture(constructorClosedRequirementRow, "dereferences_to", "type");
requireCapture(constructorClosedRequirementRow, "Iterator", "type.parameter");
requireCapture(constructorClosedRequirementRow, "char", "type.builtin");

const defineFlagRow = fixtureLines.findIndex(
  (line) => line === "#define HIGHLIGHT_FLAG",
);
const definedFlagRow = fixtureLines.findIndex((line) =>
  line.includes("defined(HIGHLIGHT_FLAG)"),
);
const undefFlagRow = fixtureLines.findIndex(
  (line) => line === "#undef HIGHLIGHT_FLAG",
);
const ifdefFlagRow = fixtureLines.findIndex(
  (line) => line === "#ifdef HIGHLIGHT_FLAG",
);
const ifndefFlagRow = fixtureLines.findIndex(
  (line) => line === "#ifndef HIGHLIGHT_FLAG",
);
requireCapture(defineFlagRow, "#define", "keyword.directive.define");
requireCapture(defineFlagRow, "HIGHLIGHT_FLAG", "constant.macro");
requireCapture(definedFlagRow, "#if", "keyword.directive");
requireCapture(definedFlagRow, "defined", "function.macro");
requireCapture(definedFlagRow, "HIGHLIGHT_FLAG", "constant.macro");
requireCapture(undefFlagRow, "#undef", "keyword.directive");
requireCapture(undefFlagRow, "HIGHLIGHT_FLAG", "constant.macro");
requireCapture(ifdefFlagRow, "HIGHLIGHT_FLAG", "constant.macro");
requireCapture(ifndefFlagRow, "HIGHLIGHT_FLAG", "constant.macro");

const expectedPropagationRow = fixtureLines.findIndex((line) =>
  line.includes("return ?result;"),
);
requireCaptureCount(expectedPropagationRow, "?", "operator", 1);
const sourceExpectedRow = fixtureLines.findIndex((line) =>
  line.includes("source_result_highlight()"),
);
requireCapture(sourceExpectedRow, "expected", "type");
requireCaptureCount(sourceExpectedRow, "expected", "type.builtin", 0);
requireCapture(sourceExpectedRow + 1, "unexpected", "function.call");
requireCaptureCount(sourceExpectedRow + 1, "unexpected", "keyword", 0);

const groupedFieldRow = fixtureLines.findIndex((line) =>
  line.includes("grouped_value"),
);
requireCapture(groupedFieldRow - 1, "mut", "keyword.modifier");
requireCapture(groupedFieldRow, "grouped_value", "variable.member");

const blockCommentFixture = path.join(__dirname, "block_comments.gti");
const blockCommentCaptures = queryCaptures(
  "highlights",
  blockCommentFixture,
);
if (
  !blockCommentCaptures.some(
    (capture) =>
      capture.name === "comment" &&
      capture.row === 0 &&
      capture.endRow === 0 &&
      capture.endColumn === 4,
  ) ||
  !blockCommentCaptures.some(
    (capture) =>
      capture.name === "comment" &&
      capture.row === 1 &&
      capture.endRow === 3 &&
      capture.endColumn === 3,
  )
) {
  throw new Error("Missing @comment captures for block comment ranges");
}

const reservedFixture = path.join(__dirname, "reserved_identifiers.gti");
const reservedCaptures = queryCaptures("highlights", reservedFixture);
const tokenHeader = fs.readFileSync(
  path.resolve(root, "..", "include", "gti", "token.h"),
  "utf8",
);
const reservedBlock = tokenHeader.match(
  /cppReservedIdentifiers\[\]\{([\s\S]*?)\n\};/,
);
if (!reservedBlock) {
  throw new Error("Unable to read cppReservedIdentifiers from token.h");
}
const reservedSpellings = [
  ...reservedBlock[1].matchAll(/"([^"]+)"/g),
].map((match) => match[1]);
reservedSpellings.push("delete");
const reservedLines = fs
  .readFileSync(reservedFixture, "utf8")
  .trim()
  .split("\n");
if (reservedLines.length !== reservedSpellings.length) {
  throw new Error("Reserved-identifier fixture is out of sync with token.h");
}
for (const [row, spelling] of reservedSpellings.entries()) {
  if (reservedLines[row] !== `int ${spelling} = 1;`) {
    throw new Error(`Missing reserved fixture line for ${JSON.stringify(spelling)}`);
  }
  if (
    !reservedCaptures.some(
      (capture) =>
        capture.row === row &&
        capture.text === spelling &&
        capture.name === "keyword",
    )
  ) {
    throw new Error(
      `Missing @keyword capture for reserved identifier ${JSON.stringify(spelling)}`,
    );
  }
}

const localCaptures = queryCaptures("locals");
function requireLocalCapture(row, text, name) {
  if (
    !localCaptures.some(
      (capture) =>
        capture.row === row && capture.text === text && capture.name === name,
    )
  ) {
    throw new Error(
      `Missing @${name} locals capture for ${JSON.stringify(text)} on row ${row + 1}`,
    );
  }
}

requireLocalCapture(0, "maximum", "local.definition.function");
requireLocalCapture(0, "left", "local.definition.parameter");
requireLocalCapture(1, "left", "local.reference");
requireLocalCapture(9, "index", "local.definition.var");
requireLocalCapture(30, "Counter", "local.definition.type");
requireLocalCapture(31, "value", "local.definition.field");
requireLocalCapture(38, "file_value", "local.definition.var");
requireLocalCapture(42, "count", "local.definition.field");
requireLocalCapture(48, "N", "local.definition.parameter");
requireLocalCapture(49, "N", "local.definition.parameter");
requireLocalCapture(51, "Renderable", "local.definition.type");
requireLocalCapture(61, "Sprite", "local.definition.type");
requireLocalCapture(84, "value", "local.definition.var");
requireLocalCapture(85, "value", "local.reference");
requireLocalCapture(92, "other", "local.definition.parameter");
requireLocalCapture(93, "other", "local.definition.parameter");
requireLocalCapture(103, "first", "local.definition.var");
requireLocalCapture(202, "Bits", "local.definition.type");
requireLocalCapture(203, "integer", "local.definition.field");
requireLocalCapture(207, "Event", "local.definition.type");
requireLocalCapture(209, "x", "local.definition.parameter");
requireLocalCapture(209, "y", "local.definition.parameter");
requireLocalCapture(103, "second", "local.definition.var");
requireLocalCapture(104, "first", "local.reference");
requireLocalCapture(107, "sortable", "local.definition.type");
requireLocalCapture(107, "T", "local.definition.type");
requireLocalCapture(107, "T", "local.reference");
requireLocalCapture(119, "condition", "local.definition.parameter");
requireLocalCapture(120, "condition", "local.reference");
requireLocalCapture(135, "native_close", "local.definition.function");
requireLocalCapture(135, "descriptor", "local.definition.parameter");
requireLocalCapture(142, "writable", "local.definition.parameter");
requireLocalCapture(142, "readable", "local.definition.parameter");
requireLocalCapture(144, "alias", "local.definition.var");
requireLocalCapture(144, "writable", "local.reference");
requireLocalCapture(145, "alias", "local.reference");
requireLocalCapture(157, "compile_extent", "local.definition.var");
requireLocalCapture(161, "count", "local.definition.field");
requireLocalCapture(162, "deferred", "local.definition.method");
requireLocalCapture(165, "deferred_twice", "local.definition.function");
requireLocalCapture(175, "compatible", "local.definition.type");
requireLocalCapture(175, "Left", "local.definition.type");
requireLocalCapture(175, "Right", "local.definition.type");
requireLocalCapture(177, "constrain", "local.definition.function");
requireLocalCapture(classAliasRow, "value_type", "local.definition.type");
requireLocalCapture(
  qualifiedClassAliasRow,
  "HighlightValue",
  "local.definition.type",
);

const highlightLines = fs.readFileSync(fixture, "utf8").split("\n");
const moveCaptureRow = highlightLines.indexOf(
  "  auto operation = [owned = std::move(value)]() -> int { return owned; };",
);
if (moveCaptureRow < 0) {
  throw new Error("Missing owned move-capture fixture line");
}
requireCapture(moveCaptureRow, "owned", "variable");
requireCapture(moveCaptureRow, "move", "function.call");
requireLocalCapture(moveCaptureRow, "owned", "local.definition.var");
requireLocalCapture(moveCaptureRow, "value", "local.reference");
requireLocalCapture(moveCaptureRow, "owned", "local.reference");

const staticAssertLine =
  'static_assert(scalar_layout == uint64_t(4), "scalar layout");';
const staticAssertRow = highlightLines.indexOf(staticAssertLine);
if (staticAssertRow < 0) {
  throw new Error("Missing static_assert fixture line");
}
requireCapture(staticAssertRow, "static_assert", "keyword");
requireCapture(staticAssertRow, "scalar_layout", "variable");
requireCapture(staticAssertRow, "uint64_t", "type.builtin");
requireCapture(staticAssertRow, '"scalar layout"', "string");
requireLocalCapture(staticAssertRow, "scalar_layout", "local.reference");

const foldLine = "  (consume(values), ...);";
const foldRow = highlightLines.indexOf(foldLine);
if (foldRow < 0) {
  throw new Error("Missing bounded pack-fold fixture line");
}
requireCapture(foldRow, "consume", "function.call");
requireCapture(foldRow, "values", "variable");
requireCapture(foldRow, "...", "punctuation.special");
requireLocalCapture(foldRow, "values", "local.reference");

const exactSpecializationLine = "class demo::Value<int32_t> {};";
const exactSpecializationRow = highlightLines.indexOf(exactSpecializationLine);
if (exactSpecializationRow < 0) {
  throw new Error("Missing exact class-specialization fixture line");
}
requireCapture(exactSpecializationRow, "demo", "module");
requireCapture(exactSpecializationRow, "Value", "type.definition");
requireLocalCapture(
  exactSpecializationRow,
  "Value",
  "local.definition.type",
);

const rainbowCaptures = queryCaptures("rainbow-delimiters");

function requireRainbowDelimiter(lineText, token, occurrence = 1) {
  const source = require("node:fs").readFileSync(fixture, "utf8");
  const lines = source.split("\n");
  const row = lines.indexOf(lineText);
  if (row < 0) {
    throw new Error(`Missing rainbow-delimiters fixture line: ${lineText}`);
  }

  let column = -1;
  let searchFrom = 0;
  for (let index = 0; index < occurrence; ++index) {
    column = lineText.indexOf(token, searchFrom);
    if (column < 0) {
      throw new Error(
        `Missing occurrence ${occurrence} of ${JSON.stringify(token)} on row ${row + 1}`,
      );
    }
    searchFrom = column + token.length;
  }

  if (
    !rainbowCaptures.some(
      (capture) =>
        capture.row === row &&
        capture.column === column &&
        capture.text === token &&
        capture.name === "delimiter",
    )
  ) {
    throw new Error(
      `Missing @delimiter capture for ${JSON.stringify(token)} on row ${row + 1}`,
    );
  }
}

requireRainbowDelimiter('@compiler_constraint("smoke")', "(");
requireRainbowDelimiter("concept compiler_only<T>;", "<");
requireRainbowDelimiter(
  "concept compatible<Left, Right> = std::same_pair<Left, Right>;",
  "<",
  2,
);
requireRainbowDelimiter(
  "concept sortable<T> = std::totally_ordered<T> && std::movable<T> || std::copyable<T>;",
  "<",
  2,
);
requireRainbowDelimiter("  auto [first, second] = value;", "[");
requireRainbowDelimiter("  [[discard]] choose_lower<int>(1, 2);", "[[");
requireRainbowDelimiter(
  "[[no_transfer, unsafe_share]] class Counter {",
  "[[",
);
requireRainbowDelimiter("[[c_abi]] struct NativePoint {", "[[");
requireRainbowDelimiter("[[c_opaque]] struct NativeHandle;", "[[");
requireRainbowDelimiter(
  '  [[c_array(count)]] [[link_name("gti_native_handles")]] NativeHandle** native_handles(int32_t* count);',
  "[[",
);
requireRainbowDelimiter(
  '  [[c_array(count)]] [[link_name("gti_native_handles")]] NativeHandle** native_handles(int32_t* count);',
  "(",
);
requireRainbowDelimiter(
  '  [[c_array(count)]] [[link_name("gti_native_handles")]] NativeHandle** native_handles(int32_t* count);',
  "[[",
  2,
);
requireRainbowDelimiter(
  '  [[c_array(count)]] [[link_name("gti_native_handles")]] NativeHandle** native_handles(int32_t* count);',
  "(",
  2,
);
requireRainbowDelimiter(
  "constexpr uint64_t scalar_layout = sizeof(int32_t);",
  "(",
);
requireRainbowDelimiter(foldLine, "(");
requireRainbowDelimiter(exactSpecializationLine, "<");
requireRainbowDelimiter(staticAssertLine, "(");

for (const spelling of ["+", "~", "+=", "--"]) {
  const row = fixtureLines.findIndex((line) =>
    line.includes(`operator${spelling}(`),
  );
  requireCapture(row, "operator", "keyword.operator");
  requireCapture(row, spelling, "operator");
}

const defaultedConstructorRow = fixtureLines.findIndex((line) =>
  line.includes("DefaultedLifecycleHighlight() = default"),
);
const defaultedDestructorRow = fixtureLines.findIndex((line) =>
  line.includes("~DefaultedLifecycleHighlight() = default"),
);
requireCapture(
  defaultedConstructorRow,
  "DefaultedLifecycleHighlight",
  "constructor",
);
requireCapture(defaultedConstructorRow, "default", "keyword.modifier");
requireCapture(
  defaultedDestructorRow,
  "DefaultedLifecycleHighlight",
  "constructor",
);
requireCapture(defaultedDestructorRow, "default", "keyword.modifier");

const constexprConstructorRow = fixtureLines.findIndex((line) =>
  line.includes("constexpr ConstexprPointHighlight("),
);
requireCapture(
  constexprConstructorRow,
  "constexpr",
  "keyword.modifier",
);
requireCapture(
  constexprConstructorRow,
  "ConstexprPointHighlight",
  "constructor",
);
requireCapture(
  constexprConstructorRow,
  "initial",
  "variable.parameter",
);

const explicitValueRow = fixtureLines.findIndex((line) =>
  line.includes("selected_extent_highlight<4>()"),
);
requireCapture(
  explicitValueRow,
  "selected_extent_highlight",
  "function.call",
);
requireCapture(explicitValueRow, "4", "number");
requireCapture(explicitValueRow, "<", "punctuation.bracket");

const defaultValueRow = fixtureLines.findIndex((line) =>
  line.includes("default_extent_highlight<uint64_t N = 3"),
);
requireCapture(defaultValueRow, "default_extent_highlight", "function");
requireCapture(defaultValueRow, "N", "variable.parameter");
requireCapture(defaultValueRow, "3", "number");
requireCapture(defaultValueRow, "<", "punctuation.bracket");

const unsafeFunctionRow = fixtureLines.findIndex((line) =>
  line.includes("unsafe void retain_context_highlight"),
);
requireCapture(unsafeFunctionRow, "unsafe", "keyword");
requireCaptureCount(unsafeFunctionRow, "unsafe", "attribute", 0);
requireCapture(unsafeFunctionRow, "retain_context_highlight", "function");

const functionContractRow = fixtureLines.findIndex((line) =>
  line.includes("void terminal_highlight"),
);
requireCapture(functionContractRow, "noreturn", "attribute");
requireCapture(functionContractRow, "track_caller", "attribute");
requireCapture(fixtureLines.findIndex((line) => line.includes("optional_highlight")), "discardable", "attribute");
requireCapture(functionContractRow, "terminal_highlight", "function");
const macroRow = fixtureLines.findIndex((line) =>
  line.includes("#macro macro_highlight"),
);
requireCapture(macroRow, "#macro", "keyword.type");
requireCapture(macroRow, "macro_highlight", "function.macro");
requireCapture(macroRow, "track_caller", "attribute");
requireCapture(macroRow, "condition", "variable.parameter");
requireCapture(macroRow, "Args", "type.parameter");
requireLocalCapture(macroRow, "macro_highlight", "local.definition.function");
const macroValueRow = fixtureLines.findIndex((line) =>
  line.includes("#macro int macro_value_highlight"),
);
requireCapture(macroValueRow, "#macro", "keyword.type");
requireCapture(macroValueRow, "int", "type.builtin");
requireCapture(macroValueRow, "macro_value_highlight", "function.macro");
requireCapture(macroValueRow, "track_caller", "attribute");
requireLocalCapture(macroValueRow, "macro_value_highlight", "local.definition.function");

const borrowOriginRow = fixtureLines.findIndex((line) =>
  line.includes("borrow_highlight<lifetime a>"),
);
requireCaptureCount(borrowOriginRow, "owner", "variable.parameter", 1);

const memberRequirementRow = fixtureLines.findIndex((line) =>
  line.includes("requires(T& item)"),
);
requireCapture(memberRequirementRow, "requires", "keyword");
requireCaptureCount(memberRequirementRow, "item", "variable.parameter", 2);
requireCapture(memberRequirementRow, "snapshot", "function.method");
requireCapture(memberRequirementRow, "->", "operator");
const predicateRequirementRow = fixtureLines.findIndex((line) =>
  line.includes("concept integer_highlight"),
);
requireCapture(predicateRequirementRow, "is_integral", "function.call");
const operatorRequirementRow = fixtureLines.findIndex((line) =>
  line.includes("concept sum_highlight"),
);
requireCapture(operatorRequirementRow, "left", "variable.parameter");
requireCapture(operatorRequirementRow, "right", "variable.parameter");
requireCapture(operatorRequirementRow, "+", "operator");

const namespacePathRow = fixtureLines.findIndex((line) =>
  line.includes("namespace qualified_outer::"),
);
for (const component of ["qualified_outer", "qualified_inner", "qualified_leaf"]) {
  requireCapture(namespacePathRow, component, "module");
}

const specializedTypeRow = fixtureLines.findIndex((line) =>
  line.includes("using SpecializedHighlight"),
);
requireCaptureCount(specializedTypeRow, "Box", "type", 2);
requireCapture(specializedTypeRow, "nested", "type");
requireCapture(specializedTypeRow, "value_type", "type");

const nestedOwnerRow = fixtureLines.findIndex((line) =>
  line.includes("struct NestedOwnerHighlight"),
);
const nestedChildRow = fixtureLines.findIndex((line) =>
  line.includes("class NestedChildHighlight"),
);
const nestedTypeRow = fixtureLines.findIndex((line) =>
  line.includes("nested_type_highlight"),
);
requireCapture(nestedOwnerRow, "NestedOwnerHighlight", "type.definition");
requireCapture(nestedChildRow, "NestedChildHighlight", "type.definition");
requireCapture(nestedTypeRow, "NestedChildHighlight", "type");
const implicitRow = fixtureLines.findIndex((line) =>
  line.includes("implicit ImplicitHighlight"),
);
requireCapture(implicitRow, "implicit", "keyword.modifier");
const conversionRow = fixtureLines.findIndex((line) =>
  line.includes("implicit operator int"),
);
requireCapture(conversionRow, "implicit", "keyword.modifier");
requireCapture(conversionRow, "operator", "keyword.operator");

const protectedRow = fixtureLines.findIndex((line) =>
  line.includes("class ProtectedHighlight"),
);
requireCapture(protectedRow, "protected", "keyword.modifier");

const testAttributeRow = fixtureLines.findIndex((line) =>
  line.includes("[[test]] void annotated_test_highlight"),
);
requireCapture(testAttributeRow, "test", "attribute");
requireCapture(testAttributeRow, "annotated_test_highlight", "function");

const foreignVariableRow = fixtureLines.findIndex((line) =>
  line.includes("mut c_int foreign_counter_highlight;"),
);
requireCapture(foreignVariableRow, "foreign_counter_highlight", "variable");
requireCapture(foreignVariableRow, "mut", "keyword.modifier");
requireCapture(foreignVariableRow, "link_name", "attribute");

const conceptExplanationRow = fixtureLines.findIndex((line) =>
  line.includes("concept explained_highlight"),
);
requireCapture(conceptExplanationRow, "unsatisfied", "attribute");
requireCapture(conceptExplanationRow, '"A gauge reads."', "string");
requireCapture(conceptExplanationRow, "explained_highlight", "type.definition");

const threadLocalRow = fixtureLines.findIndex((line) =>
  line.includes("thread_counter_highlight = 0"),
);
requireCapture(threadLocalRow, "thread_local", "keyword.modifier");
requireCapture(threadLocalRow, "thread_counter_highlight", "variable");

process.stdout.write(
  "GTI Tree-sitter highlight, locals, and rainbow captures passed.\n",
);

for (const method of ["generic_owner_highlight", "generic_member_highlight"]) {
  const row = fixtureLines.findIndex((line) => line.includes(`::${method}`));
  requireCapture(row, method, "function.method");
  requireLocalCapture(row, method, "local.definition.method");
  if (captures.some((capture) => capture.row === row && capture.text === method && capture.name === "constant")) {
    throw new Error(`method ${method} must not be classified as a constant`);
  }
}

const immediateFunctionRow = fixtureLines.findIndex((line) =>
  line.includes("consteval int immediate_highlight("),
);
requireCapture(immediateFunctionRow, "consteval", "keyword.modifier");
requireCapture(immediateFunctionRow, "immediate_highlight", "function");
const immediateConstructorRow = fixtureLines.findIndex((line) =>
  line.includes("implicit consteval ImmediatePortHighlight("),
);
requireCapture(immediateConstructorRow, "implicit", "keyword.modifier");
requireCapture(immediateConstructorRow, "consteval", "keyword.modifier");
requireCapture(immediateConstructorRow, "ImmediatePortHighlight", "constructor");
const immediateConversionRow = fixtureLines.findIndex((line) =>
  line.includes("consteval operator int()"),
);
requireCapture(immediateConversionRow, "consteval", "keyword.modifier");

// Angle applications in Boolean expressions name concepts; explicit calls keep
// the function capture. Both use the same type-argument highlighting as clauses.
const conceptConditionCaptures = queryCaptures(
  "highlights", path.join(__dirname, "concept_conditions.gti"));
for (const [text, name] of [["sized", "type"], ["integral", "type"], ["invoke", "function.call"]]) {
  if (!conceptConditionCaptures.some((capture) => capture.text === text && capture.name === name && capture.row === (text === "invoke" ? 2 : 1))) {
    throw new Error(`Missing concept-condition @${name} capture for ${text}`);
  }
}

for (const spelling of ["macro_highlight!(", "policy::macro_highlight<int>!(", "html!({"]) {
  const row = fixtureLines.findIndex((line) => line.includes(spelling));
  requireCapture(row, spelling.startsWith("html") ? "html" : "macro_highlight", "function.macro");
}

const codegenRow = fixtureLines.findIndex((line) => line.includes("int hinted_highlight"));
requireCapture(codegenRow, "inline", "attribute");
requireCapture(codegenRow, "cold", "attribute");
requireCapture(fixtureLines.findIndex((line) => line.includes("int boundary_highlight")), "noinline", "attribute");

// Draft RFC 0015 keywords: the declaration specifier and the prefix operator.
const asyncRow = fixtureLines.findIndex((line) => line.includes("int32_t awaited_highlight"));
requireCapture(asyncRow, "async", "keyword.coroutine");
requireCapture(asyncRow, "await", "keyword.coroutine");
requireCapture(asyncRow, "awaited_highlight", "function");
// A later path segment spelled `async` is a namespace name, not the keyword.
const asyncPathRow = fixtureLines.findIndex((line) => line.includes("async_path_highlight"));
requireCaptureCount(asyncPathRow, "async", "keyword.coroutine", 1);
requireCaptureCount(asyncPathRow, "async", "module", 1);
