-- Run in the repository with nvim --headless -u NONE -i NONE -l
-- tree-sitter-gti/test/embedded.lua <build directory>.
if vim.fn.has("nvim-0.11") == 0 then return end
local api, ts = vim.api, vim.treesitter
local root = vim.fn.getcwd()
local build = vim.fn.fnamemodify(assert(arg[1]), ":p")
vim.env.GTI_TREE_SITTER_PATH = build .. "/gti.so"
vim.env.GTI_LSP_PATH = build .. "/gti_lsp"
vim.env.GTI_PATH = build .. "/gti"
vim.g.gti_toolchain = "gtiup"
vim.opt.runtimepath:prepend(root)
vim.cmd("runtime plugin/gti.lua")
vim.cmd("filetype on")
local dir = vim.fn.tempname()
vim.fn.mkdir(dir .. "/app", "p")
vim.fn.mkdir(dir .. "/provider", "p")
local function write(file, text)
  vim.fn.writefile(vim.split(text, "\n", { plain = true }), dir .. "/" .. file)
end
local function fixture(name)
  return table.concat(vim.fn.readfile(root .. "/tests/project/embedded_provider/" .. name), "\n")
end
write("app/gti.toml", fixture("app/gti.toml"))
write("provider/gti.toml", fixture("provider/gti.toml"):gsub("%[dependencies%][^%[]+", ""))
write("provider/api.gti", fixture("provider/api.gti"):gsub(" sql%(", " script("))
write("provider/gti-tooling.toml", [[
[embedded.script]
macros = ["script"]
language = "lua"
formatter = "lines"
break-before = ["return"]
]])
write("app/main.gti", [[import db;
int main() {
  return script! { local a = 1 return a };
}]])
vim.cmd.edit(vim.fn.fnameescape(dir .. "/app/main.gti"))
local buf = api.nvim_get_current_buf()
local parser = ts.get_parser(buf, "gti")
local function check()
  parser:parse(true)
  local child = parser:children().lua
  if not child then return false end
  local text
  for _, tree in pairs(child:trees()) do
    local node = tree:root()
    assert(not node:has_error(), node:sexpr())
    text = ts.get_node_text(node, buf)
  end
  assert(text and text:find("local a", 1, true) and not text:find("[{}]"), text)
  return true
end
assert(vim.wait(10000, function()
  return vim.b[buf].gti_embedded_languages and check()
end, 20), "no Lua injection: " .. vim.inspect(vim.b[buf].gti_embedded_languages))
vim.bo[buf].expandtab = true
vim.bo[buf].shiftwidth = 2
vim.lsp.buf.format({ bufnr = buf, async = false, timeout_ms = 5000 })
assert(check())
local result = table.concat(api.nvim_buf_get_lines(buf, 0, -1, false), "\n")
assert(result:find("    local a = 1\n    return a", 1, true), result)
local captures = ts.get_captures_at_pos(buf, 3, 4)
assert(vim.iter(captures):any(function(c) return c.lang == "lua" end), vim.inspect(captures))
api.nvim_buf_set_lines(buf, 2, -1, false, { "  return script!({ local a = 2 return a });", "}" })
assert(check())
api.nvim_buf_set_lines(buf, 2, -1, false, { "  return unknown! { local a = 3 };", "}" })
parser:parse(true)
assert(not parser:children().lua, "stale parser after macro rename")
for _, client in ipairs(vim.lsp.get_clients({ bufnr = buf })) do client:stop(true) end
vim.fn.delete(dir, "rf")
print("Neovim package injection, incremental edits and LSP layout passed")
vim.cmd("qa!")
