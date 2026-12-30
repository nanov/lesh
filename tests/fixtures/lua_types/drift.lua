-- Compares the types `leshper lua types` writes with the live API, both ways:
-- names, argument counts and option tables (#287). Run by `LuaTypes.MatchTheApi`
-- with TYPES (the file's text), SOURCES (src/lua) and ROOT_NAMES set; leaves what
-- does not match in PROBLEMS and what it counted in COUNTS.

local problems = {}
local function problem(...)
	problems[#problems + 1] = string.format(...)
end

-- The types file ----------------------------------------------------------------

local classes = {}   -- name -> { fields = { name = type }, parent, at }
local functions = {} -- "lesh.keymap.set" -> { params, vararg, params documented }
local bound = {}     -- "lesh.keys" -> class name
local locals = {}    -- "Buffer" -> class name

local class, params, more -- `more`: an overload takes a `...`
for line in (TYPES .. "\n"):gmatch("(.-)\n") do
	local name, rest = line:match("^%-%-%-@class ([%w_.]+)(.*)")
	if name then
		if classes[name] then
			problem("class %s twice", name)
		end
		class = name
		classes[name] = { fields = {}, parent = rest:match("^: ([%w_.]+)") }
	elseif line:match("^%-%-%-@field ") then
		local field = line:match('^%-%-%-@field %["(.-)"%]') or line:match("^%-%-%-@field ([%w_]+)%??")
		if field then
			field = field:gsub("\\(.)", "%1")
			classes[class].fields[field] = true
		end
	elseif line:match("^%-%-%-@param ") then
		params = params or {}
		params[#params + 1] = line:match("^%-%-%-@param ([%w_.]+)")
	elseif line:match("^%-%-%-") then
		more = more or line:match("^%-%-%-@overload fun%(.*%.%.%.") ~= nil
	else
		local path, list = line:match("^function ([%w_.:]+)%((.-)%) end$")
		if path then
			local entry = { n = 0, vararg = false, more = more }
			local documented = params or {}
			local at = 0
			for arg in list:gmatch("[%w_.]+") do
				at = at + 1
				if arg == "..." then
					entry.vararg = true
				else
					entry.n = entry.n + 1
				end
				if documented[at] ~= arg then
					problem("%s: argument %d is '%s', its @param is '%s'", path, at, arg, tostring(documented[at]))
				end
			end
			if functions[path] then
				problem("%s twice", path)
			end
			functions[path] = entry
		end
		local variable = line:match("^local (%w+) = {}$")
		if variable then
			locals[variable] = class
		end
		local value = line:match("^([%w_.]+) = ")
		if value then
			bound[value] = class or true
		end
		class, params, more = nil, nil, nil
	end
end

local function fields_of(name)
	local all = {}
	while name and classes[name] do
		for field in pairs(classes[name].fields) do
			all[field] = true
		end
		name = classes[name].parent
	end
	return all
end

-- The live API --------------------------------------------------------------------

local prelude = debug.getregistry()["lesh.prelude"]

-- Every local of the prelude, by name, reached through the upvalues of its functions.
local upvalues = {}
do
	local seen = {}
	local function walk(value)
		if (type(value) ~= "table" and type(value) ~= "function") or seen[value] then
			return
		end
		seen[value] = true
		if type(value) == "table" then
			for _, inner in next, value do
				walk(inner)
			end
			walk(debug.getmetatable(value))
			return
		end
		for i = 1, 255 do
			local name, inner = debug.getupvalue(value, i)
			if name == nil then
				break
			end
			if name ~= "" and upvalues[name] == nil then
				upvalues[name] = inner
			end
			walk(inner)
		end
	end
	walk(prelude)
end

local function internal(name)
	local value = upvalues[name]
	if value == nil then
		problem("prelude.lua has no local '%s' now: update drift.lua", name)
		return {}
	end
	return value
end

local function same_names(what, documented, live)
	for name in pairs(live) do
		if not documented[name] then
			problem("%s: '%s' is in the API and not in types.lua", what, name)
		end
	end
	for name in pairs(documented) do
		if not live[name] then
			problem("%s: '%s' is in types.lua and not in the API", what, name)
		end
	end
end

local function set(...)
	local out = {}
	for i = 1, select("#", ...) do
		for key, value in pairs((select(i, ...))) do
			out[type(key) == "number" and value or key] = true
		end
	end
	return out
end

local function without(names, ...)
	for i = 1, select("#", ...) do
		names[(select(i, ...))] = nil
	end
	return names
end

-- Argument counts. A Lua function says; a C function does not, so its source
-- does: the highest stack index it reads, its helpers included.

local bodies, verbs = {}, {}
for _, file in ipairs{ "api", "bindings", "jobs", "key_bindings", "plugins", "reactors", "sound", "stdlib", "term",
	"term_signals" } do
	local text = assert(io.open(SOURCES .. "/" .. file .. ".cpp")):read("*a"):gsub("//[^\n]*", "")
	for name, body in ("\n" .. text):gmatch("\n[%w_:<>&* ]-([%w_]+)%(lua_State%* L[^;{}]-%)[%w ]*(%b{})") do
		bodies[name] = body
	end
	-- `{"name", function}` rows, keyed by file: `close` is one in three of them.
	verbs[file] = {}
	for name, fn in text:gmatch('{"([%w_]+)",%s*([%w_]+)}') do
		verbs[file][name] = fn
	end
end

-- Calls whose number is not an argument's index.
local not_reads = {}
for name in ([[lua_settop lua_createtable lua_checkstack luaL_checkstack lua_call lua_pcall lua_pushinteger
	lua_pushnumber lua_pushboolean lua_concat lua_pop lua_error lua_yield lua_insert lua_replace
	push_failure protected_call]]):gmatch("%S+") do
	not_reads[name] = true
end

local function highest(name, seen)
	local body = bodies[name]
	if body == nil or seen[name] then
		return 0
	end
	seen[name] = true
	-- `lua_settop(L, N)` says it outright.
	local fixed = tonumber(body:match("lua_settop%(L, (%d+)%)") or 0)
	if fixed > 0 then
		return fixed
	end
	local top = 0
	-- Nested calls included, so the parentheses are matched apart.
	for member, callee, at in body:gmatch("(>?)([%w_]+)()%(") do
		local rest = body:match("^%b()", at)
		if member == "" and not not_reads[callee] and rest:match("^%(L[,)]") then
			local index = rest:match("^%(L, (%d+)[,)]") or rest:match('^%(L, "[^"]*", (%d+)[,)]')
				or rest:match("^%(L, who, (%d+)[,)]")
			if index then
				-- `file_at` reads the file and, after it, the line.
				top = math.max(top, tonumber(index) + (callee == "file_at" and 1 or 0))
			else
				top = math.max(top, highest(callee, seen))
			end
		end
	end
	return top
end

-- Where a count cannot be read: an index that is a variable or a name in the C
-- source, and a stack slot above the arguments.
local ARITY = {
	["lesh.api.color_op"] = 4, ["lesh.api.lazy_register"] = 7, ["lesh.api.prompt_set"] = 9,
	["lesh.api.prompt_preset"] = 2,
}

local counted = { functions = 0, constants = 0 }

local function check_function(path, fn, c_name, method)
	local entry = functions[path]
	if entry == nil then
		problem("%s is in the API and not in types.lua", path)
		return
	end
	entry.live = true
	counted.functions = counted.functions + 1
	local info = debug.getinfo(fn, "Su")
	local n, vararg = info.nparams, info.isvararg
	if info.what == "C" then
		vararg = entry.vararg
		if ARITY[path] == nil then
			if bodies[c_name or ""] == nil then
				problem("%s: no C function '%s' in src/lua", path, tostring(c_name))
				return
			end
			n = highest(c_name, {})
			if method and n > 0 then
				n = n - 1
			end
		end
	elseif method then
		n = n - 1
	end
	n = ARITY[path] or n
	if (n ~= entry.n and not (vararg and info.what == "C")) or vararg ~= (entry.vararg or entry.more) then
		problem("%s: takes %d%s in the API, %d%s in types.lua", path, n, vararg and "+" or "", entry.n,
			entry.vararg and "+" or "")
	end
end

local function check_functions(path, live, rows)
	for name, value in pairs(live) do
		if type(value) == "function" then
			check_function(path .. "." .. name, value, rows and rows[name])
		end
	end
end

-- The root: every name is a function or a table with a class.
for name in ROOT_NAMES:gmatch("%S+") do
	local path = "lesh." .. name
	local value = lesh[name]
	if value == nil then
		problem("%s is listed in bindings.h and nil", path)
	elseif type(value) == "function" then
		check_function(path, value, ({ sleep = "api_sleep", async = "api_async", now = "api_now", jit = "api_jit" })[name] or name)
	elseif not bound[path] then
		problem("%s is in the API and not in types.lua", path)
	end
end
for name in pairs(prelude) do
	-- `own_plugins` is what plugins.cpp calls (#540), and no name of the user's.
	if name ~= "own_plugins" and not (" " .. ROOT_NAMES .. " "):find(" " .. name .. " ", 1, true) then
		problem("the prelude's '%s' is not in bindings.h", name)
	end
end
bound["lesh.complete.row"], bound["Complete.row"] = bound["Complete.row"], nil
for path in pairs(bound) do
	local value = _G
	for name in path:gmatch("[%w_]+") do
		value = value[name]
	end
	if value == nil then
		problem("%s is in types.lua and not in the API", path)
	end
end

check_functions("lesh.api", lesh.api, verbs.api)
check_functions("lesh.keymap", lesh.keymap)
check_functions("lesh.action", lesh.action)
check_functions("lesh.hooks", lesh.hooks)
check_functions("lesh.theme", lesh.theme)
check_functions("lesh.color", lesh.color)
check_functions("lesh.banner", lesh.banner)
check_functions("lesh.ui", lesh.ui)
check_functions("lesh.styles", internal("styles_methods"))
check_functions("lesh.prompt", internal("prompt_constructors"))
check_functions("lesh.prompt", internal("prompt_methods"))
check_functions("Complete", { provider = lesh.complete.provider })
check_functions("Row", { field = lesh.complete.row.field, literal = lesh.complete.row.literal,
	group = lesh.complete.row.group })
check_functions("lesh.panels", { get = lesh.panels.get, history = lesh.panels.history,
	directories = lesh.panels.directories })
check_functions("lesh.term", { osc = lesh.term.osc, clipboard = lesh.term.clipboard, notify = lesh.term.notify,
	progress = lesh.term.progress }, { osc = "term_osc", clipboard = "term_clipboard", notify = "term_notify",
	progress = "term_progress" })
check_functions("lesh.sound", lesh.sound, verbs.sound)
do
	local rows = set({})
	for name, fn in pairs(verbs.stdlib) do
		rows[name] = fn
	end
	for name in pairs(io) do
		if bodies["io_" .. name] then
			rows[name] = "io_" .. name
		end
	end
	rows.read, rows.popen, rows.execute, rows.exit = "blocked", "blocked", "blocked", "blocked"
	check_functions("io", io, rows)
	for name in pairs(os) do
		if bodies["os_" .. name] then
			rows[name] = "os_" .. name
		end
	end
	check_functions("os", os, rows)
end

-- Methods, by the class's variable in types.lua.
local function check_methods(variable, live, rows, prefix)
	for name, value in pairs(live) do
		if type(value) == "function" and not name:match("^__") then
			check_function(variable .. ":" .. name, value, rows and rows[name] or prefix and prefix .. name, true)
		end
	end
end
check_methods("File", debug.getmetatable(io.stdout).__index, nil, "file_")
check_methods("Handle", internal("handle_meta").__index)
check_methods("ReactorHandle", internal("reactor_meta").__index)
do
	-- Built on the first key, reactor and job, which a test has none of: the
	-- tables of C functions they are built from stand in.
	local function table_of(rows)
		local out = {}
		for name, fn in pairs(rows) do
			out[name] = bodies[fn] and print or nil
		end
		return out
	end
	check_methods("Buffer", table_of(verbs.key_bindings), verbs.key_bindings)
	check_methods("Request", table_of(verbs.reactors), verbs.reactors)
	check_methods("Job", table_of(verbs.jobs), verbs.jobs)
end

for path, entry in pairs(functions) do
	if not entry.live then
		problem("%s is in types.lua and not in the API", path)
	end
end

-- Tables of options, and the classes that describe them.
local function check_fields(name, live)
	same_names(name, fields_of(name), live)
end
check_fields("lesh.RunOpts", set(internal("run_options")))
check_fields("lesh.JobOpts", set(internal("job_options")))
check_fields("lesh.ReactorSpec", set(internal("reactor_fields")))
check_fields("lesh.BuiltinSpec", set(internal("builtin_fields")))
check_fields("lesh.ProviderSpec", set(internal("provider_fields")))
check_fields("lesh.LazySpec", set(internal("lazy_fields")))
check_fields("lesh.SegmentOpts", set(internal("segment_options")))
do  -- a row part has the prompt's options without the style after a failure
	local row = set(internal("segment_options"))
	row.failed = nil
	check_fields("lesh.RowOpts", row)
end
check_fields("lesh.ChromeSettings", set(internal("chrome_keys")))
check_fields("lesh.Chrome", set(internal("chrome_keys")))
check_fields("lesh.TerminalSettings", set(internal("terminal_names")))
do
	local top, popup, doc = {}, { chrome = true }, {}
	for _, name in ipairs(internal("complete_names")) do
		if name:match("^popup%.doc%.") then
			doc[name:sub(11)] = true
		elseif name:match("^popup%.") then
			popup[name:sub(7)] = true
		else
			top[name] = true
		end
	end
	check_fields("lesh.CompleteSettings", top)
	check_fields("lesh.PopupSettings", popup)
	check_fields("lesh.PopupDoc", doc)
end
do
	local caps = {}
	for name in pairs(lesh.term.caps) do
		caps[name] = true
	end
	check_fields("lesh.TermCaps", caps)
	check_fields("lesh.Version", set(lesh.version))
	local kinds = set(lesh.theme.kinds())
	check_fields("lesh.Kinds", set(kinds, { "preset", "dir", "exec", "link" }))
end
check_fields("lesh.RoleStyle", set(internal("spec_attributes"), internal("spec_keys")))
for name in pairs(fields_of("lesh.PanelOptions")) do
	if lesh.api.panel_get("history", "", name) == nil then
		problem("lesh.PanelOptions: '%s' is no option of the history panel", name)
	end
end

-- Constants: each documented one is there, and each the API lists is documented.
local function indexed(verb)
	local out, i = {}, 0
	while true do
		local name = verb(i)
		if name == nil then
			return out
		end
		out[name] = true
		i = i + 1
	end
end
local function check_constants(path, live)
	local documented = fields_of(bound[path])
	same_names(path, documented, live)
	local names = lesh[path:match("%.([%w_]+)$")]
	for name in pairs(documented) do
		counted.constants = counted.constants + 1
		if names[name] == nil then
			problem("%s.%s is nil", path, name)
		end
	end
end
do
	local keys = indexed(lesh.api.key_name)
	for c = 33, 126 do
		keys[string.char(c)] = true
	end
	check_constants("lesh.keys", keys)
	local actions = indexed(lesh.api.action_name)
	for name in pairs(actions) do
		if upvalues.internal_action and upvalues.internal_action(name) then
			actions[name] = nil
		end
	end
	check_constants("lesh.actions", actions)
	check_constants("lesh.keymaps", indexed(lesh.api.keymap_name))
	local options = indexed(lesh.api.option_name)
	options.wordchars = true
	check_constants("lesh.opt", options)
	check_constants("lesh.styles", set(internal("style_codes")))
end
for name in pairs(classes) do
	local event = name:match("^lesh%.Event%.([%w_]+)$")
	if event and not indexed(lesh.api.hook_event_name)[event] then
		problem("%s is no event", name)
	end
end
counted.events = 0
for event in pairs(indexed(lesh.api.hook_event_name)) do
	counted.events = counted.events + 1
	if not classes["lesh.Event." .. event] then
		problem("the event '%s' has no class", event)
	end
end

-- Every `lesh.Name` a type mentions is declared.
local aliases = {}
for name in TYPES:gmatch("%-%-%-@alias ([%w_.]+)") do
	aliases[name] = true
end
for name in TYPES:gmatch("lesh%.[A-Z][%w_.]*[%w_]") do
	if not classes[name] and not aliases[name] then
		problem("%s is used and not declared", name)
	end
end

table.sort(problems)
PROBLEMS = table.concat(problems, "\n")
COUNTS = string.format("%d functions, %d constants, %d events", counted.functions, counted.constants, counted.events)
