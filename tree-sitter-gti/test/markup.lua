-- Exercise the actual Neovim injection and highlight queries, without an LSP.
-- Run from tree-sitter-gti with nvim --headless -u NONE -l test/markup.lua <gti.so>.
if vim.fn.has("nvim-0.11") == 0 then
  return
end

local api, ts = vim.api, vim.treesitter
vim.opt.runtimepath:prepend(vim.fn.fnamemodify("..", ":p"))
local parser_path = assert(arg[1])
local buf = api.nvim_get_current_buf()
vim.bo[buf].filetype = "gti"
assert(require("gti.treesitter").setup({
  managed = function() return false end,
  parser = function() return parser_path end,
}))
-- Themes can customize the scoped groups even across colorscheme changes.
local attr = "@tag.attribute.gti_markup"
if not next(api.nvim_get_hl(0, { name = "@tag.attribute", create = false })) then
  assert(api.nvim_get_hl(0, { name = attr }).link == "Special")
end
api.nvim_set_hl(0, attr, { link = "Constant" })
api.nvim_exec_autocmds("ColorScheme", {})
assert(api.nvim_get_hl(0, { name = attr }).link == "Constant")
local parser = ts.get_parser(buf, "gti")
local function parse(source, incomplete)
  api.nvim_buf_set_lines(buf, 0, -1, false, vim.split(source, "\n", { plain = true }))
  parser:parse(true)
  if not incomplete then
    parser:for_each_tree(function(tree)
      assert(not tree:root():has_error(), tree:root():sexpr())
    end)
  end
end

local function expect(needle, capture, lang)
  for row, line in ipairs(api.nvim_buf_get_lines(buf, 0, -1, false)) do
    local column = line:find(needle, 1, true)
    if column then
      local captures = ts.get_captures_at_pos(buf, row - 1, column - 1)
      for _, hit in ipairs(captures) do
        if hit.lang == (lang or "gti_markup") then
          assert(capture, "unexpected markup capture on " .. needle)
          if hit.capture == capture then return end
        end
      end
      assert(not capture, ("missing @%s on %s"):format(capture or "", needle))
      return
    end
  end
  error("fixture missing " .. needle)
end

local app = [[View App() {
  return view! {
    <main class="flex">
      <ui::Person id={log.id}/>
      <button onClick={[count = count.clone()]() {
        count.update([](mut &n) { n++; });
      }}>Don't miss Café https://demo/ {count.get()}</button>
      {count.get() > 0 ? <Ready/> : <Idle/>}
    </main>
  };
}
int after() { return 7; }]]
parse(app)
expect("main", "tag")
expect("class", "tag.attribute")
expect('"flex"', "string")
expect("ui::Person", "type")
expect("id}", "variable.member")
expect("onClick", "tag.attribute")
expect("clone", "function.method.call")
expect("update", "function.method.call")
expect("mut", "keyword.modifier")
expect("Café", "spell")
expect("get", "function.method.call")
expect("Ready", "type")
expect("</button", "tag.delimiter")
expect("after", "function", "gti")

-- A rainbow pair contains the name and punctuation on both sides, never
-- the attributes. Component and native names follow the same depth rule.
parse([[View Nav() {
  return view! { <div><Button aria-label="Like"><Icon/></Button><Separator/></div> };
}]])
expect("aria-label", "tag.attribute")
local rainbow = assert(ts.query.get("gti_markup", "rainbow-delimiters"))
local pairs_seen = {}
parser:for_each_tree(function(tree, lang)
  if lang:lang() ~= "gti_markup" then return end
  for _, match in rainbow:iter_matches(tree:root(), buf) do
    local kind, tokens
    for id, nodes in pairs(match) do
      if rainbow.captures[id] == "container" then
        kind = nodes[1]:type()
      elseif rainbow.captures[id] == "delimiter" then
        tokens = {}
        for _, node in ipairs(nodes) do table.insert(tokens, ts.get_node_text(node, buf)) end
      end
    end
    if kind then table.insert(pairs_seen, tokens and table.concat(tokens) or kind) end
  end
end)
-- The two surrounding containers end at the same byte, in either order.
assert(#pairs_seen == 6)
assert(table.concat(pairs_seen, " ", 1, 4) == "<Icon/> <Button></Button> <Separator/> <div></div>",
  vim.inspect(pairs_seen))
assert(vim.list_contains(pairs_seen, "{}") and vim.list_contains(pairs_seen, "source_file"))
parse(app)

-- Incremental edits must drop stale highlights and restore them on repair.
api.nvim_buf_set_text(buf, 3, 14, 3, 17, {})
parser:parse(true)
expect("onCl", "tag.attribute")
api.nvim_buf_set_text(buf, 3, 14, 3, 14, { "ick" })
parser:parse(true)
expect("onClick", "tag.attribute")
expect("update", "function.method.call")
parse("View f() { return view! { <button onCl", true)
expect("button", "tag")
expect("onCl", "tag.attribute")
parse('View f() { return view! { <button class="unfinished }; }\nint after() { return 1; }', true)
expect("class", "tag.attribute")
expect("after", "function", "gti")
parse("View f() { return glazier::eager_view!({<Card>{view! { <span>Hi</span> }}</Card>}); }")
expect("Card", "type")
expect("span", "tag")
parse("View f() { return inspect! { <button/> }; }")
expect("button", nil)
parse("View f() { return view! { value + 3 }; }")
expect("value", nil)
parse("View f() { return other::view! { <button/> }; }")
expect("button", nil)
parse(app)
expect("button", "tag")
for _, name in ipairs({ "injections", "indents", "folds", "locals" }) do
  assert(ts.query.get("gti_markup", name))
end
-- The nearest project may opt into different names or turn injection off.
local dir = vim.fn.tempname()
vim.fn.mkdir(dir .. "/src", "p")
local function project(config, file)
  vim.fn.writefile({ "MarkupMacros: " .. config }, dir .. "/.gti-format")
  buf = api.nvim_create_buf(true, false)
  api.nvim_buf_set_name(buf, dir .. "/src/" .. file .. ".gti")
  vim.bo[buf].filetype = "gti"
  parser = ts.get_parser(buf, "gti")
  parse("void f() { view! { <button/> }; ui::panel! { <row/> }; }")
end
project("card, ui::panel # test", "custom")
expect("button", nil)
expect("row", "tag")
project("None", "disabled")
expect("button", nil)
expect("row", nil)
project("Auto", "default")
expect("button", "tag")
expect("row", nil)
vim.fn.delete(dir, "rf")
print("Neovim markup injection and incremental capture checks passed")
