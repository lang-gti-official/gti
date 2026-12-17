local M = {}

local configured = false
local configured_parser
local managed_registered = false
local reported_parsers = {}

-- Read explicit overrides once when attaching. Automatic highlighting is
-- deliberately lexical, so it also works on new files before a project loads.
local function markup_names(buffer)
  local file = vim.api.nvim_buf_get_name(buffer)
  if file == "" or vim.bo[buffer].buftype ~= "" then return end
  local config = vim.fs.find(".gti-format", { path = vim.fs.dirname(file), upward = true })[1]
  if not config then return end
  local stat = vim.uv.fs_stat(config)
  if not stat or stat.type ~= "file" or stat.size > 65536 then return end
  local ok, lines = pcall(vim.fn.readfile, config)
  if not ok then return end
  for _, line in ipairs(lines) do
    local value = line:gsub("#.*", ""):match("^%s*MarkupMacros%s*:%s*(.-)%s*$")
    if value == "Auto" then return end
    if value == "None" then return {} end
    if value then
      local names = {}
      for _, item in ipairs(vim.split(value, ",", { plain = true })) do
        local name = vim.trim(item)
        if not name:match("^[%a_][%w_]*$") and not name:match("^[%a_][%w_]*::[%a_][%w_]*$") then return {} end
        names[name] = true
      end
      return names
    end
  end
end

-- Match exact names, never project-provided patterns or executable code.
vim.treesitter.query.add_predicate("gti-markup?", function(match, _, source, predicate)
  local names = type(source) == "number" and vim.b[source].gti_markup_names
  local node = match[predicate[2]][1]
  local name = vim.treesitter.get_node_text(node, source)
  if names and names[name] then return true end
  local langs = type(source) == "number" and vim.b[source].gti_embedded_languages
  if langs and langs[name] ~= nil then return not names and langs[name] == "gti_markup" end
  if names then return false end
  for i = 3, #predicate do
    if predicate[i] == name then return true end
  end
  return false
end, { all = true, force = true })

-- An installed parser owns the contents only. Exclude GTI braces and
-- avoid offsets crossing the end of a still-incomplete group.
local function embedded_language(match, source, id)
  if type(source) ~= "number" then return end
  local langs = vim.b[source].gti_embedded_languages
  if not langs then return end
  local name = vim.treesitter.get_node_text(match[id][1], source)
  local explicit = vim.b[source].gti_markup_names
  if explicit and explicit[name] then return end
  local lang = langs[name]
  if lang and lang ~= "gti_markup" and lang ~= "" then return lang end
end

vim.treesitter.query.add_predicate("gti-embedded?", function(match, _, source, predicate)
  if not embedded_language(match, source, predicate[2]) then return false end
  local group = match[predicate[3]][1]
  local last = group:child(group:child_count() - 1)
  local _, _, start, _, _, finish = group:range(true)
  return last and last:type() == "}" and not last:missing() and finish - start > 2
end, { all = true, force = true })

vim.treesitter.query.add_directive("gti-language!", function(match, _, source, directive, metadata)
  metadata["injection.language"] = embedded_language(match, source, directive[2])
end, { all = true, force = true })

-- Request only names from the existing server. The project never supplies
-- a grammar path, query file, directive or executable for Neovim to load.
function M.discover(client, buffer)
  if not configured then return end
  if vim.b[buffer].gti_treesitter_selected == false then return end
  local uri = vim.uri_from_bufnr(buffer)
  local params = { textDocument = { uri = uri } }
  client:request("gti/embeddedLanguages", params, function(err, result)
    if err or type(result) ~= "table" or not vim.api.nvim_buf_is_loaded(buffer)
        or not vim.lsp.buf_is_attached(buffer, client.id) or vim.uri_from_bufnr(buffer) ~= uri then return end
    local langs = {}
    for name, lang in pairs(result) do
      if type(name) == "string" and type(lang) == "string" and lang ~= "gti"
          and (lang == "" or lang:match("^[a-z_][a-z0-9_]*$")) then
        langs[name] = lang
      end
    end
    if next(langs) == nil and not vim.b[buffer].gti_embedded_languages then return end
    vim.b[buffer].gti_embedded_languages = langs
    local parser = vim.treesitter.get_parser(buffer, "gti", { error = false })
    if parser then
      parser:invalidate(true)
      parser:parse(true, function() vim.cmd.redraw() end)
    end
  end, buffer)
