local M = {}

local function repository_root()
  local source = debug.getinfo(1, "S").source
  if source:sub(1, 1) ~= "@" then
    error("cannot locate the GTI plugin directory")
  end

  local path = vim.uv.fs_realpath(source:sub(2)) or source:sub(2)
  return vim.fs.dirname(vim.fs.dirname(vim.fs.dirname(path)))
end

local function is_executable(path)
  return path and path ~= "" and vim.fn.executable(path) == 1
end

local function is_file(path)
  local stat = path and path ~= "" and vim.uv.fs_stat(path) or nil
  return stat ~= nil and stat.type == "file"
end

local function read_version(path)
  if not is_file(path) then
    return nil
  end
  local lines = vim.fn.readfile(path, "", 1)
  if #lines == 0 then
    return nil
  end
  return vim.trim(lines[1])
end

local function executable_version(path)
  if not is_executable(path) then
    return nil, "not executable"
  end

  local result = vim.system({ path, "--version" }, { text = true }):wait(2000)
  if result.code ~= 0 then
    local details = vim.trim((result.stderr or "") .. "\n" .. (result.stdout or ""))
    return nil, details ~= "" and details or ("exit code " .. tostring(result.code))
  end

  local version = (result.stdout or ""):match("(%d+%.%d+%.%d+)")
  if not version then
    return nil, "did not report a semantic version"
  end
  return version, nil
end

local function parser_beside_executable(executable)
  if not executable or executable == "" then
    return nil
  end
  local path = vim.fn.exepath(executable)
  if path == "" then path = executable end
  local real = vim.uv.fs_realpath(path) or path
  local prefix = vim.fs.dirname(vim.fs.dirname(real))
  local parser = vim.fs.joinpath(prefix, "share", "gti", "parser", "gti.so")
  return is_file(parser) and parser or nil
end

-- Managed mode delegates selection and installation to gtiup. It never falls
-- back to an unrelated plugin-local or PATH toolchain after selection fails.
function M.managed()
  return vim.g.gti_toolchain == "gtiup"
end

function M.managed_executable(name, opts)
  opts = opts or {}
  local manager = vim.env.GTIUP_PATH
  if not manager or manager == "" then manager = "gtiup" end
  local launched, result = pcall(function()
    return vim.system({ manager, "which", name }, {
      text = true,
      cwd = opts.cwd,
    }):wait(5000)
  end)
  if not launched then
    error("gtiup could not select " .. name .. ": cannot run " .. manager
      .. ". Install gtiup on Neovim's PATH or set GTIUP_PATH to its executable. " .. tostring(result))
  end
  local path = vim.trim(result.stdout or "")
  if result.code ~= 0 or not is_executable(path) then
    local detail = vim.trim(result.stderr or "")
    error("gtiup could not select " .. name .. ": "
      .. (detail ~= "" and detail or "install the project's selected toolchain with gtiup"))
  end
  return path
end

function M.root()
  return repository_root()
end

function M.channel()
  return vim.g.gti_channel or vim.env.GTI_CHANNEL or "stable"
end

function M.bin_dir(root)
  return vim.fs.joinpath(root or M.root(), "toolchain", "bin")
end

function M.expected_version(root)
  return read_version(vim.fs.joinpath(root or M.root(), "VERSION"))
end

function M.installed_version(root)
  return read_version(vim.fs.joinpath(
    root or M.root(),
    "toolchain",
    "share",
    "gti",
    "VERSION"
  ))
end

function M.executable(name, opts)
  opts = opts or {}

  if name == "gti_lsp" and vim.env.GTI_LSP_PATH and vim.env.GTI_LSP_PATH ~= "" then
    return vim.env.GTI_LSP_PATH
  end
  if name == "gti" and vim.env.GTI_PATH and vim.env.GTI_PATH ~= "" then
    return vim.env.GTI_PATH
  end

  if M.managed() then
    return M.managed_executable(name, opts)
  end

  local root = opts.root or M.root()
  local bundled = vim.fs.joinpath(M.bin_dir(root), name)
  if is_executable(bundled) then
    return bundled
  end

  local from_path = vim.fn.exepath(name)
  if from_path ~= "" then
    return from_path
  end

  local development = vim.fs.joinpath(root, "build", name)
  if is_executable(development) then
    return development
  end

  return name
end

-- Resolve resources from the actual parser selection, including explicit
-- overrides. A standalone development .so has no installed query bundle.
function M.query_dir(parser)
  if not parser then return end
  local parent = vim.fs.dirname(parser)
  if vim.fs.basename(parent) ~= "parser" then return end
  local dir = vim.fs.joinpath(parent, "queries")
  if vim.uv.fs_stat(dir) then return dir end
end

function M.parser(opts)
  opts = opts or {}
  if is_file(vim.env.GTI_TREE_SITTER_PATH) then
    return vim.env.GTI_TREE_SITTER_PATH
  end

  if M.managed() then
    local ok, executable = pcall(M.executable, "gti_lsp", opts)
    return ok and parser_beside_executable(executable) or nil
  end

  -- An explicit external server/compiler selection owns its syntax resources.
  -- A leftover downloaded toolchain must not silently supply an older parser.
  for _, override in ipairs({ "GTI_LSP_PATH", "GTI_PATH" }) do
    local installed = parser_beside_executable(vim.env[override])
    if installed then return installed end
  end

  local root = opts.root or M.root()
  local bundled = vim.fs.joinpath(root, "toolchain", "share", "gti", "parser", "gti.so")
  if is_file(bundled) then
    return bundled
  end

  for _, name in ipairs({ "gti_lsp", "gti" }) do
    local executable = M.executable(name, { root = root })
    local installed = parser_beside_executable(vim.fn.exepath(executable) ~= "" and vim.fn.exepath(executable) or executable)
    if installed then
      return installed
    end
  end

  local development = vim.fs.joinpath(root, "build", "gti.so")
  if is_file(development) then
    return development
  end
  return nil
