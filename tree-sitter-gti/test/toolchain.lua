-- Run against a disposable gtiup-selected prefix from the repository root:
-- nvim --headless -u NONE -i NONE -l tree-sitter-gti/test/toolchain.lua installed
-- Repeat with legacy (no queries) or incomplete (a missing language directory).
if vim.fn.has("nvim-0.11") == 0 then return end
local mode = assert(arg[1])
assert(mode == "installed" or mode == "legacy" or mode == "incomplete")
vim.opt.runtimepath:prepend(vim.fn.getcwd())
vim.g.gti_toolchain = "gtiup"
local toolchain = require("gti.toolchain")
local ts = vim.treesitter
local parser = assert(toolchain.parser())
local dir = vim.fs.dirname(parser) .. "/queries"
assert((vim.uv.fs_stat(dir) ~= nil) == (mode ~= "legacy"), "unexpected query bundle")
assert(toolchain.query_dir(parser) == (mode ~= "legacy" and dir or nil))
local kinds = { "highlights", "injections", "indents", "folds", "locals", "rainbow-delimiters" }
if mode ~= "legacy" then
  -- Simulate stale, already cached plugin queries for both grammars.
  for _, lang in ipairs({ "gti", "gti_markup" }) do
    for _, kind in ipairs(kinds) do
      ts.query.set(lang, kind, "(identifier) @stale")
    end
  end
end
local runtime = vim.o.runtimepath
local selected = require("gti.treesitter").setup(toolchain, { cwd = vim.fn.getcwd() })
assert(vim.o.runtimepath == runtime, "toolchain must not become a plugin search path")
if mode == "incomplete" then
  assert(not selected, "an incomplete bundle selected stale queries")
  assert(not ts.query.get("gti", "highlights"), "stale highlighting survived")
  print("Incomplete query bundle rejected")
  return
end
assert(selected)
for _, lang in ipairs({ "gti", "gti_markup" }) do
  for _, kind in ipairs(kinds) do
    local query = assert(ts.query.get(lang, kind), lang .. "/" .. kind)
    assert(not vim.list_contains(query.captures, "stale"), lang .. "/" .. kind .. " came from plugin")
  end
end
local buf = vim.api.nvim_get_current_buf()
vim.api.nvim_buf_set_lines(buf, 0, -1, false, {
  'View Page() { return view! { <button class="mt-2">Count {count.get()}</button> }; }',
})
ts.start(buf, "gti")
ts.get_parser(buf, "gti"):parse(true)
for name, capture in pairs({ button = "tag", class = "tag.attribute", get = "function.method.call" }) do
  local column = assert(vim.api.nvim_get_current_line():find(name, 1, true)) - 1
  local found = false
  for _, hit in ipairs(ts.get_captures_at_pos(buf, 0, column)) do
    if hit.lang == "gti_markup" and hit.capture == capture then found = true end
  end
  assert(found, "missing " .. capture .. " on " .. name)
end
print("Managed " .. mode .. " GTI and markup queries passed")