end

-- Without explicit links Neovim falls back to @tag for the entire tag.
-- Fill the gaps for this language only, retaining theme and user overrides.
local function markup_highlights()
  for capture, fallback in pairs({
    ["@tag.attribute"] = "Special",
    ["@tag.delimiter"] = "Delimiter",
  }) do
    if not next(vim.api.nvim_get_hl(0, { name = capture, create = false })) then
      vim.api.nvim_set_hl(0, capture .. ".gti_markup", { default = true, link = fallback })
    end
  end
end

local function start_buffer(buffer)
  vim.b[buffer].gti_markup_names = markup_names(buffer)
  vim.b[buffer].gti_embedded_languages = nil
  local ok = pcall(vim.treesitter.start, buffer, "gti")
  if not ok then
    return
  end

  local has_nvim_treesitter, nvim_treesitter = pcall(require, "nvim-treesitter")
  if has_nvim_treesitter and type(nvim_treesitter.indentexpr) == "function" then
    vim.bo[buffer].indentexpr = 'v:lua.require"nvim-treesitter".indentexpr()'
  end
end

-- Bundled queries are data, never a plugin search path. Neovim resolves
-- ; inherits via runtime files even after query.set, so expand the single
-- inheritance edge in the GTI query set against the installed base instead.
local query_kinds = { "highlights", "injections", "indents", "folds", "locals", "rainbow-delimiters" }

local function select_queries(dir)
  if not dir then
    -- Older releases and loose development parsers rely on plugin queries.
    return vim.treesitter.query.get("gti", "highlights")
  end

  local function read(lang, kind)
    local path = vim.fs.joinpath(dir, lang, kind .. ".scm")
    local text = table.concat(vim.fn.readfile(path), "\n")
    assert(text:find("%S"), "empty query: " .. path)
    return text
  end

  for _, kind in ipairs(query_kinds) do
    local base = read("gti", kind)
    local markup = read("gti_markup", kind)
    local body, inherits = (markup .. "\n"):gsub("^; inherits: gti[ \t]*\n", "")
    assert(inherits == 1, "expected GTI inheritance for markup " .. kind)
    -- The two languages use the same grammar. Validate all consumers,
    -- including indentation and rainbow delimiters, before enabling them.
    local combined = base .. "\n" .. body
    vim.treesitter.query.parse("gti", base)
    vim.treesitter.query.parse("gti", combined)
    vim.treesitter.query.set("gti", kind, base)
    vim.treesitter.query.set("gti_markup", kind, combined)
  end
end