end

-- Read metadata from the executable's own installation, following command
-- symlinks. Capture this at launch/attachment: a later install/configuration change
-- does not change the identity of the process that is already running.
function M.binary_info(executable)
  if not executable or executable == "" then return {} end
  local path = vim.fn.exepath(executable)
  if path == "" then path = executable end
  local real = vim.uv.fs_realpath(path) or path
  local resources = vim.fs.joinpath(vim.fs.dirname(vim.fs.dirname(real)), "share", "gti")
  -- The preview channel is retired; local installs made before then still
  -- carry PREVIEW_SOURCE and keep reporting it until they are replaced.
  local preview = read_version(vim.fs.joinpath(resources, "PREVIEW_SOURCE"))
  local nightly = read_version(vim.fs.joinpath(resources, "BUILD_ID"))
  return {
    path = executable,
    resolved_path = real,
    version = read_version(vim.fs.joinpath(resources, "VERSION")),
    build_id = preview or nightly,
    channel = preview and "preview" or (nightly and "nightly" or nil),
  }
end

function M.version_problems(info)
  local problems = {}
  for _, binary in ipairs({
    { label = "compiler", version = info.compiler_version, problem = info.compiler_problem },
    {
      label = info.language_server_label or "language server",
      version = info.language_server_version,
      problem = info.language_server_problem,
    },
  }) do
    if info.enforce_expected and info.expected and binary.version and info.expected ~= binary.version then
      table.insert(problems, string.format(
        "%s is %s but the plugin expects %s", binary.label, binary.version, info.expected
      ))
    elseif info.probe_binaries and not binary.version then
      table.insert(problems, string.format(
        "%s version could not be verified: %s", binary.label, binary.problem or "unknown error"
      ))
    end
  end
  local server_label = info.language_server_label or "language server"
  if info.compiler_version and info.language_server_version
    and info.compiler_version ~= info.language_server_version
  then
    table.insert(problems, string.format(
      "compiler %s and %s %s have different versions",
      info.compiler_version, server_label, info.language_server_version
    ))
  end
  local compiler_build = info.compiler_info and info.compiler_info.build_id
  local server_build = info.language_server_info and info.language_server_info.build_id
  if compiler_build and server_build and compiler_build ~= server_build then
    table.insert(problems, "compiler and " .. server_label .. " come from different builds")
  end
  return problems
end

function M.version_info(opts)
  opts = opts or {}
  local root = opts.root or M.root()
  local expected = opts.expected_version or M.expected_version(root)
  local managed = M.managed()
  local resolve_options = { root = root, cwd = opts.cwd }
  local compiler_ok, compiler = pcall(M.executable, "gti", resolve_options)
  local server_ok, language_server = pcall(M.executable, "gti_lsp", resolve_options)
  local problems = {}
  if not compiler_ok then table.insert(problems, compiler); compiler = "unavailable" end
  if not server_ok then table.insert(problems, language_server); language_server = "unavailable" end
  local compiler_info = compiler_ok and M.binary_info(compiler) or {}
  local language_server_info = server_ok and M.binary_info(language_server) or {}
  local installed
  if managed then installed = language_server_info.version
  else installed = M.installed_version(root) end
  local compiler_version = compiler_info.version
  local compiler_problem
  local language_server_version = language_server_info.version
  local language_server_problem

  if opts.probe_binaries ~= false then
    if compiler_ok then compiler_version, compiler_problem = executable_version(compiler) end
    if server_ok then language_server_version, language_server_problem = executable_version(language_server) end
  end

  local parser = M.parser(resolve_options)
  local info = {
    managed = managed,
    expected = expected,
    channel = opts.channel or M.channel(),
    enforce_expected = not managed
      and (opts.expected_version ~= nil or (opts.channel or M.channel()) == "stable"),
    probe_binaries = opts.probe_binaries ~= false,
    installed = installed,
    compiler = compiler,
    compiler_info = compiler_info,
    compiler_version = compiler_version,
    compiler_problem = compiler_problem,
    language_server = language_server,
    language_server_info = language_server_info,
    language_server_version = language_server_version,
    language_server_problem = language_server_problem,
    parser = parser,
    queries = M.query_dir(parser),
    problems = problems,
  }
  vim.list_extend(info.problems, M.version_problems(info))
  return info
end

function M.prepend_path(root)
  if M.managed() then return false end
  local bin = M.bin_dir(root)
  if not is_executable(vim.fs.joinpath(bin, "gti")) then
    return false
  end

  local current = vim.env.PATH or ""
  local separator = package.config:sub(1, 1) == "\\" and ";" or ":"
  for entry in vim.gsplit(current, separator, { plain = true }) do
    if entry == bin then
      return true
    end
  end

  vim.env.PATH = current == "" and bin or (bin .. separator .. current)
  return true
end

return M
