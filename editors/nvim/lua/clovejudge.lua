-- clovejudge.lua -- run `clove judge` (inline snapshot tests) from Neovim.
--
--   :CloveJudge         check this file: ✓/✗ beside each test, summary below
--   :CloveJudgeAccept   write every snapshot into the file, reload it
--   :CloveJudgeReview   go through the corrections one by one (y/n/q)
--   :CloveJudgeClear    remove the marks
--
-- Install: put this directory's parent on your runtimepath, then
--   require("clovejudge").setup({
--     cmd = "clove",
--     on_save = false,                    -- true: check on every save
--     map = { check  = "<localleader>tj", -- buffer-local, Clojure files only
--             accept = "<localleader>ta",
--             review = "<localleader>tr" },
--   })

local M = {}
local cfg = { cmd = "clove" }
local ns = vim.api.nvim_create_namespace("clovejudge")
local dns = vim.api.nvim_create_namespace("clovejudge-errors")

local function notify(msg, level) vim.notify("clove judge: " .. msg, level) end

local function current_file()
  local file = vim.api.nvim_buf_get_name(0)
  if file == "" then
    notify("this buffer has no file", vim.log.levels.ERROR)
    return
  end
  return file
end

-- The file's directory is the cwd, so relative (slurp "../input/01.txt") works.
local function run(file, args)
  local tested = file .. ".tested"
  local had = vim.uv.fs_stat(tested)
  local argv = vim.list_extend({ cfg.cmd, "judge" }, args)
  argv[#argv + 1] = file
  local ok, r = pcall(function()
    return vim.system(argv, { cwd = vim.fs.dirname(file), text = true, timeout = 60000 }):wait()
  end)
  if not ok then return { code = 2, out = "could not run " .. cfg.cmd } end
  if not had then vim.uv.fs_unlink(tested) end -- a plain check writes one
  return { code = r.code, out = (r.stdout or "") .. (r.stderr or "") }
end

-- line number -> { old = {...}, new = {...} } or { msg = "..." }
local function parse(out, file)
  local found, cur = {}, nil
  for _, l in ipairs(vim.split(out, "\n", { plain = true })) do
    local rest = l:sub(1, #file + 1) == file .. ":" and l:sub(#file + 2) or nil
    local n, msg = (rest or ""):match("^(%d+)%s*(.*)$")
    if n then
      cur = msg == "" and { old = {}, new = {} } or { msg = msg }
      found[tonumber(n)] = cur
    elseif cur and cur.old and l:sub(1, 2) == "- " then
      table.insert(cur.old, l:sub(3))
    elseif cur and cur.new and l:sub(1, 2) == "+ " then
      table.insert(cur.new, l:sub(3))
    end
  end
  return found
end

-- errors are diagnostics too, so ]d and the quickfix list reach them
local function diagnose(buf, found)
  local ds = {}
  for n, f in pairs(found) do
    if f.msg then
      ds[#ds + 1] = { lnum = n - 1, col = 0, message = f.msg, source = "clove judge",
        severity = vim.diagnostic.severity.ERROR }
    end
  end
  vim.diagnostic.set(dns, buf, ds, { virtual_text = true, signs = true })
end

local function mark(buf, found)
  vim.api.nvim_buf_clear_namespace(buf, ns, 0, -1)
  for i, l in ipairs(vim.api.nvim_buf_get_lines(buf, 0, -1, false)) do
    local head = l:match("^%(([%w/-]+)")
    head = head and head:gsub("^judge/", "")
    if head == "test" or head == "test-error" or head == "test-stdout" or head == "trust" then
      local f = found[i]
      local text, hl, below = " ✓", "DiagnosticOk", nil
      if f and f.msg then
        text, hl = " ✗", "DiagnosticError"
      elseif f then
        -- an unfilled test only gains text before its closing paren
        local old = table.concat(f.old, "\n"):sub(1, -2)
        local new = table.concat(f.new, "\n")
        local unfilled = vim.startswith(new, old)
        text = unfilled and " ○ not recorded" or " ✗"
        hl = unfilled and "DiagnosticWarn" or "DiagnosticError"
        below = vim.tbl_map(function(s) return { { "  → " .. s, hl } } end, f.new)
      end
      vim.api.nvim_buf_set_extmark(buf, ns, i - 1, 0,
        { virt_text = { { text, hl } }, virt_lines = below })
    end
  end
end

local function report(r)
  local last = vim.trim(r.out):match("[^\n]*$")
  if r.code == 2 then
    local err = r.out:match("[^\n]* error: [^\n]*") or vim.trim(r.out)
    notify((err:gsub("^.*/([^/]+:%d+ error:)", "%1")), vim.log.levels.ERROR)
  else
    notify(last:gsub("^judge: ", ""):gsub("%(run with.*", ""),
      r.code == 0 and vim.log.levels.INFO or vim.log.levels.WARN)
  end
end

local function check_buf(buf, file)
  local r = run(file, {})
  diagnose(buf, parse(r.out, file))
  if r.code == 2 then
    vim.api.nvim_buf_clear_namespace(buf, ns, 0, -1)
  else
    mark(buf, parse(r.out, file))
  end
  report(r)
end

function M.check()
  local file = current_file()
  if not file then return end
  vim.cmd("silent noautocmd write") -- judge reads the file on disk
  check_buf(vim.api.nvim_get_current_buf(), file)
end

function M.accept()
  local file = current_file()
  if not file then return end
  vim.cmd("silent noautocmd write")
  local r = run(file, { "-a" })
  if r.code == 2 then return check_buf(vim.api.nvim_get_current_buf(), file) end
  local view = vim.fn.winsaveview()
  vim.cmd("silent edit")
  vim.fn.winrestview(view)
  check_buf(vim.api.nvim_get_current_buf(), file)
end

-- -i prompts, so it needs a real terminal
function M.review()
  local file = current_file()
  if not file then return end
  vim.cmd("silent noautocmd write")
  local buf = vim.api.nvim_get_current_buf()
  vim.cmd("botright 14new")
  vim.fn.jobstart({ cfg.cmd, "judge", "-i", file }, {
    term = true,
    cwd = vim.fs.dirname(file),
    on_exit = function()
      if not vim.api.nvim_buf_is_valid(buf) then return end
      vim.api.nvim_buf_call(buf, function() vim.cmd("silent! edit") end)
      check_buf(buf, file)
    end,
  })
  vim.cmd("startinsert")
end

function M.clear()
  vim.api.nvim_buf_clear_namespace(0, ns, 0, -1)
  vim.diagnostic.reset(dns, 0)
end

function M.setup(opts)
  cfg = vim.tbl_extend("force", cfg, opts or {})
  local cmd = vim.api.nvim_create_user_command
  cmd("CloveJudge", M.check, { desc = "clove judge: check this file" })
  cmd("CloveJudgeAccept", M.accept, { desc = "clove judge: accept all snapshots" })
  cmd("CloveJudgeReview", M.review, { desc = "clove judge: review each correction" })
  cmd("CloveJudgeClear", M.clear, { desc = "clove judge: remove marks" })
  local group = vim.api.nvim_create_augroup("clovejudge", { clear = true })
  vim.api.nvim_create_autocmd("FileType", {
    group = group, pattern = "clojure",
    callback = function(ev)
      for action, key in pairs(cfg.map or {}) do
        vim.keymap.set("n", key, M[action], { buffer = ev.buf, desc = "clove judge: " .. action })
      end
    end,
  })
  if cfg.on_save then
    vim.api.nvim_create_autocmd("BufWritePost", {
      group = group, pattern = { "*.clj", "*.cljc" },
      callback = function(ev)
        local text = table.concat(vim.api.nvim_buf_get_lines(ev.buf, 0, -1, false), "\n")
        if text:find("judge", 1, true) then
          check_buf(ev.buf, vim.api.nvim_buf_get_name(ev.buf))
        end
      end,
    })
  end
end

return M