function M.setup(toolchain, opts)
  if toolchain.managed() and not opts then
    if not managed_registered then
      managed_registered = true
      local group = vim.api.nvim_create_augroup("gti_treesitter_managed", { clear = true })
      local function select_grammar(buffer)
        local name = vim.api.nvim_buf_get_name(buffer)
        return M.setup(toolchain, { cwd = name ~= "" and vim.fs.dirname(name) or nil })
      end
      -- Register the project's grammar before FileType. Other Tree-sitter
      -- consumers (rainbow delimiters, text objects, context) attach from
      -- their own FileType handlers, which can run before ours; a grammar
      -- registered only there leaves them without a parser for the buffer.
      vim.api.nvim_create_autocmd("BufReadPre", {
        group = group,
        pattern = "*.gti",
        callback = function(args)
          vim.b[args.buf].gti_treesitter_selected = select_grammar(args.buf)
        end,
      })
      vim.api.nvim_create_autocmd("FileType", {
        group = group,
        pattern = "gti",
        callback = function(args)
          local selected = vim.b[args.buf].gti_treesitter_selected
          if selected == nil then
            -- No read preceded this FileType: a new file or `:set ft=gti`.
            selected = select_grammar(args.buf)
          end
          if selected then
            start_buffer(args.buf)
          else
            pcall(vim.treesitter.stop, args.buf, "gti")
          end
        end,
      })
      for _, buffer in ipairs(vim.api.nvim_list_bufs()) do
        if vim.api.nvim_buf_is_loaded(buffer) and vim.bo[buffer].filetype == "gti" then
          local name = vim.api.nvim_buf_get_name(buffer)
          if M.setup(toolchain, { cwd = name ~= "" and vim.fs.dirname(name) or nil }) then
            start_buffer(buffer)
          end
        end
      end
    end
    return true
  end
  local parser = toolchain.parser(opts)
  if configured_parser then
    if parser == configured_parser then return configured end
    -- Neovim's grammar is process-global; never silently parse another
    -- toolchain's source using a different grammar already loaded in this UI.
    local key = parser or "unavailable"
    if not reported_parsers[key] then
      reported_parsers[key] = true
      vim.notify("GTI project selects a different or unavailable Tree-sitter parser; "
        .. "using regex syntax for this buffer. Open the project in a separate Neovim instance.", vim.log.levels.WARN)
    end
    return false
  end
  if not parser then
    return false
  end

  local ok, loaded, problem = pcall(vim.treesitter.language.add, "gti", { path = parser })
  if not ok or not loaded then
    vim.schedule(function()
      vim.notify("Could not load the GTI Tree-sitter parser: " .. tostring(problem or loaded), vim.log.levels.WARN)
    end)
    return false
  end

  configured_parser = parser

  local dir = toolchain.query_dir and toolchain.query_dir(parser)
  local usable, query_problem = pcall(select_queries, dir)
  if not usable then
    if dir then
      -- A partially installed bundle must never borrow missing queries from
      -- a newer plugin, even if another FileType consumer asks for them.
      for _, kind in ipairs(query_kinds) do
        vim.treesitter.query.set("gti", kind, "")
        vim.treesitter.query.set("gti_markup", kind, "")
      end
      vim.schedule(function()
        vim.notify("Cannot load GTI Tree-sitter queries from " .. dir .. "; using regex syntax. "
          .. tostring(query_problem), vim.log.levels.WARN)
      end)
      return false
    end
    local expected = toolchain.expected_version() or "unknown"
    local installed = toolchain.installed_version() or "unknown"
    vim.schedule(function()
      vim.notify(
        "GTI Tree-sitter queries ("
          .. expected
          .. ") do not match the installed parser ("
          .. installed
          .. "); falling back to regex syntax. Update the toolchain, then"
          .. " restart Neovim. "
          .. tostring(query_problem),
        vim.log.levels.WARN
      )
    end)
    return false
  end

  -- A second language name selects the markup queries for injected ranges.
  -- Both use the same parser so expressions and lambdas keep GTI's grammar.
  -- Older toolchains still have working GTI queries and skip the injection.
  local has_query, injections = pcall(vim.treesitter.query.get, "gti", "injections")
  if has_query and injections and injections.captures
      and vim.list_contains(injections.captures, "injection.content")
      and pcall(vim.treesitter.query.parse, "gti", "(markup_template) @template") then
    vim.treesitter.language.add("gti_markup", { path = parser, symbol_name = "gti" })
    markup_highlights()
    vim.api.nvim_create_autocmd("ColorScheme", {
      group = vim.api.nvim_create_augroup("gti_markup_highlights", { clear = true }),
      callback = markup_highlights,
    })
  end

  configured = true
  configured_parser = parser
  if toolchain.managed() then return true end
  vim.api.nvim_create_autocmd("FileType", {
    group = vim.api.nvim_create_augroup("gti_treesitter", { clear = true }),
    pattern = "gti",
    callback = function(args)
      start_buffer(args.buf)
    end,
  })

  for _, buffer in ipairs(vim.api.nvim_list_bufs()) do
    if vim.api.nvim_buf_is_loaded(buffer) and vim.bo[buffer].filetype == "gti" then
      start_buffer(buffer)
    end
  end
  return true
end

return M
