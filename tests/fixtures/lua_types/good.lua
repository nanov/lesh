-- A config that uses the whole API as its types describe it (#287).
-- `LuaTypes.TheExampleRuns` runs it under `leshper lua check`'s rules, so what it
-- does is right; `LuaTypes.TheLanguageServerAgrees` checks that
-- lua-language-server says nothing about it.

local K, A, M, S, P = lesh.keys, lesh.actions, lesh.keymaps, lesh.styles, lesh.prompt

-- The root.
if lesh.version.api >= 9 and lesh.version.lesh ~= "" and lesh.version.luajit ~= "" then
	local started = lesh.now()
	lesh.var.STARTED = started
end
local status = lesh.cmd("true")
lesh.var.STATUS = status
lesh.var.NESTED = lesh.in_subshell() and "yes" or "no"
lesh.var.BANNER_SIZE = #lesh.banner.text()

-- Options and variables.
lesh.opt.noclobber = true
lesh.opt.wordchars = "*?_-."
lesh.opt{ autocd = true, extendedglob = false }
lesh.var.EDITOR = "nvim"
lesh.var{ PAGER = "less", COUNT = 3, OLD = false }
lesh.env.LANG = "en_US.UTF-8"
lesh.env{ LESS = "-R", UNWANTED = false }
lesh.env.UNWANTED = nil
lesh.alias.ll = "ls -l"
lesh.alias{ la = "ls -a" }
lesh.plugins{ "git", "docker-compose", git = { except = { "g" } }, npm = {} }
local editor = lesh.var.EDITOR or "vi"
lesh.var.SHOUT = editor:upper()

-- Keys, actions and keymaps.
lesh.keymap.set(M.emacs, K(K.ctrl, K.g), A.cancel_line)
lesh.keymap.set("emacs", "ctrl+x ctrl+e", "edit_command_line")
lesh.keymap.set("emacs", A.clear_screen, K(K.ctrl, K.x), K(K.ctrl, K.l))
lesh.keymap.set("emacs", K(K.alt, K.shift, K.f5), false)
lesh.keymap.set("emacs", K(K.alt, K["."]), "yank")
lesh.keymap{
	[M.vi_command] = { [K(K.ctrl, K.p)] = A.history_up },
	emacs = {
		["alt+u"] = function(buf, inv)
			local count = inv.count or 1
			if inv.key == K.enter or buf:len() < count then
				return
			end
			if buf:byte(1) == 35 or buf:has_prefix("sudo ") then
				buf:replace(1, 5, "")
			end
			buf:insert(buf:sub(1, 3) .. buf:sub(2) .. buf:text())
			buf:set("echo done")
			buf:set_cursor(buf:cursor() + 1)
			local r = lesh.run{ "date" }
			if r and r.ok and not buf:changed() then
				buf:insert(r.stdout)
			end
		end,
	},
}
local mine = lesh.keymap.new("mine", M.emacs)
for _, binding in ipairs(lesh.keymap.list(mine)) do
	if binding.file then
		lesh.var.BOUND = binding.key .. binding.action .. tostring(binding.line)
	end
end
local stamp = lesh.action{
	name = "insert_stamp",
	desc = "insert the date",
	run = function(buf) buf:insert(os.date("%Y-%m-%d")) end,
}
if stamp then
	lesh.keymap.set("emacs", K(K.ctrl, K.t), stamp)
end
for _, action in ipairs(lesh.action.list()) do
	lesh.var.LAST = action.name .. (action.desc or "")
end

-- Hooks.
local timing = lesh.on("precmd", function(ev)
	lesh.var.TOOK = ev.duration_ms + ev.status
end)
lesh.on("preexec", function(ev) lesh.var.LINE = ev.line:sub(1, 20) end)
lesh.on("chpwd", function(ev) lesh.var.WAS = ev.old .. ev.new end)
lesh.on("exit", function(ev) lesh.var.LEFT = ev.status end)
lesh.on("color_scheme", function(ev) lesh.opt.highlight = ev.scheme == "dark" end)
lesh.on("focus", function(ev) lesh.opt.autosuggest = ev.focused end)
lesh.on("term_caps", function(caps)
	if caps.host == "ghostty" and caps.clipboard ~= "no" and caps.answered then
		lesh.terminal.title = true
	end
end)
if timing and timing:alive() then
	timing:close()
end
for _, hook in ipairs(lesh.hooks.list()) do
	lesh.var.HOOK = hook.event .. (hook.file or "?") .. (hook.line or 0) .. hook.errors
end

-- Commands and their specs.
lesh.builtin("greet", function(argv)
	print("hello " .. (argv[2] or io.read() or "you"), io.read("*n", 4), io.stdin:read("n"))
	for line in io.lines() do print(line) end
	return true
end)
local deploy = lesh.builtin{
	name = "deploy",
	desc = "ship a branch",
	usage = "deploy [-v] <branch>",
	help = true,
	options = {
		{ "-v", "--verbose", "say more", repeatable = true, persistent = true },
		{ "--color", desc = "when to colour", arg = { "auto", "always", { "never", "plain" } } },
		{ "--quiet", "say less", excludes = { "-v" } },
		{ "--jobs", arg = { type = "job", placeholder = "N" } },
		"--force",
		["--dry-run"] = "change nothing",
	},
	positional = { "branch", { type = { "file", "dir" }, choices = { "all" } } },
	args = function(ctx)
		if ctx.context == "argument" and ctx.current > 2 then
			return { "x", { "y", "the letter" }, { label = "z", kind = "file" }, files = true }
		end
		return "files"
	end,
	commands = {
		status = { desc = "where it is", args = "host" },
		undo = { commands = { last = { desc = "the last one" } } },
	},
	run = function(argv, opts)
		if opts.options.verbose then
			print(#argv, opts.path[1], opts.operands[1])
		end
		return 0
	end,
}
deploy:close()
lesh.lazy{
	module = "later",
	keys = { "ctrl+y", { "vi_command", K(K.ctrl, K.y) } },
	commands = { "later", { "sooner", desc = "before", options = { "--now" } } },
	events = { "chpwd" },
}

-- Completion.
lesh.complete.case = "smart"
lesh.complete.popup.max_width = 0.5
lesh.complete.popup.doc.enabled = true
local R = lesh.complete.row
lesh.complete{
	menu = "popup",
	fuzzy = true,
	colors = "ls",
	groups = true,
	dirs_first = false,
	preselect = true,
	enter = "moved",
	popup = {
		row = R(R.kind(), " ", R.label("match", { type = "fill" }),
			R.group(" ", R.description("detail", { prefix = "- " })), R.literal("|", "hint"), R.field("source")),
		max_height = 12,
		placement = "below",
		scrollbar = true,
		doc = false,
		chrome = { border = "rounded" },
	},
}
lesh.complete.provider("mytool", function(ctx)
	return { ctx.prefix .. "a", ctx.command }
end)
lesh.complete.provider("other", { options = { "--all" }, args = "file" })

-- Panels.
lesh.panels.history{
	height = 20,
	max_height = 0.5,
	filter = "session",
	columns = { "duration", "age" },
	styles = { ["panel.selection"] = "reverse" },
	chrome = { padding = { 0, 1, 0, 1 } },
	actions = { history_search = { query = "line", numbers = true } },
}
lesh.panels.directories{ height = 10, placement = "above" }
lesh.var.HEIGHT = lesh.panels.get("history", "history_search", "height")

-- Theme and colours.
lesh.theme.set("comment", S(S.bright_black, S.italic))
lesh.theme.set("keyword", "magenta.bold")
lesh.theme.set{
	["ui.float"] = { bg = { from = "bg", darken = 0.06 }, bold = false },
	["panel.match"] = { fg = { from = "#ff0000", mix = "#00ff00", amount = 0.5 }, underline = true },
	["string.single"] = { fg = { from = "#ffffff", over = "#000000", alpha = 0.5 } },
}
lesh.theme.kinds("letters")
lesh.theme.kinds{ file = "f", directory = "d" }
lesh.var.KIND = lesh.theme.kinds().file
local shade = lesh.color.mix(lesh.color.darken("#89dceb", 0.1), lesh.color.lighten("#101010", 0.2), 0.5)
shade = lesh.color.elevate(lesh.color.saturate(lesh.color.desaturate(shade, 0.1), 0.1), -0.1)
lesh.theme.set("suggestion", lesh.color.alpha_over(shade, "#000000", 0.5))
local role = lesh.color.get("comment")
if role then
	lesh.var.ATTRS = role.attrs
end
lesh.ui{ border = "single", padding = 1, marker = "> ", scrollbar = { thumb = "#" }, title_align = "left" }
lesh.var.MARKER = lesh.ui().marker
lesh.ui.reset()
lesh.theme.set("menu", S(S.fg(212), S.bg(S.hex(0x1e1e2e)), S.bold))

-- The prompt.
P.preset("robbyrussell")
local weather = P.module("weather", function(ctx)
	return ctx.status == 0 and ctx.arg or nil
end)
P.set(P(
	P.path(S.cyan, { type = "short", postfix = " " }),
	P.group("(", P.git(S.magenta), ") "),
	P.env("VIRTUAL_ENV", S.dim, { prefix = "[", postfix = "]" }),
	weather(nil, { type = "sun" }),
	P.literal("!", S.red), P.text(" "),
	P.char("$", "#", S.green), P.space
), "... ")

-- Programs, tasks and timers.
lesh.async(function()
	local r, err = lesh.run({ "git", "status" }, {
		cwd = "/", env = { LC_ALL = "C", PAGER = false }, clear_env = false, stdin = "", stderr = false,
		timeout = 2, max_bytes = 4096,
	})
	if not r then
		lesh.var.WHY = err
		return
	end
	lesh.var.CODE = r.code
	lesh.sleep(10)
	local job = lesh.job({ "cat" }, {
		stdin = true, lines = true, detach = false,
		stdout = function(line) lesh.var.GOT = line:upper() end,
		on_exit = function(result) lesh.var.JOB = result.code end,
	})
	if job then
		job:write("hello\n")
		job:close_stdin()
		job:kill("INT")
		local result, why = job:wait(1)
		lesh.var.DONE = result and result.stdout or why
		lesh.var.JOB_PID = job.pid
		if job:alive() then
			job:close()
		end
	end
end)
local tick = lesh.timer(1000, function(ev) lesh.var.MISSED = ev.missed end)
if tick then
	tick:close()
end
local double = lesh.jit(function(n) return n * 2 end)
lesh.var.FOUR = double(2)

-- A reactor.
local todo = lesh.reactor{
	name = "todo",
	events = { "buffer_changed", "cursor_moved" },
	priority = 5,
	run = function(req)
		local text = req:text()
		local from, to = text:find("TODO", 1, true)
		if from and to and not req:superseded() then
			req:span(from, to, S(S.yellow, S.bold))
			req:virtual_text(to + 1, " <- do it", "comment")
			req:overlay(from, "todo")
		end
		local i, j = req:selection()
		if i and j and req:event() == "timer" then
			req:span(i, j, "ui.menu.match")
		end
		if req:command_kind(req:sub(1, 3)) == "alias" and req:cursor() == req:len() + 1 then
			req:again(100)
		end
		lesh.var.SEEN = req:generation() + req:tick()
	end,
}
if todo then
	todo:wake()
	todo:close()
end

-- The terminal.
lesh.terminal.notify = 10
lesh.terminal{ marks = true, cwd = true, cursor = false, notify = true, progress = true }
if lesh.term.caps.truecolor then
	lesh.term.osc(9, "hello")
end
local copied, why = lesh.term.clipboard("text")
if not copied and why == "too large" then
	lesh.term.notify("lesh", "too large")
end
lesh.term.progress(50)
lesh.term.progress("error", 50)
lesh.term.progress(false)

-- Sound, off: this file runs in the tests.
lesh.opt.sound = false
local sound = require("lesh.sound")
sound.note("C4", 0.1, "sine", 0.2)
sound.note{ "440hz", dur = 0.1, wave = "square" }
sound.tone(440, 0.1)
sound.tune("C4 E4 G4", { tempo = 160, wave = "saw" })
local held = sound.note_on{ "C4", vel = 0.1 }
if held then
	sound.note_off(held)
end
sound.stop()
sound.volume(0.5)
lesh.sound.volume(lesh.sound.volume() / 2)
lesh.var.AUDIBLE = sound.available() and 1 or 0

-- The verbs under it all.
local failed, failures = lesh.api.option_set({ noclobber = false }, "init.lua", 1)
if failed > 0 and failures then
	lesh.api.report(failures.noclobber)
end
lesh.var.FIRST_KEY = lesh.api.key_name(0)

-- The standard library.
local file = io.open((os.getenv("LESH_NO_SUCH_VARIABLE") or "") .. "/no/such/file", "r")
if file then
	local line = file:read("l")
	local all = file:read("*a")
	lesh.var.READ = (line or "") .. (all or "")
	file:close()
end
local year = os.date("*t").year
lesh.var.YEAR = year + os.time() * 0 + os.difftime(2, 1) + os.clock() * 0
io.stderr:write(""):flush()
io.write("")
