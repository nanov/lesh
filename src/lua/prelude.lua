-- lesh.opt, lesh.var, lesh.env and lesh.alias (#276), and lesh.keys,
-- lesh.actions, lesh.keymaps, lesh.keymap, lesh.action, lesh.theme and lesh.run
-- (#259), written over lesh.api (ADR-0013).
--
-- TWO LAYERS. `lesh.api` is one lua_CFunction per shell-state verb
-- (src/runtime/abi.h, src/lua/api.cpp): thin, 1:1, 0-based. This file is the
-- ergonomic layer over it: table forms, type checks before the crossing,
-- warnings for unknown names, provenance. It reaches C only through `api`.
--
-- Loaded once per state, the first time a script touches one of the five.
-- `...` is the `lesh.api` table, `lesh.var`'s and `lesh.env`'s `__index` in C
-- (#446), `debug.getinfo` as the state was created with it, and whether this is a
-- check (`leshper lua check`).
--
-- The checks below run in Lua even though `api` checks types too: here an
-- error can name the user's own line, which a C function called from this
-- file cannot.

local api, var_index, env_index, getinfo, checking = ...

local type, next, error, tostring, setmetatable = type, next, error, tostring, setmetatable
local find, byte, sort, min = string.find, string.byte, table.sort, math.min

-- --- lesh.* helpers ------------------------------------------------------------

-- A RELOAD'S UNDO FOR THIS FILE'S OWN TABLES (#277), and a plugin's load's (#540):
-- `remember(t, k, v)` before each write to a table that mirrors a native one (an
-- action's description, a function's action id, a keymap's id).
local rawget = rawget
local remember = api.remember

-- The file and line of the function `level` frames above the one calling this.
local function caller(level)
	local info = getinfo(level + 2, "Sl")
	if info == nil then
		return nil, 0
	end
	return info.short_src, info.currentline
end

local function warn(file, line, message)
	api.report(file and (file .. ":" .. line .. ": " .. message) or message)
end

local function sorted_keys(t)
	local list = {}
	for k in next, t do
		list[#list + 1] = k
	end
	sort(list)
	return list
end

-- Levenshtein distance, two rows; only on a warning's path.
local function distance(a, b)
	local la, lb = #a, #b
	local prev, cur = {}, {}
	for j = 0, lb do
		prev[j] = j
	end
	for i = 1, la do
		cur[0] = i
		local ca = byte(a, i)
		for j = 1, lb do
			local cost = ca == byte(b, j) and 0 or 1
			cur[j] = min(prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost)
		end
		prev, cur = cur, prev
	end
	return prev[lb]
end

local option_names
local function closest_option(name)
	if option_names == nil then
		option_names = {}
		local i = 0
		while true do
			local s = api.option_name(i)
			if s == nil then
				break
			end
			option_names[#option_names + 1] = s
			i = i + 1
		end
		option_names[#option_names + 1] = "wordchars"
	end
	-- zsh's spelling (#415): case and underscores do not count.
	name = string.lower((string.gsub(name, "_", "")))
	local best, best_d = nil, 3
	for _, candidate in next, option_names do
		local d = distance(name, candidate)
		if d < best_d then
			best, best_d = candidate, d
		end
	end
	return best
end

local function unknown_option(file, line, name, why)
	-- #416: `sound` turned on where there is no audio device stays off.
	if why == "refused" then
		warn(file, line, name .. ": no audio device")
		return
	end
	local near = closest_option(name)
	warn(file, line, "unknown option '" .. name .. "'"
		.. (near and (" (did you mean '" .. near .. "'?)") or ""))
end

-- A failed write: an option zsh will not change (`interactive`, ...), or one
-- that does not exist.
local function option_failed(file, line, name, why)
	if why == "refused" and name == "sound" then
		unknown_option(file, line, name, why)
	elseif why == "refused" then
		warn(file, line, "can't change option '" .. name .. "'")
	else
		unknown_option(file, line, name)
	end
end

local function is_name(name)
	return find(name, "^[A-Za-z_][A-Za-z0-9_]*$") ~= nil
end

-- `alias NAME=value` cuts the name at its first `=`, and a name holding a
-- blank, a quote or an operator could not be typed as a command word.
local function is_alias_name(name)
	return name ~= "" and find(name, "[=%s'\"\\$`|&;<>()]") == nil
end

-- One reused single-entry table for the single forms, so `lesh.opt.x = v`
-- builds no table per statement.
local one = {}

-- --- lesh.opt ------------------------------------------------------------------
--
-- `wordchars` (#375) is the one field that is not a `set -o` option: zsh's
-- `$WORDCHARS`, the editor's word characters, a string. A write goes straight
-- to the editor's table; `api.wordchars_set` says which door wrote last.

local function wordchars_problem(value)
	if type(value) ~= "string" then
		return "lesh.opt: wordchars: value must be a string, not " .. type(value)
	end
	if find(value, "\0", 1, true) ~= nil then
		return "lesh.opt: wordchars: a NUL byte cannot be a word character"
	end
	return nil
end

local function set_wordchars(value)
	local why = api.wordchars_set(value)
	if why ~= nil then
		return "lesh.opt: wordchars: bad " .. why
	end
	return nil
end

local opt = setmetatable({}, {
	__index = function(_, name)
		if type(name) ~= "string" then
			error("lesh.opt: option name must be a string, not " .. type(name), 2)
		end
		if name == "wordchars" then
			return api.wordchars_get()
		end
		local value = api.option_get(name)
		if value == nil then
			local file, line = caller(1)
			unknown_option(file, line, name)
		end
		return value
	end,
	__newindex = function(_, name, value)
		if type(name) ~= "string" then
			error("lesh.opt: option name must be a string, not " .. type(name), 2)
		end
		if name == "wordchars" then
			local why = wordchars_problem(value) or set_wordchars(value)
			if why ~= nil then
				error(why, 2)
			end
			return
		end
		if type(value) ~= "boolean" then
			error("lesh.opt: " .. name .. ": value must be a boolean, not " .. type(value), 2)
		end
		local file, line = caller(1)
		one[name] = value
		local failed, failures = api.option_set(one, file, line)
		one[name] = nil
		if failed ~= 0 then
			option_failed(file, line, name, failures[name])
		end
	end,
	__call = function(_, map)
		if type(map) ~= "table" then
			error("lesh.opt: expected a table, not " .. type(map), 2)
		end
		local wordchars = nil
		for k, v in next, map do
			if type(k) ~= "string" then
				error("lesh.opt: option names must be strings, not " .. type(k), 2)
			end
			if k == "wordchars" then
				local why = wordchars_problem(v)
				if why ~= nil then
					error(why, 2)
				end
				wordchars = v
			elseif type(v) ~= "boolean" then
				error("lesh.opt: " .. k .. ": value must be a boolean, not " .. type(v), 2)
			end
		end
		if wordchars ~= nil then
			local why = set_wordchars(wordchars)
			if why ~= nil then
				error(why, 2)
			end
			-- The options without it: `option_set` takes booleans only. A copy,
			-- at config time, and only for a table that holds `wordchars`.
			local rest = {}
			for k, v in next, map do
				if k ~= "wordchars" then
					rest[k] = v
				end
			end
			map = rest
		end
		local file, line = caller(1)
		local failed, failures = api.option_set(map, file, line)
		if failed ~= 0 then
			for _, name in next, sorted_keys(failures) do
				option_failed(file, line, name, failures[name])
			end
		end
	end,
})

-- --- lesh.banner ---------------------------------------------------------------
--
-- `lesh.banner()` prints the banner, the same function `lesh --banner` calls;
-- `lesh.banner.text()` answers the same bytes. Both at the best depth stdout
-- supports. Called from init.lua, it shows at startup.

local banner = setmetatable({
	text = function()
		return api.banner(true)
	end,
}, {
	__call = function()
		api.banner(false)
	end,
})

-- --- lesh.complete ---------------------------------------------------------------
--
-- The completion settings (#371), Neovim's `setup{}` shape: `lesh.complete{
-- case = "smart", menu = "select" }` merges the given fields over what is set,
-- and `lesh.complete.case = "smart"` / `lesh.complete.case` write and read one,
-- through the same check and the same verb. The values live in the editor's
-- registry and the Tab path reads them there; nothing here is kept.
--
-- THE NAMESPACE. The settings are never raw fields of this table, so every read
-- and write of one reaches `__index`/`__newindex`. A function `lesh.complete`
-- grows later (`provider`, #308) is a raw field and wins over the proxy, and
-- the two name sets are disjoint.

local complete_names = {
	"case", "fuzzy", "menu", "auto", "colors", "groups", "dirs_first", "preselect", "enter", "popup",
	"popup.columns", "popup.row", "popup.max_width", "popup.max_height", "popup.placement",
	"popup.scrollbar", "popup.doc", "popup.doc.enabled", "popup.doc.max_width", "popup.doc.max_height",
}
local complete_values = {
	case = "'sensitive', 'insensitive' or 'smart'",
	menu = "'select', 'cycle', 'list', 'below' or 'popup'",
	colors = "'ls' or 'none'",
	fuzzy = "true or false",
	auto = "true or false",
	groups = "true or false",
	dirs_first = "true or false",
	preselect = "true or false",
	enter = "'moved', 'accept' or 'line'",
	popup = "a table",
	["popup.columns"] = "a list of column groups such as { {'kind'}, {'label', 'description', gap = 1} }"
		.. " of 'kind', 'label', 'description', 'source' and 'origin', each at most once, 'label' among them",
	["popup.row"] = "a preset ('minimal', 'short', 'medium' or 'long') or a row template such as"
		.. " '{kind} {label:match} {description:extra}' of 'kind', 'label', 'description', 'source'"
		.. " and 'origin', 'label' among them",
	["popup.max_width"] = "a fraction of the screen in (0, 1] or a number of cells from 2 to 1000",
	["popup.max_height"] = "a number from 1 to 100",
	["popup.placement"] = "'below' or 'above'",
	["popup.scrollbar"] = "true or false",
	["popup.doc"] = "a table or a boolean",
	["popup.doc.enabled"] = "true or false",
	["popup.doc.max_width"] = "a number from 8 to 500",
	["popup.doc.max_height"] = "a number from 1 to 100",
}

-- THE POPUP'S TABLE (#381) crosses as dotted settings: `popup = { max_height =
-- 8, doc = { enabled = true } }` is `popup.max_height = "8"` and
-- `popup.doc.enabled = true`, and `columns` is spelled `kind;label,description`
-- (groups by `;`, columns by `,`, a group's gap as `:N`). The C side checks
-- every one; a value this cannot spell crosses as a table and answers "type".
-- The chrome's readers and writers (`lesh.ui` below); `lesh.complete` takes
-- the popup's.
local chrome_read, chrome_prepare

local function spell_columns(columns)
	if type(columns) ~= "table" or #columns == 0 then
		return columns
	end
	local groups = {}
	for i = 1, #columns do
		local group = columns[i]
		if type(group) == "string" then
			group = { group }
		end
		if type(group) ~= "table" or #group == 0 then
			return ""
		end
		local names = {}
		for k = 1, #group do
			if type(group[k]) ~= "string" then
				return ""
			end
			names[k] = group[k]
		end
		local spelled = table.concat(names, ",")
		if group.gap ~= nil then
			spelled = spelled .. ":" .. tostring(group.gap)
		end
		groups[i] = spelled
	end
	return table.concat(groups, ";")
end

local function unspell_columns(spelled)
	local columns = {}
	for group in string.gmatch(spelled, "[^;]+") do
		local names, gap = string.match(group, "^([^:]*):?(%d*)$")
		local one = {}
		for name in string.gmatch(names or "", "[^,]+") do
			one[#one + 1] = name
		end
		if gap ~= nil and gap ~= "" then
			one.gap = tonumber(gap)
		end
		columns[#columns + 1] = one
	end
	return columns
end

local function spell_setting(value)
	if type(value) == "number" then
		return tostring(value)
	end
	return value
end

-- `map` as the door takes it, and each crossing key's value as the user wrote
-- it, for the error message.
local function flatten_complete(map)
	local flat, shown = {}, {}
	for key, value in next, map do
		if key == "popup" and type(value) == "table" then
			for pkey, pvalue in next, value do
				local name = "popup." .. tostring(pkey)
				if pkey == "doc" and type(pvalue) == "table" then
					for dkey, dvalue in next, pvalue do
						local dname = "popup.doc." .. tostring(dkey)
						flat[dname], shown[dname] = spell_setting(dvalue), dvalue
					end
				elseif pkey == "doc" and type(pvalue) == "boolean" then
					flat["popup.doc.enabled"], shown["popup.doc.enabled"] = pvalue, pvalue
				elseif pkey == "columns" then
					flat[name], shown[name] = spell_columns(pvalue), pvalue
				elseif pkey == "chrome" then
					flat[name] = nil   -- the popup's chrome is LESH_POPUP_CHROME
				else
					flat[name], shown[name] = spell_setting(pvalue), pvalue
				end
			end
		else
			flat[key], shown[key] = value, value
		end
	end
	return flat, shown
end

local function popup_settings()
	local get = api.complete_get
	return {
		columns = unspell_columns(get("popup.columns")),
		row = get("popup.row"),
		max_width = tonumber(get("popup.max_width")),
		max_height = tonumber(get("popup.max_height")),
		placement = get("popup.placement"),
		scrollbar = get("popup.scrollbar"),
		chrome = chrome_read("popup"),
		doc = {
			enabled = get("popup.doc.enabled"),
			max_width = tonumber(get("popup.doc.max_width")),
			max_height = tonumber(get("popup.doc.max_height")),
		},
	}
end

local function complete_error(key, why, value, level)
	local name = tostring(key)
	if why == "name" then
		local best, best_d = nil, 3
		if type(key) == "string" then
			for _, candidate in next, complete_names do
				local d = distance(key, candidate)
				if d < best_d then
					best, best_d = candidate, d
				end
			end
		end
		error("lesh.complete: unknown setting '" .. name .. "'"
			.. (best and (" (did you mean '" .. best .. "'?)") or ""), level + 1)
	end
	error("lesh.complete: " .. name .. ": expected " .. (complete_values[name] or "a valid value")
		.. ", not " .. (type(value) == "string" and ("'" .. value .. "'") or type(value)), level + 1)
end

local function complete_apply(map, level)
	local write_chrome
	if type(map.popup) == "table" and map.popup.chrome ~= nil then
		write_chrome = chrome_prepare("popup", map.popup.chrome, "lesh.complete: popup.chrome")
	end
	-- `row` and `columns` spell one setting (#414); which one a table means
	-- cannot hang on the order `next` visits them in.
	if type(map.popup) == "table" and map.popup.row ~= nil and map.popup.columns ~= nil then
		error("lesh.complete: popup: give 'row' or 'columns', not both", level + 1)
	end
	local flat, shown = flatten_complete(map)
	local bad, why = api.complete_set(flat)
	if bad ~= nil then
		complete_error(bad, why, shown[bad], level + 1)
	end
	if write_chrome ~= nil then
		write_chrome(level + 1)
	end
end

local complete = setmetatable({}, {
	__index = function(_, name)
		if name == "popup" then
			return popup_settings()
		end
		local value, why = api.complete_get(type(name) == "string" and name or "")
		if why ~= nil then
			complete_error(name, why, nil, 2)
		end
		return value
	end,
	__newindex = function(_, name, value)
		if value == nil then
			local _, unknown = api.complete_get(type(name) == "string" and name or "")
			complete_error(name, name == "popup" and "type" or unknown or "type", nil, 2)
		end
		complete_apply({ [name] = value }, 2)
	end,
	__call = function(_, map)
		if type(map) ~= "table" then
			error("lesh.complete: expected a table, not " .. type(map), 2)
		end
		complete_apply(map, 2)
	end,
})

-- --- lesh.terminal ---------------------------------------------------------------
--
-- The terminal integration (#405), `lesh.complete`'s shape: `lesh.terminal{
-- title = false, cursor = true }` merges the given fields over what is set,
-- `lesh.terminal.cursor = true` and `lesh.terminal.cursor` write and read one.
-- Every setting is a boolean but `notify`, which is a number of seconds
-- (`true` ten, `false`, 0 or nil off); the host reads them at every prompt.

local terminal
do
local terminal_names = {
	"marks", "cwd", "title", "cursor", "steady", "status", "resume", "progress", "notify", "protocols",
}

local function terminal_error(key, why, value, level)
	local name = tostring(key)
	if why == "name" then
		local best, best_d = nil, 3
		if type(key) == "string" then
			for _, candidate in next, terminal_names do
				local d = distance(key, candidate)
				if d < best_d then
					best, best_d = candidate, d
				end
			end
		end
		error("lesh.terminal: unknown setting '" .. name .. "'"
			.. (best and (" (did you mean '" .. best .. "'?)") or ""), level + 1)
	end
	local shown = type(value) == "string" and ("'" .. value .. "'")
		or type(value) == "number" and tostring(value) or type(value)
	if key == "notify" then
		error("lesh.terminal: notify: expected a number of seconds from 0 to 4294967, true or false, not "
			.. shown, level + 1)
	end
	error("lesh.terminal: " .. name .. ": expected true or false, not " .. shown, level + 1)
end

local function terminal_apply(map, level)
	local bad, why = api.terminal_set(map)
	if bad ~= nil then
		terminal_error(bad, why, map[bad], level + 1)
	end
end

terminal = setmetatable({}, {
	__index = function(_, name)
		local value, why = api.terminal_get(type(name) == "string" and name or "")
		if why ~= nil then
			terminal_error(name, why, nil, 2)
		end
		return value
	end,
	__newindex = function(_, name, value)
		if value == nil and name == "notify" then
			value = false
		end
		if value == nil then
			local _, unknown = api.terminal_get(type(name) == "string" and name or "")
			terminal_error(name, unknown or "type", nil, 2)
		end
		terminal_apply({ [name] = value }, 2)
	end,
	__call = function(_, map)
		if type(map) ~= "table" then
			error("lesh.terminal: expected a table, not " .. type(map), 2)
		end
		terminal_apply(map, 2)
	end,
})
end

-- --- lesh.var and lesh.env -------------------------------------------------------

-- The variables the shell refuses anything but a count for (#262), checked here
-- so a bad value raises before the crossing, with the shell's own wording.
local counts = { SAVEHIST = true, HISTSIZE = true }

local function variables(which, index, set)
	local function check(name, value)
		if type(name) ~= "string" or not is_name(name) then
			error(which .. ": " .. tostring(name) .. ": bad variable name", 3)
		end
		local t = type(value)
		if t ~= "string" and t ~= "number" and value ~= false then
			error(which .. ": " .. name .. ": value must be a string, a number, false or nil, not "
				.. t, 3)
		end
		if counts[name] and value ~= false then
			local text = t == "number" and string.format("%.14g", value) or value
			if not text:match("^%d+$") then
				error(which .. ": " .. name .. ": '" .. text .. "' is not a non-negative integer", 3)
			end
		end
	end
	-- A readonly variable raises AFTER the crossing, the rest applied: the first
	-- by name, so the message does not depend on table order.
	local function refused(failures)
		local name = sorted_keys(failures)[1]
		local why = failures[name] == "inval" and "bad variable name" or "is read only"
		error(which .. ": " .. name .. ": " .. why, 3)
	end
	return setmetatable({}, {
		__index = index,
		__newindex = function(_, name, value)
			if value == nil then
				value = false
			end
			check(name, value)
			local file, line = caller(1)
			one[name] = value
			local failed, failures = set(one, file, line)
			one[name] = nil
			if failed ~= 0 then
				refused(failures)
			end
		end,
		__call = function(_, map)
			if type(map) ~= "table" then
				error(which .. ": expected a table, not " .. type(map), 2)
			end
			for k, v in next, map do
				check(k, v)
			end
			local file, line = caller(1)
			local failed, failures = set(map, file, line)
			if failed ~= 0 then
				refused(failures)
			end
		end,
	})
end

local var = variables("lesh.var", var_index, api.var_set)
local env = variables("lesh.env", env_index, api.env_set)

-- --- lesh.alias ------------------------------------------------------------------

local function check_alias(name, value)
	if type(name) ~= "string" or not is_alias_name(name) then
		error("lesh.alias: " .. tostring(name) .. ": bad alias name", 3)
	end
	if type(value) ~= "string" and value ~= false then
		error("lesh.alias: " .. name .. ": value must be a string, false or nil, not "
			.. type(value), 3)
	end
end

local function unknown_aliases(file, line, failures)
	for _, name in next, sorted_keys(failures) do
		warn(file, line, "unknown alias '" .. name .. "'")
	end
end

local alias = setmetatable({}, {
	__index = function(_, name)
		if type(name) ~= "string" then
			error("lesh.alias: alias name must be a string, not " .. type(name), 2)
		end
		return (api.alias_get(name))
	end,
	__newindex = function(_, name, value)
		if value == nil then
			value = false
		end
		check_alias(name, value)
		local file, line = caller(1)
		one[name] = value
		local failed, failures = api.alias_set(one, file, line)
		one[name] = nil
		if failed ~= 0 then
			unknown_aliases(file, line, failures)
		end
	end,
	__call = function(_, map)
		if type(map) ~= "table" then
			error("lesh.alias: expected a table, not " .. type(map), 2)
		end
		for k, v in next, map do
			check_alias(k, v)
		end
		local file, line = caller(1)
		local failed, failures = api.alias_set(map, file, line)
		if failed ~= 0 then
			unknown_aliases(file, line, failures)
		end
	end,
})

-- --- keys, actions and keymaps (#259) ----------------------------------------------
--
-- A KEY IS ONE INTEGER (abi.h "Key codes"): the base key in the low bits and
-- four modifiers above, each with a guard bit that adding it twice carries
-- into. `lesh.keys` holds base keys, the modifiers and the two classes, fetched
-- from the editor's own table (`api.key_lookup`) on first touch and then kept
-- in the table - there is no second copy of the table to drift. `K(...)` ORs
-- its arguments: no allocation, order-free, a repeated modifier harmless.
--
-- Keymaps and actions are integer ids too. A binding carries integers only;
-- strings are sugar resolved here, once, at config time.

local bor, band = bit.bor, bit.band
local gmatch, lower, upper, gsub, sub = string.gmatch, string.lower, string.upper, string.gsub, string.sub
local select = select

local function names_from(fetch)
	local list, i = {}, 0
	while true do
		local s = fetch(i)
		if s == nil then
			return list
		end
		list[#list + 1] = s
		i = i + 1
	end
end

local function closest(name, list)
	local best, best_d = nil, 3
	for _, candidate in next, list do
		local d = distance(name, candidate)
		if d < best_d then
			best, best_d = candidate, d
		end
	end
	return best
end

local function hint(near)
	return near and (" (did you mean '" .. near .. "'?)") or ""
end

local function unknown(file, line, what, name, list)
	warn(file, line, "unknown " .. what .. " '" .. tostring(name) .. "'" .. hint(closest(name, list)))
end

local CTRL, ALT, SHIFT, SUPER =
	api.key_lookup("ctrl"), api.key_lookup("alt"), api.key_lookup("shift"), api.key_lookup("super")
local GUARDS = (CTRL + ALT + SHIFT + SUPER) * 2
local MODIFIERS = CTRL + ALT + SHIFT + SUPER
local LOW_A, LOW_Z = byte("a"), byte("z")

local key_names
local keys = setmetatable({}, {
	__index = function(t, name)
		if type(name) ~= "string" then
			error("lesh.keys: key name must be a string, not " .. type(name), 2)
		end
		local code = api.key_lookup(name)
		if code == nil then
			key_names = key_names or names_from(api.key_name)
			local file, line = caller(1)
			unknown(file, line, "key", name, key_names)
			return nil
		end
		rawset(t, name, code)
		return code
	end,
	__call = function(_, ...)
		return bor(0, ...)
	end,
})

local modifier_words = {
	ctrl = CTRL, control = CTRL, c = CTRL,
	alt = ALT, meta = ALT, option = ALT, a = ALT, m = ALT,
	shift = SHIFT, s = SHIFT,
	super = SUPER, cmd = SUPER,
}

-- "ctrl+g", "alt+Left", "ctrl++": one chord to one code, or nil and why.
local function parse_chord(chord)
	local code, rest = 0, chord
	while true do
		local plus = find(rest, "+", 2, true)
		if plus == nil then
			break
		end
		local word = sub(rest, 1, plus - 1)
		local m = modifier_words[lower(word)]
		if m == nil then
			return nil, "unknown modifier '" .. word .. "'"
		end
		code = bor(code, m)
		rest = sub(rest, plus + 1)
	end
	local base = api.key_lookup(rest)
	if base == nil and #rest > 1 then
		base = api.key_lookup(lower(rest))
	end
	if base == nil then
		key_names = key_names or names_from(api.key_name)
		return nil, "unknown key '" .. rest .. "'" .. hint(closest(lower(rest), key_names))
	end
	return bor(code, base)
end

-- Appends the codes `k` stands for to `out`: a code is one, a string may be a
-- space-separated sequence. Answers the count, or nil and why.
local function codes_of(k, out)
	if type(k) == "number" then
		out[#out + 1] = k
		return 1
	end
	local n = 0
	for chord in gmatch(k, "%S+") do
		local code, why = parse_chord(chord)
		if code == nil then
			return nil, why
		end
		out[#out + 1] = code
		n = n + 1
	end
	if n == 0 then
		return nil, "empty key"
	end
	return n
end

local function check_key(k, who, level)
	local t = type(k)
	if t ~= "number" and t ~= "string" then
		error(who .. ": a key must be a key code or a string, not " .. t, level or 3)
	end
	if t == "number" and band(k, GUARDS) ~= 0 then
		error(who .. ": modifier given twice (use K(...), which ORs, rather than +)", level or 3)
	end
end

local function check_action(a, who)
	local t = type(a)
	if t ~= "number" and t ~= "string" and t ~= "function" and a ~= false then
		error(who .. ": an action must be an id, a name, a function or false, not " .. t, 3)
	end
end

local function check_map(m, who, level)
	local t = type(m)
	if t ~= "number" and t ~= "string" then
		error(who .. ": a keymap must be an id or a name, not " .. t, level or 3)
	end
end

local action_names, keymap_names

local actions = setmetatable({}, {
	__index = function(t, name)
		if type(name) ~= "string" then
			error("lesh.actions: action name must be a string, not " .. type(name), 2)
		end
		local id = api.action_id(name)
		if id == nil then
			action_names = names_from(api.action_name)
			local file, line = caller(1)
			unknown(file, line, "action", name, action_names)
			return nil
		end
		rawset(t, name, id)
		return id
	end,
})

local keymaps = setmetatable({}, {
	__index = function(t, name)
		if type(name) ~= "string" then
			error("lesh.keymaps: keymap name must be a string, not " .. type(name), 2)
		end
		local id = api.keymap_id(name)
		if id == nil then
			keymap_names = names_from(api.keymap_name)
			local file, line = caller(1)
			unknown(file, line, "keymap", name, keymap_names)
			return nil
		end
		rawset(t, name, id)
		return id
	end,
})

local function resolve_map(m, file, line)
	if type(m) == "number" then
		return m
	end
	local id = rawget(keymaps, m) or api.keymap_id(m)
	if id == nil then
		keymap_names = names_from(api.keymap_name)
		unknown(file, line, "keymap", m, keymap_names)
	end
	return id
end

-- A Lua function bound to a key is registered ONCE as an action; binding it
-- again reuses the id. Weak keys (#315): a function no action holds any more -
-- the one a reload replaced - is not kept alive by this table.
local function_actions = setmetatable({}, { __mode = "k" })
local next_function = 0

local function resolve_action(a, label, file, line)
	if a == false then
		return 0
	end
	local t = type(a)
	if t == "number" then
		return a
	end
	if t == "string" then
		local id = api.action_id(a)
		if id == nil then
			action_names = names_from(api.action_name)
			unknown(file, line, "action", a, action_names)
		end
		return id
	end
	local id = function_actions[a]
	if id == nil then
		-- A RELOAD REUSES THE NAME (#277) the same statement's function got from
		-- the load before, so the key keeps one action rather than a new
		-- `lua_key_<n>` per reload.
		local name = file and api.action_reuse(file, line, label) or nil
		if name == nil then
			next_function = next_function + 1
			name = "lua_key_" .. next_function
		end
		local why
		id, why = api.action_register(name, a, file, line, label)
		if id == nil then
			warn(file, line, "cannot bind a function: " .. tostring(why) .. " (no line editor)")
			return nil
		end
		remember(function_actions, a, id)
		function_actions[a] = id
	end
	return id
end

-- Ctrl+Shift+letter needs the kitty keyboard protocol: without it the
-- terminal sends Ctrl+letter for both. Before the terminal has answered the
-- query - init.lua runs before the first prompt asks - the warning waits for the
-- answer and is printed then only if it is legacy (#281).
local function warn_chords(codes, from, n, label, file, line)
	for i = from, from + n - 1 do
		local c = codes[i]
		local base = band(c, 0x1FFFFF)
		if band(c, CTRL) ~= 0 and band(c, SHIFT) ~= 0 and base >= LOW_A and base <= LOW_Z then
			local protocol = api.keyboard_protocol()
			if protocol ~= "kitty" then
				local message = tostring(label) .. ": ctrl+shift+" .. string.char(base)
					.. " needs the kitty keyboard protocol, which this terminal did not report;"
					.. " it will arrive as ctrl+" .. string.char(base)
				if protocol == "unknown" then
					api.keyboard_defer(file and (file .. ":" .. line .. ": " .. message) or message)
				else
					warn(file, line, message)
				end
			end
			return
		end
	end
end

-- One entry onto the flat list `api.keymap_bind` takes. False when it was
-- skipped with a warning.
local function add_entry(flat, map, keys_list, action, label, file, line)
	local map_id = resolve_map(map, file, line)
	if map_id == nil then
		return false
	end
	local codes = {}
	for i = 1, #keys_list do
		local n, why = codes_of(keys_list[i], codes)
		if n == nil then
			warn(file, line, label .. ": " .. why)
			return false
		end
	end
	local action_id = resolve_action(action, label, file, line)
	if action_id == nil then
		return false
	end
	warn_chords(codes, 1, #codes, label, file, line)
	flat[#flat + 1] = map_id
	flat[#flat + 1] = action_id
	flat[#flat + 1] = #codes
	for i = 1, #codes do
		flat[#flat + 1] = codes[i]
	end
	return true
end

local function label_of(keys_list)
	local parts = {}
	for i = 1, #keys_list do
		parts[i] = tostring(keys_list[i])
	end
	return table.concat(parts, " ")
end

local function bind_flat(flat, labels, file, line)
	if #flat == 0 then
		return
	end
	local failed, failures = api.keymap_bind(flat, file, line)
	if failed == nil then
		warn(file, line, "no line editor to bind keys in")
		return
	end
	if failed ~= 0 then
		for i, status in next, failures do
			warn(file, line, labels[i] .. ": " .. (status == "inval" and "not a key that can be bound"
				or "unknown keymap or action"))
		end
	end
end

local keymap = setmetatable({
	-- set(map, key, action) or set(map, action, k1, k2, ...)
	set = function(map, a, b, ...)
		check_map(map, "lesh.keymap.set")
		local key_list, action
		if select("#", ...) == 0 then
			check_key(a, "lesh.keymap.set")
			check_action(b, "lesh.keymap.set")
			key_list, action = { a }, b
		else
			check_action(a, "lesh.keymap.set")
			key_list, action = { b, ... }, a
			for i = 1, #key_list do
				check_key(key_list[i], "lesh.keymap.set")
			end
		end
		local file, line = caller(1)
		local flat = {}
		local label = label_of(key_list)
		if add_entry(flat, map, key_list, action, label, file, line) then
			bind_flat(flat, { label }, file, line)
		end
	end,

	new = function(name, copy_of)
		if type(name) ~= "string" or name == "" then
			error("lesh.keymap.new: name must be a non-empty string", 2)
		end
		local from = 0
		if copy_of ~= nil then
			check_map(copy_of, "lesh.keymap.new")
			from = type(copy_of) == "number" and copy_of or api.keymap_id(copy_of)
			if from == nil then
				error("lesh.keymap.new: no keymap '" .. copy_of .. "' to copy", 2)
			end
		end
		local id, why = api.keymap_create(name, from)
		if id == nil then
			error("lesh.keymap.new: " .. name .. ": " .. tostring(why), 2)
		end
		remember(keymaps, name, id)
		rawset(keymaps, name, id)
		return id
	end,

	-- list(map): every binding in the keymap, in table order, with the
	-- file:line of the Lua statement that bound it (#277).
	list = function(map)
		check_map(map, "lesh.keymap.list")
		local id = type(map) == "number" and map or (rawget(keymaps, map) or api.keymap_id(map))
		local list = id ~= nil and api.keymap_list(id) or nil
		if list == nil then
			error("lesh.keymap.list: unknown keymap '" .. tostring(map) .. "'", 2)
		end
		return list
	end,
}, {
	-- lesh.keymap{ [map] = { [key] = action, ... }, ... }: one crossing.
	__call = function(_, spec)
		if type(spec) ~= "table" then
			error("lesh.keymap: expected a table, not " .. type(spec), 2)
		end
		for map, entries in next, spec do
			check_map(map, "lesh.keymap")
			if type(entries) ~= "table" then
				error("lesh.keymap: the entries of a keymap must be a table, not " .. type(entries), 2)
			end
			for k, a in next, entries do
				check_key(k, "lesh.keymap")
				check_action(a, "lesh.keymap")
			end
		end
		local file, line = caller(1)
		local flat, labels = {}, {}
		for map, entries in next, spec do
			for k, a in next, entries do
				local label = tostring(k)
				if add_entry(flat, map, { k }, a, label, file, line) then
					labels[#labels + 1] = label
				end
			end
		end
		bind_flat(flat, labels, file, line)
	end,
})

-- --- lesh.action ----------------------------------------------------------------

local action_descriptions = {}

-- Plumbing, not something to bind: the resume every suspended binding comes
-- back through, the action each Lua timer fires, and a lazy key's placeholder.
local function internal_action(name)
	return name == "lua_resume" or find(name, "^lua_timer_%d+$") ~= nil
		or find(name, "^lazy_key_%d+$") ~= nil
end

local action = setmetatable({
	-- list(): every registered action but the `.name` originals and lesh's
	-- plumbing, by name, with the description and file:line of a Lua one (#277).
	list = function()
		local list = {}
		for _, name in next, names_from(api.action_name) do
			if byte(name, 1) ~= 46 and not internal_action(name) then
				local file, line = api.action_origin(name)
				list[#list + 1] = { name = name, desc = action_descriptions[name], file = file, line = line }
			end
		end
		return list
	end,
}, {
	__call = function(_, spec)
		if type(spec) ~= "table" then
			error("lesh.action: expected a table, not " .. type(spec), 2)
		end
		local name, run, desc = spec.name, spec.run, spec.desc
		if type(name) ~= "string" or find(name, "^[a-z][a-z0-9_]*$") == nil then
			error("lesh.action: name must be snake_case, not " .. tostring(name), 2)
		end
		if type(run) ~= "function" then
			error("lesh.action: " .. name .. ": run must be a function, not " .. type(run), 2)
		end
		if desc ~= nil and type(desc) ~= "string" then
			error("lesh.action: " .. name .. ": desc must be a string, not " .. type(desc), 2)
		end
		local file, line = caller(1)
		local id, why = api.action_register(name, run, file, line, name)
		if id == nil then
			warn(file, line, "lesh.action: " .. name .. ": " .. tostring(why) .. " (no line editor)")
			return nil
		end
		remember(action_descriptions, name, desc)
		action_descriptions[name] = desc
		remember(actions, name, id)
		rawset(actions, name, id)
		return id
	end,
})

-- --- lesh.theme -----------------------------------------------------------------
--
-- A slot's style is the `LESH_COLOR_<SLOT>` variable the loop reads, written
-- here; `command.unknown` is `LESH_COLOR_COMMAND_UNKNOWN`.

local function color_variable(slot)
	return "LESH_COLOR_" .. upper((gsub(slot, "[^a-z0-9]", "_")))
end

-- A `lesh.styles` value as the grammar's spelling (#260); set below.
local style_to_spec

-- A colour of a role spec table: a string as the grammar spells it ("bg",
-- "ui.float.bg", "#1e1e2e", "red", "8"), a palette number, or a derivation
-- `{ from = <colour>, darken = 0.06 }` (lighten, elevate, saturate,
-- desaturate the same; elevate also takes -1..0, which sinks), `{ from = a,
-- mix = b, amount = t }` or `{ from = fg, over = bg,
-- alpha = t }`, nested as deep as wanted. Compiled to the spec grammar.
local spec_of_table
do
local derive_ops = { "darken", "lighten", "elevate", "saturate", "desaturate" }

local function amount_text(value, who, signed)
	local low = signed and -1 or 0
	if type(value) ~= "number" or value ~= value or value < low or value > 1 then
		error(who .. ": an amount is a number from " .. low .. " to 1, not " .. tostring(value), 4)
	end
	local text = string.format("%.6f", value):gsub("0+$", ""):gsub("%.$", "")
	return text
end

local function color_text(value, who)
	local t = type(value)
	if t == "string" then
		return value
	elseif t == "number" then
		return tostring(math.floor(value))
	elseif t ~= "table" then
		error(who .. ": a colour is a string, a palette number or a table, not " .. t, 4)
	end
	if value.from == nil then
		error(who .. ": a derived colour needs 'from'", 4)
	end
	local base = color_text(value.from, who)
	if value.mix ~= nil then
		return "mix(" .. base .. "," .. color_text(value.mix, who) .. "," .. amount_text(value.amount, who) .. ")"
	end
	if value.over ~= nil then
		return "alpha(" .. base .. "," .. color_text(value.over, who) .. "," .. amount_text(value.alpha, who) .. ")"
	end
	local op, amount
	for _, name in ipairs(derive_ops) do
		if value[name] ~= nil then
			if op ~= nil then
				error(who .. ": one of darken, lighten, elevate, saturate or desaturate, not both " .. op .. " and " .. name, 4)
			end
			op, amount = name, value[name]
		end
	end
	if op == nil then
		return "lighten(" .. base .. ",0)"
	end
	return op .. "(" .. base .. "," .. amount_text(amount, who, op == "elevate") .. ")"
end

local spec_attributes = { "bold", "dim", "italic", "underline", "undercurl", "strikethrough", "reverse" }
local spec_keys = { fg = true, bg = true }
for _, word in ipairs(spec_attributes) do
	spec_keys[word] = true
end

-- A role spec table, `{ fg = ..., bg = ..., bold = true }`, as the grammar
-- spells it: what `LESH_COLOR_<ROLE>` holds.
spec_of_table = function(t, who)
	for key in next, t do
		if not spec_keys[key] then
			error(who .. ": unknown key '" .. tostring(key) .. "' (fg, bg or an attribute)", 4)
		end
	end
	local parts = {}
	local fg = t.fg ~= nil and color_text(t.fg, who) or nil
	local bg = t.bg ~= nil and color_text(t.bg, who) or nil
	if fg ~= nil or bg ~= nil then
		parts[1] = (fg or "") .. (bg ~= nil and ("+" .. bg) or "")
	end
	for _, word in ipairs(spec_attributes) do
		if t[word] then
			parts[#parts + 1] = word
		end
	end
	return table.concat(parts, ".")
end
end

local function check_styles(map)
	for slot, style in next, map do
		if type(style) == "table" then
			style = spec_of_table(style, "lesh.theme.set: " .. tostring(slot))
			map[slot] = style
		end
		if type(style) == "number" then
			local spec = style_to_spec(style)
			if spec == nil then
				error("lesh.theme.set: " .. tostring(slot) .. ": not a style: " .. style, 3)
			end
			map[slot] = spec
			style = spec
		end
		if type(slot) ~= "string" or slot == "" then
			error("lesh.theme.set: a slot must be a non-empty string, not " .. type(slot), 3)
		end
		if type(style) ~= "string" then
			error("lesh.theme.set: " .. slot .. ": a style must be a lesh.styles value or a string, not "
				.. type(style), 3)
		end
	end
	local bad, at, why = api.theme_spec_check(map)
	if bad ~= nil then
		if why == "cycle" then
			error("lesh.theme.set: " .. bad .. ": '" .. map[bad] .. "' derives from itself", 3)
		end
		error("lesh.theme.set: " .. bad .. ": not a style: '" .. map[bad] .. "' (at byte " .. (at + 1) .. ")", 3)
	end
end

-- THE KIND GLYPHS (#381): one table for every row that shows a kind - the
-- completion popup, and the other panels, `ls` and the prompt as they take it.
-- `lesh.theme.kinds("nerd")`, `lesh.theme.kinds{ preset = "letters", dir = "D" }`,
-- and `lesh.theme.kinds()` for the glyphs drawn now.
local kind_list = "preset, command, file, directory (dir), executable (exec), symlink (link), option,"
	.. " variable or branch"

local function theme_kinds(arg)
	if arg == nil then
		return api.theme_kinds_get()
	end
	local map = arg
	if type(arg) == "string" then
		map = { preset = arg }
	elseif type(arg) ~= "table" then
		error("lesh.theme.kinds: expected a preset name or a table, not " .. type(arg), 2)
	end
	local bad, why = api.theme_kinds(map)
	if bad == nil then
		return
	end
	local value = map[bad]
	local shown = type(value) == "string" and ("'" .. value .. "'") or type(value)
	if why == "name" then
		error("lesh.theme.kinds: unknown kind '" .. tostring(bad) .. "' (expected " .. kind_list .. ")", 2)
	elseif bad == "preset" then
		error("lesh.theme.kinds: preset: expected 'letters' or 'nerd', not " .. shown, 2)
	end
	error("lesh.theme.kinds: " .. bad .. ": expected a glyph of at most 16 bytes with no control"
		.. " character, or '' for the preset's, not " .. shown, 2)
end

local theme = {
	kinds = theme_kinds,
	set = function(slot, style)
		local map = slot
		if type(slot) ~= "table" or style ~= nil then
			map = { [slot] = style }
		end
		check_styles(map)
		local vars = {}
		for s, v in next, map do
			vars[color_variable(s)] = v
		end
		local file, line = caller(1)
		api.var_set(vars, file, line)
	end,
}

-- --- lesh.color (#381 follow-up) -----------------------------------------------
--
-- Pure colour maths on "#rrggbb" strings, in OKLab: the same functions a
-- derived spec runs when the theme changes.

local color, ui
do
-- `last` is the number's place among the arguments.
local function color_answer(op, last, out, bad)
	if out == nil then
		error("lesh.color." .. op .. ": argument " .. bad .. ": expected "
			.. (bad == last and (op == "elevate" and "a number from -1 to 1" or "a number from 0 to 1")
				or "a colour '#rrggbb'"), 3)
	end
	return out
end

local function color_op(op)
	return function(a, t)
		local out = color_answer(op, 2, api.color_op(op, a, t))
		return out   -- no tail call: an error counts frames
	end
end

local function color_pair_op(op, verb)
	return function(a, b, t)
		local out = color_answer(op, 3, api.color_op(verb, a, b, t))
		return out
	end
end

color = {
	darken = color_op("darken"),
	lighten = color_op("lighten"),
	elevate = color_op("elevate"),
	saturate = color_op("saturate"),
	desaturate = color_op("desaturate"),
	mix = color_pair_op("mix", "mix"),
	alpha_over = color_pair_op("alpha_over", "alpha"),
	-- A role as the theme resolves it now: { fg, bg, attrs }, each colour
	-- "#rrggbb" when its RGB is known, a palette number when only the slot
	-- is, nil for the terminal's own.
	get = function(role)
		if type(role) ~= "string" then
			error("lesh.color.get: expected a role name, not " .. type(role), 2)
		end
		return api.color_get(role)
	end,
}

-- --- lesh.ui: the chrome (#381 follow-up) ----------------------------------------
--
-- `lesh.ui{ border = "rounded", padding = 1 }` sets the chrome every floating
-- UI wears (Neovim's `winborder`); `lesh.ui()` reads it. The table compiles to
-- the `LESH_UI_CHROME` variable's words, and merges into what it holds: a key
-- given replaces that key, `false` drops it, the others stay.

local chrome_keys = {
	border = true, padding = true, shadow = true, marker = true, scrollbar = true,
	title_align = true, footer_align = true,
}

local chrome_order = {
	"border", "padding", "shadow", "marker", "track", "thumb", "title_align", "footer_align",
}

local function chrome_words(text)
	local words = {}
	for word in string.gmatch(text or "", "%S+") do
		local key = word:match("^([^=]*)=")
		if key ~= nil then
			words[key] = word
		end
	end
	return words
end

-- `t` merged into `current`, as the variable's text.
local function chrome_text(t, current, who)
	if type(t) ~= "table" then
		error(who .. ": expected a table, not " .. type(t), 4)
	end
	local words = chrome_words(current)
	local function put(key, word)
		words[key] = word
	end
	for key, value in next, t do
		if not chrome_keys[key] then
			error(who .. ": unknown key '" .. tostring(key)
				.. "' (border, padding, shadow, marker, scrollbar, title_align or footer_align)", 4)
		end
		if value == false and key ~= "shadow" then
			words[key] = nil
			if key == "scrollbar" then
				words.track, words.thumb = nil, nil
			end
		elseif key == "border" then
			if type(value) == "table" then
				if #value ~= 8 then
					error(who .. ": border: a style name or a list of eight glyphs", 4)
				end
				put("border", "border=" .. table.concat(value, ","))
			else
				put("border", "border=" .. tostring(value))
			end
		elseif key == "padding" then
			if type(value) == "table" then
				put("padding", "padding=" .. table.concat(value, ","))
			else
				put("padding", "padding=" .. tostring(value))
			end
		elseif key == "shadow" then
			put("shadow", "shadow=" .. (value and "on" or "off"))
		elseif key == "scrollbar" then
			if type(value) ~= "table" then
				error(who .. ": scrollbar: expected { track = ..., thumb = ... }", 4)
			end
			for part, glyph in next, value do
				if part ~= "track" and part ~= "thumb" then
					error(who .. ": scrollbar: unknown key '" .. tostring(part) .. "' (track or thumb)", 4)
				end
				put(part, part .. "=" .. tostring(glyph))
			end
		else
			put(key, key .. "=" .. tostring(value))
		end
	end
	-- In one order whatever order the table iterated in, so a setting reads
	-- the same every time it is written.
	local out = {}
	for _, key in ipairs(chrome_order) do
		if words[key] ~= nil then
			out[#out + 1] = words[key]
		end
	end
	local text = table.concat(out, " ")
	local at, why = api.chrome_check(text)
	if at ~= nil then
		error(who .. ": " .. why, 4)
	end
	return text
end

local chrome_scope = { ui = 0, popup = 1, history = 2, directories = 3 }
local chrome_variable = {
	ui = "LESH_UI_CHROME", popup = "LESH_POPUP_CHROME",
	history = "LESH_HISTORY_CHROME", directories = "LESH_DIRS_CHROME",
}

-- The chrome `scope` wears now, as a table.
chrome_read = function(scope)
	local global = api.var_get("LESH_UI_CHROME")
	local own = scope ~= "ui" and api.var_get(chrome_variable[scope]) or nil
	return api.chrome_get(global or "", own or "", chrome_scope[scope])
end

-- Compiles and checks `t` for `scope`, and answers a function that writes it:
-- every value is checked before anything applies.
chrome_prepare = function(scope, t, who)
	local text = chrome_text(t, api.var_get(chrome_variable[scope]), who)
	return function(level)
		local file, line = caller(level + 1)
		api.var_set({ [chrome_variable[scope]] = text }, file, line)
	end
end

ui = setmetatable({
	reset = function()
		local file, line = caller(1)
		api.var_set({ LESH_UI_CHROME = false }, file, line)
	end,
}, {
	__call = function(_, t)
		if t == nil then
			return chrome_read("ui")
		end
		chrome_prepare("ui", t, "lesh.ui")(1)
	end,
})
end

-- --- lesh.run -------------------------------------------------------------------

local run_options = {
	cwd = "string", env = "table", clear_env = "boolean", stdin = "string",
	stdout = "boolean", stderr = "boolean", timeout = "number", max_bytes = "number",
	tty = "boolean",
}
local run_option_names = sorted_keys(run_options)

local function run(argv, opts)
	if type(argv) ~= "table" then
		error("lesh.run: argv must be a list of strings, not " .. type(argv), 2)
	end
	if #argv == 0 then
		error("lesh.run: argv is empty", 2)
	end
	for i = 1, #argv do
		if type(argv[i]) ~= "string" then
			error("lesh.run: argv[" .. i .. "] must be a string, not " .. type(argv[i]), 2)
		end
	end
	if opts ~= nil then
		if type(opts) ~= "table" then
			error("lesh.run: options must be a table, not " .. type(opts), 2)
		end
		for k, v in next, opts do
			local want = run_options[k]
			if want == nil then
				local file, line = caller(1)
				unknown(file, line, "lesh.run option", k, run_option_names)
			elseif type(v) ~= want then
				error("lesh.run: option " .. k .. " must be a " .. want .. ", not " .. type(v), 2)
			end
		end
		if opts.env ~= nil then
			for k, v in next, opts.env do
				local t = type(v)
				if type(k) ~= "string" or (t ~= "string" and t ~= "number" and v ~= false) then
					error("lesh.run: env entries must be name = string | number | false", 2)
				end
			end
		end
	end
	local result, err = api.run(argv, opts)
	return result, err
end

-- --- handles (#316, ADR-0024) -----------------------------------------------------
--
-- ONE SHAPE for everything a call starts that outlives the call: a hook, a
-- timer, a builtin, a reactor, a job (jobs.cpp, a userdata with the same two
-- methods) and #381's windows. `h:close()` ends it and is a no-op the second
-- time; `h:alive()` says whether it still runs. A handle names a registration
-- and its generation, never the name alone, so one kept after the thing was
-- replaced, closed elsewhere or ended by its owner answers `alive() == false`
-- and closes nothing. Dropping a handle closes nothing either: it is a name,
-- not an owner.
--
-- ONE METATABLE for the four kinds made here, and two `lesh.api` verbs:
-- `handle_close` and `handle_alive` take the kind (1 hook, 2 timer, 3 builtin,
-- 4 reactor, 5 completion provider), the key - `id` for the first two, `name`
-- for the others - and
-- the generation. One table and two closures at startup, whatever the kinds
-- number. A close in a reload is journalled like any other write.
local handle_close, handle_alive = api.handle_close, api.handle_alive
local handle_key = { "id", "id", "name", "name", "name" }

local handle_meta = {
	__index = {
		close = function(self)
			local kind = rawget(self, "kind")
			local key = handle_key[kind]
			local k = rawget(self, key)
			if k ~= nil then
				handle_close(kind, k, rawget(self, "generation"))
				remember(self, key, nil)
				self[key] = nil
			end
		end,
		alive = function(self)
			local kind = rawget(self, "kind")
			local k = rawget(self, handle_key[kind])
			return k ~= nil and handle_alive(kind, k, rawget(self, "generation")) == true
		end,
	},
}

-- --- lesh.on (#260) --------------------------------------------------------------
--
-- A subscription is `lesh_hook_add` with a record carrying the function, its
-- event table and its file:line (callbacks.cpp). The handle unsubscribes.

local hook_names


-- lesh.hooks.list(): the subscribed handlers, { event, file, line, errors }
-- each, in the order they subscribed (#277).
local hooks = {
	list = function()
		return api.hook_list()
	end,
}

local function on(event, fn)
	if type(event) ~= "string" then
		error("lesh.on: event must be a string, not " .. type(event), 2)
	end
	if type(fn) ~= "function" then
		error("lesh.on: " .. event .. ": handler must be a function, not " .. type(fn), 2)
	end
	local id_of_event = api.hook_event_id(event)
	if id_of_event == nil then
		hook_names = hook_names or names_from(api.hook_event_name)
		error("lesh.on: unknown event '" .. event .. "'" .. hint(closest(event, hook_names)), 2)
	end
	local file, line = caller(1)
	local id, err = api.hook_add(id_of_event, fn, file, line)
	if id == nil then
		return nil, err
	end
	return setmetatable({ kind = 1, id = id, event = event }, handle_meta)
end

-- --- lesh.timer, lesh.sleep and lesh.async (#261) ---------------------------------
--
-- A timer is `lesh_timer_start` with an action of its own (timers.cpp); its
-- callback runs as a task. `lesh.sleep` and `lesh.async` are `lesh.api`'s own
-- functions, handed out as they are, so a raise names the caller's line.


local function timer(ms, fn)
	if type(ms) ~= "number" or ms < 1 then
		error("lesh.timer: ms must be a number of at least 1, not " .. tostring(ms), 2)
	end
	if type(fn) ~= "function" then
		error("lesh.timer: callback must be a function, not " .. type(fn), 2)
	end
	local file, line = caller(1)
	local id, err = api.timer_start(ms, fn, file, line)
	if id == nil then
		return nil, err
	end
	return setmetatable({ kind = 2, id = id }, handle_meta)
end

-- --- lesh.job (#261) ----------------------------------------------------------------
--
-- Rex's `rex.exec.start`: `lesh.run`'s options and result, with a handle back
-- (jobs.cpp). What a value may be, per option; a list is "one of these".

local job_options = {
	cwd = { "string" }, env = { "table" }, clear_env = { "boolean" },
	stdin = { "string", "boolean" }, stdout = { "boolean", "function" },
	stderr = { "boolean", "function" }, timeout = { "number" }, max_bytes = { "number" },
	lines = { "boolean" }, on_exit = { "function" }, detach = { "boolean" },
}
local job_option_names = sorted_keys(job_options)
job_option_names[#job_option_names + 1] = "tty"

local function job(argv, opts)
	if type(argv) ~= "table" then
		error("lesh.job: argv must be a list of strings, not " .. type(argv), 2)
	end
	if #argv == 0 then
		error("lesh.job: argv is empty", 2)
	end
	for i = 1, #argv do
		if type(argv[i]) ~= "string" then
			error("lesh.job: argv[" .. i .. "] must be a string, not " .. type(argv[i]), 2)
		end
	end
	local file, line = caller(1)
	if opts ~= nil then
		if type(opts) ~= "table" then
			error("lesh.job: options must be a table, not " .. type(opts), 2)
		end
		for k, v in next, opts do
			local want = job_options[k]
			if k == "tty" then
				error("lesh.job: tty is not available for a job: the line editor has the terminal", 2)
			elseif want == nil then
				unknown(file, line, "lesh.job option", k, job_option_names)
			elseif type(v) ~= want[1] and type(v) ~= want[2] then
				error("lesh.job: option " .. k .. " must be a " .. table.concat(want, " or ")
					.. ", not " .. type(v), 2)
			end
		end
		if opts.stdin == false then
			error("lesh.job: option stdin must be a string or true, not false", 2)
		end
		if opts.env ~= nil then
			for k, v in next, opts.env do
				local t = type(v)
				if type(k) ~= "string" or (t ~= "string" and t ~= "number" and v ~= false) then
					error("lesh.job: env entries must be name = string | number | false", 2)
				end
			end
		end
	end
	local h, err = api.job(argv, opts, file, line)
	return h, err
end

-- --- lesh.reactor (#261) ------------------------------------------------------------
--
-- A Lua function behind `lesh_reactor_register`, on the reactor's own fiber
-- and Lua thread (reactors.cpp). The event names are the ABI's mask bits.

local reactor_events = { buffer_changed = 1, cursor_moved = 2, selection_changed = 4 }
local reactor_event_names = sorted_keys(reactor_events)
local reactor_fields = { name = true, events = true, run = true, priority = true }
local reactor_field_names = sorted_keys(reactor_fields)

-- A reactor's handle (#424): the shared handle's two methods and `wake`, which
-- runs the reactor again on the current line with `req:event() == "timer"` -
-- for a lesh.timer callback that wants a reactor to look again. `nil,
-- "closed"` on a closed handle, like every verb on one.
local reactor_wake = api.reactor_wake
local reactor_meta = {
	__index = {
		close = handle_meta.__index.close,
		alive = handle_meta.__index.alive,
		wake = function(self)
			local name = rawget(self, "name")
			if name == nil or reactor_wake(name, rawget(self, "generation")) == nil then
				return nil, "closed"
			end
			return true
		end,
	},
}

-- A packed style's three parts, or nil when the number is not a style: how a
-- reactor's C side reads `req:span(i, j, S.cyan)` (#310). Set with lesh.styles.
local reactor_style_parts

local function reactor(spec)
	if type(spec) ~= "table" then
		error("lesh.reactor: expects a table { name, events, run }, not " .. type(spec), 2)
	end
	local name, events, run = spec.name, spec.events, spec.run
	if type(name) ~= "string" or find(name, "^[a-z][a-z0-9_]*$") == nil then
		error("lesh.reactor: name must be snake_case, not " .. tostring(name), 2)
	end
	if type(run) ~= "function" then
		error("lesh.reactor: " .. name .. ": run must be a function, not " .. type(run), 2)
	end
	if type(events) ~= "table" or #events == 0 then
		error("lesh.reactor: " .. name .. ": events must be a non-empty list of event names", 2)
	end
	local mask, seen = 0, {}
	for i = 1, #events do
		local bit = reactor_events[events[i]]
		if bit == nil then
			local near = closest(tostring(events[i]), reactor_event_names)
			error("lesh.reactor: " .. name .. ": unknown event '" .. tostring(events[i]) .. "'"
				.. hint(near), 2)
		end
		if not seen[bit] then
			seen[bit], mask = true, mask + bit
		end
	end
	-- Where the reactor's spans paint among the others' (#424): higher above,
	-- and on a tie the later registration above. 0 when absent.
	local priority = spec.priority
	if priority ~= nil and (type(priority) ~= "number" or priority ~= math.floor(priority)
		or priority < -2147483648 or priority > 2147483647) then
		error("lesh.reactor: " .. name .. ": priority must be an integer, not " .. tostring(priority), 2)
	end
	local file, line = caller(1)
	for k in next, spec do
		if not reactor_fields[k] then
			unknown(file, line, "lesh.reactor field", k, reactor_field_names)
		end
	end
	local generation, err = api.reactor_register(name, mask, run, file, line, reactor_style_parts,
		priority or 0)
	if generation == nil then
		return nil, err
	end
	return setmetatable({ kind = 4, name = name, generation = generation }, reactor_meta)
end

-- --- lesh.builtin (#260) ------------------------------------------------------------

--
-- `lesh.builtin(name, fn)`, or the TABLE FORM (#422), a command with its spec:
--
--   lesh.builtin{
--     name = "music", desc = "play songs",
--     usage = "music [start | play NAME | stop]",    -- the --help usage line
--     options = { { "-v", "--volume", "volume", arg = { placeholder = "LEVEL" } } },
--     commands = { play = { desc = "play a song", positional = { "file" } } },
--     run = function(argv, opts) end,
--   }
--
-- `desc`, `options`, `commands`, `positional` and `args` are #407's spec table
-- (spec_compile.h); it drives completion, `music --help` and `help music`, the
-- highlighter's marks, and a check before `run`: an unknown option, a missing
-- value, a value outside its choices or an unknown subcommand is reported with
-- status 2 and `run` is not called. `run` gets argv and the parsed line, `{
-- path = { subcommands }, options = { verbose = true, output = "f" }, operands
-- = { ... } }`. `help = false` leaves `--help` to `run`. The spec is kept as it
-- is and compiled on its first use; a mistake deep in it is reported then.

local builtin_fields = { name = true, run = true, desc = true, usage = true, help = true,
	options = true, commands = true, positional = true, args = true }
local builtin_field_names = sorted_keys(builtin_fields)
local BUILTIN_NO_HELP, BUILTIN_LAZY = 1, 2

-- The spec fields of `t` as a spec table, its usage and flags; nil for none.
-- `who` names the caller in an error.
local function spec_of(who, name, t, level)
	local function fail(what)
		error(who .. ": " .. name .. ": " .. what, level or 4)
	end
	for _, field in ipairs({ "options", "commands", "positional" }) do
		local v = t[field]
		if v ~= nil and type(v) ~= "table" then
			fail(field .. " must be a table, not " .. type(v))
		end
	end
	if t.desc ~= nil and type(t.desc) ~= "string" then
		fail("desc must be a string, not " .. type(t.desc))
	end
	if t.usage ~= nil and type(t.usage) ~= "string" then
		fail("usage must be a string, not " .. type(t.usage))
	end
	if t.help ~= nil and type(t.help) ~= "boolean" then
		fail("help must be true or false, not " .. type(t.help))
	end
	local args = t.args
	if args ~= nil and type(args) ~= "string" and type(args) ~= "table" and type(args) ~= "function" then
		fail("args must be a list, a source name, a function or { type, choices, placeholder }, not "
			.. type(args))
	end
	if t.desc == nil and t.options == nil and t.commands == nil and t.positional == nil and args == nil then
		return nil
	end
	return { desc = t.desc, options = t.options, commands = t.commands, positional = t.positional,
		args = args }, t.usage, t.help == false and BUILTIN_NO_HELP or 0
end

local function builtin(name, fn)
	local spec, usage, flags
	if type(name) == "table" and fn == nil then
		local t = name
		name, fn = t.name, t.run
		for k in next, t do
			if not builtin_fields[k] then
				error("lesh.builtin: " .. tostring(name) .. ": unknown field '" .. tostring(k) .. "'"
					.. hint(closest(tostring(k), builtin_field_names)), 2)
			end
		end
		if type(name) == "string" then
			spec, usage, flags = spec_of("lesh.builtin", name, t)
		end
	end
	if type(name) ~= "string" or not is_alias_name(name) or find(name, "/", 1, true) then
		error("lesh.builtin: " .. tostring(name) .. ": not a command name", 2)
	end
	if type(fn) ~= "function" then
		error("lesh.builtin: " .. name .. ": body must be a function, not " .. type(fn), 2)
	end
	local file, line = caller(1)
	local generation = api.builtin_register(name, fn, file, line, spec, usage, flags or 0)
	if generation == nil then
		error("lesh.builtin: " .. name .. ": is a shell builtin and cannot be replaced", 2)
	end
	return setmetatable({ kind = 3, name = name, generation = generation }, handle_meta)
end

-- --- lesh.complete.provider (#308) ------------------------------------------------
--
-- `lesh.complete.provider(name, fn)` answers Tab on `name`'s arguments (`*`:
-- every command nothing else answered), ahead of the shipped providers and
-- fish's files. `fn(ctx)` gets `{ words, current, prefix, context, command }`
-- and returns nil to pass, or a list of candidates - strings or `{ label,
-- description, kind = "option" }` - with `files`, `dirs` or `commands` set to
-- add those. A TABLE is the declarative form, a SPEC (#407): kept as it is and
-- compiled into lesh's spec model on the command's first Tab, not here
-- (src/lua/spec_compile.cpp):
--
--   lesh.complete.provider("mytool", {
--     options = { { "-v", "--verbose", "say more", repeatable = true },
--                 { "-o", "--output", "write to", arg = "file" } },
--     commands = { build = { desc = "build it", args = { "all", "lib" } } },
--     args = "file",       -- or a list, a function, { type =, choices = }
--   })
--
-- Options answer a word that starts with `-`; `positional` and `args` answer
-- the operands, `commands` the subcommands, to any depth. A missing `args`
-- passes the operands down a tier. The top-level fields are checked here; a
-- bad entry deeper in is reported, once, at that first Tab. Runs inside the
-- keystroke, so it may neither fork nor wait. Answers ADR-0024's handle.

local provider_fields = { options = true, commands = true, args = true, positional = true }
local provider_field_names = sorted_keys(provider_fields)

local function check_spec(name, spec)
	local function fail(what)
		error("lesh.complete.provider: " .. name .. ": " .. what, 4)
	end
	for k in next, spec do
		if not provider_fields[k] then
			fail("unknown field '" .. tostring(k) .. "'" .. hint(closest(tostring(k), provider_field_names))
				.. " (expected options, commands, args, positional)")
		end
	end
	for _, field in ipairs({ "options", "commands", "positional" }) do
		local v = spec[field]
		if v ~= nil and type(v) ~= "table" then
			fail(field .. " must be a table, not " .. type(v))
		end
	end
	local args = spec.args
	if type(args) == "string" then
		local i, source = 0, nil
		repeat
			source = api.complete_source_name(i)
			i = i + 1
		until source == nil or source == args
		if source == nil then
			fail("args: '" .. args .. "' is not a source"
				.. hint(closest(args, names_from(api.complete_source_name))))
		end
	elseif args ~= nil and type(args) ~= "table" and type(args) ~= "function" then
		fail("args must be a list, a source name, a function or { type, choices, placeholder }, not "
			.. type(args))
	end
end

local function complete_provider(name, spec)
	if type(name) ~= "string" or (name ~= "*" and (not is_alias_name(name) or find(name, "/", 1, true))) then
		error("lesh.complete.provider: " .. tostring(name) .. ": not a command name", 2)
	end
	local fn = spec
	if type(spec) == "table" then
		check_spec(name, spec)
	elseif type(spec) ~= "function" then
		error("lesh.complete.provider: " .. name .. ": expected a function or a table, not " .. type(spec), 2)
	end
	local file, line = caller(1)
	local generation = api.complete_provider(name, fn, file, line)
	if generation == nil then
		return nil, "no line editor"
	end
	return setmetatable({ kind = 5, name = name, generation = generation }, handle_meta)
end
rawset(complete, "provider", complete_provider)

-- --- lesh.complete.row (#431) -----------------------------------------------------
--
-- Typed values for a row template: `R(...)` spells the template string that
-- `popup.row` and a panel's `row` take, from parts. A bare string is literal
-- text (escaped, its blanks still gaps); `R.<field>(style, opts)` a placement,
-- `opts = { type, prefix, postfix }`; `R.literal(text, style)` styled text;
-- `R.group(...)` a group. The template is compiled when it is set, so a
-- mistake in a field's name or a width rule raises there.

local row_part_meta = {}

local function row_escape(text)
	return (text:gsub("[{}():\\]", "\\%0"):gsub("\n", "\\n"):gsub("\t", "\\t"))
end

local function row_slot(value, what, level)
	if value == nil then
		return ""
	end
	if type(value) ~= "string" then
		error("lesh.complete.row: " .. what .. ": expected a string, not " .. type(value), level + 1)
	end
	if value:find("[:{}]") then
		error("lesh.complete.row: " .. what .. ": a ':', '{' or '}' cannot be in it: '" .. value .. "'", level + 1)
	end
	return value
end

local function row_spell(level, ...)
	local out = {}
	for i = 1, select("#", ...) do
		local part = select(i, ...)
		if type(part) == "string" then
			out[i] = row_escape(part)
		elseif getmetatable(part) == row_part_meta then
			out[i] = part.spelling
		else
			error("lesh.complete.row: argument " .. i .. ": expected a string or a row part, not "
				.. type(part), level + 1)
		end
	end
	return table.concat(out)
end

local function row_field(name, style, opts)
	if type(name) ~= "string" or not name:match("^[%a_]+$") then
		error("lesh.complete.row: not a field name: " .. tostring(name), 3)
	end
	if opts ~= nil and type(opts) ~= "table" then
		error("lesh.complete.row: " .. name .. ": opts: expected a table, not " .. type(opts), 3)
	end
	opts = opts or {}
	for key in next, opts do
		if key ~= "type" and key ~= "prefix" and key ~= "postfix" then
			error("lesh.complete.row: " .. name .. ": opts: unknown key '" .. tostring(key)
				.. "' (type, prefix, postfix)", 3)
		end
	end
	local prefix, postfix = opts.prefix, opts.postfix
	for what, value in next, { prefix = prefix, postfix = postfix } do
		if type(value) ~= "string" then
			error("lesh.complete.row: " .. name .. ": " .. what .. ": expected a string, not " .. type(value), 3)
		end
	end
	local slots = {
		name,
		row_slot(style, name .. ": style", 3),
		row_slot(opts.type, name .. ": type", 3),
		prefix and row_escape(prefix) or "",
		postfix and row_escape(postfix) or "",
	}
	local last = #slots
	while last > 1 and slots[last] == "" do
		last = last - 1
	end
	return setmetatable({ spelling = "{" .. table.concat(slots, ":", 1, last) .. "}" }, row_part_meta)
end

local row = setmetatable({
	field = function(name, style, opts)
		return row_field(name, style, opts)
	end,
	literal = function(text, style)
		if type(text) ~= "string" or text == "" then
			error("lesh.complete.row.literal: expected a non-empty string, not " .. tostring(text), 2)
		end
		if style == nil then
			return setmetatable({ spelling = row_escape(text) }, row_part_meta)
		end
		return setmetatable({
			spelling = "{literal:" .. row_slot(style, "literal: style", 2) .. "::" .. row_escape(text) .. "}",
		}, row_part_meta)
	end,
	group = function(...)
		if select("#", ...) == 0 then
			error("lesh.complete.row.group: expected at least one part", 2)
		end
		return setmetatable({ spelling = "(" .. row_spell(2, ...) .. ")" }, row_part_meta)
	end,
}, {
	__index = function(_, name)
		return function(style, opts)
			return row_field(name, style, opts)
		end
	end,
	__call = function(_, ...)
		return row_spell(2, ...)
	end,
})
rawset(complete, "row", row)

-- --- lesh.lazy (#277) -----------------------------------------------------------------
--
-- A module `require`d on its first key, command or event (lazy.cpp). Config-only:
-- the placeholders it leaves are part of the config being loaded.

local lazy, own_plugins
do
local lazy_fields = { module = true, keys = true, commands = true, events = true, opts = true }
local lazy_field_names = sorted_keys(lazy_fields)

-- What `spec`, a `lesh.lazy` or an entry of `lesh.plugins`, waits for, as the runtime
-- takes it: the flat key list, the command names, the event numbers, the commands'
-- specs or nil, and for a message what the user wrote. EVERY TYPE FIRST, so that a
-- mistake raises with nothing registered: `who` begins its message, and `level` is the
-- user's line counted from this function's caller.
local function triggers_of(who, spec, level, file, line)
	level = level + 1
	local key_list, commands, events = spec.keys or {}, spec.commands or {}, spec.events or {}
	for field, list in next, { keys = key_list, commands = commands, events = events } do
		if type(list) ~= "table" then
			error(who .. ": " .. field .. " must be a list, not " .. type(list), level)
		end
	end
	for i = 1, #key_list do
		local k = key_list[i]
		if type(k) == "table" then
			check_map(k[1], who, level + 1)
			check_key(k[2], who, level + 1)
		else
			check_key(k, who, level + 1)
		end
	end
	-- A command may carry its spec (#422): `{ "music", desc = ..., options =
	-- ..., commands = ... }`, lesh.builtin's fields. It completes, answers
	-- `--help` and is checked with the module still unloaded.
	local names, specs = {}, nil
	for i = 1, #commands do
		local name = commands[i]
		if type(name) == "table" then
			local entry = name
			name = entry[1]
			if type(name) == "string" then
				for k in next, entry do
					if k ~= 1 and (not builtin_fields[k] or k == "name" or k == "run") then
						error(who .. ": " .. name .. ": unknown field '" .. tostring(k) .. "'", level)
					end
				end
				local spec, usage, flags = spec_of(who, name, entry, level + 2)
				if spec ~= nil then
					specs = specs or {}
					specs[#specs + 1] = { name, spec, usage, flags }
				end
			end
		end
		if type(name) ~= "string" or not is_alias_name(name) or find(name, "/", 1, true) then
			error(who .. ": " .. tostring(name) .. ": not a command name", level)
		end
		names[i] = name
	end
	local event_ids = {}
	for i = 1, #events do
		local e = events[i]
		local id = type(e) == "string" and api.hook_event_id(e) or nil
		if id == nil then
			hook_names = hook_names or names_from(api.hook_event_name)
			error(who .. ": unknown event '" .. tostring(e) .. "'"
				.. hint(closest(tostring(e), hook_names)), level)
		end
		event_ids[i] = id
	end
	-- A bare key waits in `emacs`; `{ map, key }` names the keymap.
	local flat, labels, seen = {}, {}, {}
	for i = 1, #key_list do
		local k = key_list[i]
		local map, key = "emacs", k
		if type(k) == "table" then
			map, key = k[1], k[2]
		end
		local map_id = resolve_map(map, file, line)
		local codes = {}
		local n, why = codes_of(key, codes)
		local id = tostring(map_id) .. ":" .. table.concat(codes, ",")
		if n == nil then
			warn(file, line, who .. ": " .. tostring(key) .. ": " .. why)
		elseif map_id ~= nil and not seen[id] then
			seen[id] = true
			labels[#labels + 1] = map == "emacs" and tostring(key) or tostring(map) .. " " .. tostring(key)
			flat[#flat + 1] = map_id
			flat[#flat + 1] = #codes
			for j = 1, #codes do
				flat[#flat + 1] = codes[j]
			end
		end
	end
	return flat, names, event_ids, specs, labels, #key_list + #commands + #events
end

local function check_opts(who, opts, level)
	if opts ~= nil and type(opts) ~= "table" then
		error(who .. ": opts must be a table, not " .. type(opts), level + 1)
	end
end

-- The specs that a lazy line gave its commands.
local function declare(specs, file, line)
	for i = 1, #specs do
		local one = specs[i]
		api.builtin_spec(one[1], one[2], one[3], one[4] + BUILTIN_LAZY, file, line)
	end
end

function lazy(spec)
	if not api.config_time() then
		error("lesh.lazy: only while a config loads (init.lua or a module it requires)", 2)
	end
	if type(spec) ~= "table" then
		error("lesh.lazy: expects a table { module, keys, commands, events }, not " .. type(spec), 2)
	end
	local module = spec.module
	if type(module) ~= "string" or module == "" then
		error("lesh.lazy: module must be a non-empty string, not " .. tostring(module), 2)
	end
	local file, line = caller(1)
	local who = "lesh.lazy: " .. module
	check_opts(who, spec.opts, 2)
	local flat, commands, events, specs, _, count = triggers_of(who, spec, 2, file, line)
	if count == 0 then
		error(who .. ": needs at least one key, command or event", 2)
	end
	for k in next, spec do
		if not lazy_fields[k] then
			unknown(file, line, "lesh.lazy field", tostring(k), lazy_field_names)
		end
	end
	local refused = api.lazy_register(module, flat, commands, events, file, line, spec.opts)
	if refused ~= nil then
		error(who .. ": " .. refused .. ": is a shell builtin and cannot be replaced", 2)
	end
	if specs ~= nil then
		declare(specs, file, line)
	end
end

-- --- the user's own plugins (#540) -------------------------------------------------------
--
-- What `lesh.plugins` (plugins.cpp) hands over: name -> what the user wrote beside it,
-- without lesh's packs. Every entry is read and checked before the first is armed. The
-- plugin `x` is the module `plugins.x`, and from there on it is a `lesh.lazy`.

local plugin_fields = { keys = true, commands = true, events = true, start = true, opts = true }
local plugin_field_names = sorted_keys(plugin_fields)

function own_plugins(own)
	if not api.config_time() then
		error("lesh.plugins: a plugin of your own only while a config loads (init.lua or a module it requires)", 3)
	end
	local file, line = caller(2)
	local list, names = {}, {}
	for name in next, own do
		names[#names + 1] = name
	end
	sort(names)
	for i = 1, #names do
		local name = names[i]
		local spec = own[name]
		local who = "lesh.plugins: " .. name
		if #name > 32 or find(name, "^[%w_-]+$") == nil then
			error(who .. ": a plugin's name is a file name of up to 32 letters, digits, '_' and '-'", 3)
		end
		for k in next, spec do
			if not plugin_fields[k] then
				error(who .. ": unknown field '" .. tostring(k) .. "'"
					.. hint(closest(tostring(k), plugin_field_names)), 3)
			end
		end
		if spec.start ~= nil and type(spec.start) ~= "boolean" then
			error(who .. ": start must be true or false, not " .. type(spec.start), 3)
		end
		check_opts(who, spec.opts, 3)
		local flat, commands, events, specs, labels, count = triggers_of(who, spec, 3, file, line)
		if spec.start and count ~= 0 then
			error(who .. ": start = true loads it at startup, so it takes no keys, commands or events", 3)
		end
		if not spec.start and count == 0 then
			error(who .. ": say when to load it: keys, commands, events or start = true", 3)
		end
		local waits_for = {}
		for j = 1, #labels do
			waits_for[j] = "key " .. labels[j]
		end
		for j = 1, #commands do
			waits_for[#waits_for + 1] = "command " .. commands[j]
		end
		for j = 1, #events do
			waits_for[#waits_for + 1] = "event " .. spec.events[j]
		end
		list[i] = {
			name, flat, commands, events, spec.opts or false, spec.start == true,
			spec.start and "at startup" or table.concat(waits_for, ", "), labels, specs = specs,
		}
	end
	local refused = api.plugins_register(list, file, line)
	if refused ~= nil then
		error("lesh.plugins: " .. refused, 3)
	end
	for i = 1, #list do
		if list[i].specs then
			declare(list[i].specs, file, line)
		end
	end
end
end -- lesh.lazy and lesh.plugins

-- --- lesh.styles (#260, #284) -------------------------------------------------------
--
-- A STYLE IS ONE PACKED NUMBER (#284):
--
--   attrs + fg * 2^7 + bg * 2^32
--
-- seven attribute bits, a 25-bit foreground CODE and a 9-bit background code.
-- A code is dense, so every number in range is a style and checking one is a
-- few comparisons: 0 is the default colour, 1-256 palette entries 0-255, and
-- (foreground only) 257 + rgb a truecolour. 41 bits, exact in a Lua number, and
-- 0 is "none". Only a TRUECOLOUR BACKGROUND does not fit; that style alone is
-- an interned id, 2^41 + a row of the `wide_*` arrays, which hold `LESH_COLOR_*`
-- values (default 0, palette 0x100 + n, truecolour 0x1000000 + rgb).
--
-- `S(...)` is arithmetic on the parts in place - attrs (v % 2^7), the
-- foreground part, the background part - with no table read: a later colour
-- wins and attributes OR. Named styles resolve on first touch from the constant
-- map below; a string is parsed once and kept.

local floor, wide_fg, wide_bg, wide_attrs, check_style, NONE, styles
do
floor = math.floor
local COLOR_INDEXED, COLOR_RGB = 0x100, 0x1000000
local ATTR_SPAN, BG_UNIT = 0x80, 0x100000000                       -- 2^7, 2^32
local FG_LIMIT = (COLOR_RGB + 257) * ATTR_SPAN                     -- past the last code
local BG_LIMIT = 257 * BG_UNIT
local WIDE, STYLE_LIMIT = 0x20000000000, 0x40000000000           -- 2^41, 2^42
local wide_index
wide_fg, wide_bg, wide_attrs, wide_index = {}, {}, {}, {}
local wide_count = 0
local style_of_spec = {}

-- `LESH_COLOR_*` <-> code.
local function color_code(c)
	if c >= COLOR_RGB then
		return c - COLOR_RGB + 257
	end
	if c >= COLOR_INDEXED then
		return c - COLOR_INDEXED + 1
	end
	return 0
end
local function code_color(code)
	if code > 256 then
		return COLOR_RGB + code - 257
	end
	if code > 0 then
		return COLOR_INDEXED + code - 1
	end
	return 0
end

-- A style's three parts as `LESH_COLOR_*` values. `v` is known to be a style.
local function style_parts(v)
	if v >= WIDE then
		local row = v - WIDE
		return wide_fg[row], wide_bg[row], wide_attrs[row]
	end
	local low = v % BG_UNIT
	local attrs = low % ATTR_SPAN
	return code_color((low - attrs) / ATTR_SPAN), code_color((v - low) / BG_UNIT), attrs
end

local function pack_style(fg, bg, attrs)
	if bg < COLOR_RGB then
		return attrs + color_code(fg) * ATTR_SPAN + color_code(bg) * BG_UNIT
	end
	local by_low = wide_index[bg]
	if by_low == nil then
		by_low = {}
		wide_index[bg] = by_low
	end
	local low = attrs + color_code(fg) * ATTR_SPAN
	local id = by_low[low]
	if id == nil then
		id = WIDE + wide_count
		wide_fg[wide_count], wide_bg[wide_count], wide_attrs[wide_count] = fg, bg, attrs
		wide_count = wide_count + 1
		by_low[low] = id
	end
	return id
end

-- Whether a number is a style.
local function is_style(v)
	if v < 0 or v % 1 ~= 0 then
		return false
	end
	if v < BG_LIMIT then
		return v % BG_UNIT < FG_LIMIT
	end
	return v >= WIDE and v < STYLE_LIMIT and wide_fg[v - WIDE] ~= nil
end

-- A style argument as a style: a number that is one, or a spec string parsed
-- once. Nil and why when it is neither.
local function style_id(value)
	local t = type(value)
	if t == "number" then
		if not is_style(value) then
			return nil, "not a style: " .. tostring(value)
		end
		return value
	end
	if t == "string" then
		local id = style_of_spec[value]
		if id == nil then
			local fg, bg, attrs = api.style_parse(value)
			if fg == nil then
				return nil, "not a style: '" .. value .. "'"
			end
			id = pack_style(fg, bg, attrs)
			style_of_spec[value] = id
		end
		return id
	end
	return nil, "a style must be a lesh.styles value or a string, not " .. t
end

reactor_style_parts = function(v)
	if is_style(v) then
		return style_parts(v)
	end
end

function check_style(value, who, level)
	if type(value) == "number" and is_style(value) then
		return value
	end
	local id, why = style_id(value)
	if id == nil then
		error(who .. ": " .. why, level + 1)
	end
	return id
end

NONE = 0
-- The named styles, packed: palette entry n as a foreground is (n + 1) * 2^7.
local style_codes = {
	black = 0x80, red = 0x100, green = 0x180, yellow = 0x200,
	blue = 0x280, magenta = 0x300, cyan = 0x380, white = 0x400,
	bright_black = 0x480, bright_red = 0x500, bright_green = 0x580, bright_yellow = 0x600,
	bright_blue = 0x680, bright_magenta = 0x700, bright_cyan = 0x780, bright_white = 0x800,
	bold = 0x01, dim = 0x02, italic = 0x04, underline = 0x08, undercurl = 0x10,
	strikethrough = 0x20, reverse = 0x40, none = 0,
}
local attribute_words = {
	bold = 0x01, dim = 0x02, italic = 0x04, underline = 0x08, undercurl = 0x10,
	strikethrough = 0x20, reverse = 0x40,
}

local styles_methods = {
	-- The 256-colour palette's entry `n`, as a foreground.
	fg = function(n)
		if type(n) ~= "number" or n < 0 or n > 255 or n % 1 ~= 0 then
			error("lesh.styles.fg: an index 0-255, not " .. tostring(n), 2)
		end
		return (n + 1) * ATTR_SPAN
	end,
	-- A truecolour foreground, `0xRRGGBB`.
	hex = function(rgb)
		if type(rgb) ~= "number" or rgb < 0 or rgb > 0xFFFFFF or rgb % 1 ~= 0 then
			error("lesh.styles.hex: a colour 0x000000-0xFFFFFF, not " .. tostring(rgb), 2)
		end
		return (rgb + 257) * ATTR_SPAN
	end,
	-- The colour of `style` (its foreground) as a background.
	bg = function(value)
		local fg = style_parts(check_style(value, "lesh.styles.bg", 2))
		return pack_style(0, fg, 0)
	end,
}

styles = setmetatable({}, {
	__index = function(t, name)
		local v = style_codes[name] or styles_methods[name]
		if v == nil then
			local file, line = caller(1)
			unknown(file, line, "style", tostring(name), sorted_keys(style_codes))
			return nil
		end
		-- Kept on the table, so a second `S.cyan` is a plain lookup.
		rawset(t, name, v)
		return v
	end,
	__call = function(_, ...)
		local n = select("#", ...)
		if n == 2 then
			local a, b = ...
			if type(a) == "number" and type(b) == "number" and a >= 0 and b >= 0
					and a < BG_LIMIT and b < BG_LIMIT and a % 1 == 0 and b % 1 == 0 then
				local la, lb = a % BG_UNIT, b % BG_UNIT
				if la < FG_LIMIT and lb < FG_LIMIT then
					local aa, ab = la % ATTR_SPAN, lb % ATTR_SPAN
					local fg, bg = lb - ab, b - lb
					if fg == 0 then
						fg = la - aa
					end
					if bg == 0 then
						bg = a - la
					end
					return bor(aa, ab) + fg + bg
				end
			end
		end
		local fg, bg, attrs = 0, 0, 0
		for i = 1, n do
			local f, b, a = style_parts(check_style((select(i, ...)), "lesh.styles", 2))
			if f ~= 0 then
				fg = f
			end
			if b ~= 0 then
				bg = b
			end
			attrs = bor(attrs, a)
		end
		return pack_style(fg, bg, attrs)
	end,
})

-- A style back to the grammar's spelling, for the theme's variables.
local attribute_order = { "bold", "dim", "italic", "underline", "undercurl", "strikethrough", "reverse" }
local function color_spec(c)
	if c >= COLOR_RGB then
		return string.format("#%06x", c - COLOR_RGB)
	end
	return tostring(c - COLOR_INDEXED)
end
local function style_spec(id)
	local parts = {}
	local fg, bg, attrs = style_parts(id)
	if fg ~= 0 or bg ~= 0 then
		parts[1] = (fg ~= 0 and color_spec(fg) or "") .. (bg ~= 0 and ("+" .. color_spec(bg)) or "")
	end
	for _, word in ipairs(attribute_order) do
		if band(attrs, attribute_words[word]) ~= 0 then
			parts[#parts + 1] = word
		end
	end
	return table.concat(parts, ".")
end

-- lesh.theme.set takes the same values.
style_to_spec = function(id)
	if not is_style(id) then
		return nil
	end
	return style_spec(id)
end


-- --- lesh.panels (ADR-0023 step 5, #381) ----------------------------------------
--
-- A built-in panel is CONFIGURED, never redefined (owner, ADR-0023):
--
--   lesh.panels.history{
--     height = 20,                         -- the defaults, for every action
--     actions = {
--       history_search = { columns = { "age", "command" } },
--       history_up = { height = 35, reverse = true },
--     },
--     styles = { ["panel.scale.5"] = S.red },
--   }
--
-- Each action's set is its built-in one (B9) under the panel's defaults under
-- its own. Every value is checked before any applies, and a reload's raise
-- puts the panel back (ADR-0024 sections 3 and 6). The C side takes strings:
-- booleans and numbers are spelled here, a column list joined with commas, a
-- `lesh.styles` value turned into the grammar's spelling.

end
local function panel_value(option, value)
	local t = type(value)
	if t == "string" then
		return value
	elseif t == "boolean" then
		return value and "true" or "false"
	elseif t == "number" then
		if option == "max_height" and value > 0 and value <= 1 then
			return string.format("%.3f", value)
		end
		if value == math.floor(value) then
			return string.format("%d", value)
		end
		return tostring(value)
	elseif t == "table" and option == "columns" then
		for i = 1, #value do
			if type(value[i]) ~= "string" then
				return nil
			end
		end
		return table.concat(value, ",")
	end
	return nil
end

local function panel_config(panel, map, level)
	local where = "lesh.panels." .. panel
	if type(map) ~= "table" then
		error(where .. ": expected a table, not " .. type(map), level + 1)
	end
	local write_chrome
	if map.chrome ~= nil then
		if panel ~= "history" and panel ~= "directories" then
			error(where .. ": chrome: only the history and directories panels take one", level + 1)
		end
		write_chrome = chrome_prepare(panel, map.chrome, where .. ": chrome")
	end
	-- `row` and `columns` are one option (#414); which one a set means
	-- cannot hang on the order `next` visits them in.
	local function one_row(set, path)
		if type(set) == "table" and set.row ~= nil and set.columns ~= nil then
			error(where .. ": " .. path .. "give 'row' or 'columns', not both", level + 2)
		end
	end
	one_row(map, "")
	if type(map.actions) == "table" then
		for action, set in next, map.actions do
			one_row(set, "actions." .. tostring(action) .. ": ")
		end
	end
	local list = {}
	local function add(action, option, value, path)
		if type(option) ~= "string" then
			error(where .. ": " .. path .. "option names are strings, not " .. type(option), level + 2)
		end
		list[#list + 1] = { action, option, panel_value(option, value), path .. option, value }
	end
	for key, value in next, map do
		if key == "actions" then
			if type(value) ~= "table" then
				error(where .. ": actions: expected a table, not " .. type(value), level + 1)
			end
			for action, set in next, value do
				if type(action) ~= "string" or type(set) ~= "table" then
					error(where .. ": actions: each is a name and a table", level + 1)
				end
				for option, one in next, set do
					add(action, option, one, "actions." .. action .. ".")
				end
			end
		elseif key == "chrome" then
			-- Written after every other option is in: LESH_<PANEL>_CHROME.
		elseif key == "styles" then
			if type(value) ~= "table" then
				error(where .. ": styles: expected a table, not " .. type(value), level + 1)
			end
			for role, style in next, value do
				local spec = style
				if type(style) == "number" then
					spec = style_to_spec(style)
				end
				if type(role) ~= "string" then
					error(where .. ": styles: role names are strings, not " .. type(role), level + 1)
				end
				list[#list + 1] = { "styles", role, type(spec) == "string" and spec or nil,
					"styles." .. role, style }
			end
		else
			add("", key, value, "")
		end
	end
	local bad, why = api.panel_set(panel, list)
	if bad == nil then
		if write_chrome ~= nil then
			write_chrome(level + 1)
		end
		return
	end
	local entry = list[bad]
	if why == "action" then
		error(where .. ": actions: no action '" .. tostring(entry[1]) .. "' opens this panel", level + 1)
	elseif why == "name" then
		error(where .. ": unknown " .. (entry[1] == "styles" and "role" or "option") .. " '"
			.. entry[4] .. "'", level + 1)
	elseif why == "type" then
		error(where .. ": " .. entry[4] .. ": not a value it takes: " .. type(entry[5]), level + 1)
	end
	error(where .. ": " .. entry[4] .. ": not a value it takes: '" .. tostring(entry[3]) .. "'",
		level + 1)
end

-- `lesh.panels.history{...}` configures; `lesh.panels.get("history",
-- "history_up", "height")` reads the set an action opens with ("" for the
-- panel's defaults).
local panels = setmetatable({
	get = function(panel, action, option)
		local value, why = api.panel_get(panel, action or "", option)
		if why ~= nil then
			error("lesh.panels.get: no such " .. why, 2)
		end
		return value
	end,
}, {
	__index = function(_, panel)
		if panel ~= "history" and panel ~= "directories" then
			panel = tostring(panel)
			error("lesh.panels: unknown panel '" .. panel .. "'"
				.. hint(closest(panel, { "history", "directories", "get" })), 2)
		end
		return function(map)
			return panel_config(panel, map, 1)   -- a tail call: no frame of its own
		end
	end,
})

-- --- lesh.prompt (#260, #284) ---------------------------------------------------------
--
-- A PROMPT IS A TYPED VALUE, AND NO VALUE IS A TABLE (#284). `P.set` builds
-- the engine's program through the same builder a template reaches, in one
-- crossing; nothing before it calls C or allocates once warm.
--
-- LEAVES ARE NUMBERS. `P.path(style)`, `P.git(style)`, any module by name and a
-- Lua module's constructor answer LEAF + module code * 2^42 + the packed style
-- (2^52, ten bits of code, 42 of style: the top of a Lua number's 53), worked
-- out here; a plain string (and `P.text(s)`, and `P.space`) is itself, a
-- literal. A leaf never touches the stack and never expires.
--
-- AGGREGATES ARE RECORDS ON THE SCRATCH STACK. `P.literal`, `P.char`, `P.env`,
-- a module given options, `P.group(...)` and `P(...)` write one record to
-- `stack` and answer a HANDLE: 2^51 + generation * 2^24 + the record's
-- position. A record is `kind, generation` then its fields: LITERAL style,
-- text, failed; CHAR style, normal, root, failed (seven slots each); MODULE
-- code, style, type, prefix, postfix, failed (eight). An absent field is
-- `false`; `failed` is a style (#515). GROUP and PROMPT n and n
-- children (leaves, handles or strings). Lua evaluates arguments before the
-- call, so a parent's children are always below it.
--
-- THE SCRATCH STACK'S CONTRACT (ADR-0013). One array, made once, shared by
-- every builder API and never replaced; it grows only past its high-water
-- mark. (1) A set releases everything its coroutine built, passed to it or
-- not, and bumps the generation; a set from another coroutine releases
-- nothing. (2) A handle whose records were released raises "prompt value used
-- after P.set; build it again" at the user's line, never renders something
-- else. (3) One owner coroutine, only while records are unconsumed: building
-- from another coroutine raises until the owner's next set.

local prompt, prompt_methods, unregistered_modules
do
local running = coroutine.running
local FIELD, CODE = 0x1000000, 0x40000000000            -- 2^24, 2^42
local LEAF, HANDLE = 0x10000000000000, 0x8000000000000  -- 2^52, 2^51
local LITERAL, CHAR, MODULE, GROUP, PROMPT = -1, -2, -3, -4, -5
local STALE = "prompt value used after P.set; build it again"

-- Module names by code, for `P.set` to resolve a leaf; codes by name.
local module_names, module_codes = {}, {}
local function module_code(name)
	local code = module_codes[name]
	if code == nil then
		code = #module_names + 1
		if code > 1023 then
			error("lesh.prompt: more than 1023 prompt modules", 3)
		end
		module_names[code] = name
		module_codes[name] = code
	end
	return code
end

local stack, top, generation, owner = nil, 0, 0, nil
-- Bytes the char records' `normal root` slots need, for `set` to size its
-- buffer without a counting pass.
local char_bytes = 0

local function new_stack()
	local ok, new = pcall(require, "table.new")
	if ok and type(new) == "function" then
		return new(64, 0)
	end
	local t = {}
	for i = 1, 64 do
		t[i] = false
	end
	return t
end

-- Opens or continues a build: the stack exists and this coroutine owns it.
-- Inlined into both pushers as `if top == 0 then ... elseif running() ~= owner`.
local function open_stack()
	if stack == nil then
		stack = new_stack()
	end
	owner = running()
end

-- `level` counts from the caller: 2 from a constructor, 3 from a pusher.
-- Returns only when the stack was released to this coroutine.
local costatus = coroutine.status
local function other_coroutine(who, level)
	-- A DEAD OWNER HOLDS NOTHING (#315): a task that raised mid-build, whose
	-- thread was replaced, or one that ended without a set. Its values can
	-- never be set, so they are released as a set would, and the stack is
	-- this coroutine's. The main thread (nil here) never dies.
	if owner ~= nil and costatus(owner) == "dead" then
		top, char_bytes = 0, 0
		generation = (generation + 1) % FIELD
		owner = running()
		return
	end
	error(who .. ": a prompt value is being built in another coroutine", level + 1)
end

-- The position of a live handle's record, or nil once it was released.
local function record_of(h)
	local base = h % FIELD
	if base < 1 or base > top or stack[base + 1] ~= floor(h / FIELD) % FIELD then
		return nil
	end
	local kind = stack[base]
	if type(kind) ~= "number" or kind >= 0 then
		return nil
	end
	return base
end

-- Why child `i` is refused; the cold half of push_list's check.
local function bad_child(who, i, c)
	-- bad_child (1), push_list (2), constructor (3), user (4)
	if type(c) == "number" and c >= HANDLE and c < LEAF then
		if record_of(c) == nil then
			error(who .. ": " .. STALE, 4)
		end
		error(who .. ": argument " .. i .. " is not a segment (a prompt)", 4)
	end
	error(who .. ": argument " .. i .. " is not a segment (a " .. type(c) .. ")", 4)
end

-- The two pushers are called as `local h = push_...(...); return h`, never as
-- a tail call: a tail call drops the constructor's frame, and the error levels
-- below, counted from it, would name the wrong line.

-- GROUP or PROMPT: n, then the children, as varargs - no table. Up to eight
-- children land in one multiple assignment (the slots past `n` get nil, above
-- the top); `select` copies the rest. Then each is checked where it lies: a
-- string or a leaf passes, a handle must be live and not a whole prompt.
local function push_list(kind, who, ...)
	if top == 0 then
		open_stack()
	elseif running() ~= owner then
		other_coroutine(who, 3)
	end
	local n = select("#", ...)
	local base = top + 1
	local s = stack
	s[base + 3], s[base + 4], s[base + 5], s[base + 6], s[base + 7], s[base + 8], s[base + 9],
		s[base + 10] = ...
	for i = 9, n do
		s[base + 2 + i] = (select(i, ...))
	end
	for i = 1, n do
		local c = s[base + 2 + i]
		if type(c) ~= "string" then
			if type(c) ~= "number" then
				bad_child(who, i, c)
			end
			if c < LEAF then
				local at = c % FIELD
				local k = s[at]
				if c < HANDLE or at < 1 or at > top or s[at + 1] ~= floor(c / FIELD) % FIELD
						or type(k) ~= "number" or k >= 0 or k == PROMPT then
					bad_child(who, i, c)
				end
			end
		end
	end
	s[base], s[base + 1], s[base + 2] = kind, generation, n
	top = base + 2 + n
	return HANDLE + generation * FIELD + base
end

-- A MODULE.
local function push_record(who, code, style, slot, prefix, postfix, failed)
	if top == 0 then
		open_stack()
	elseif running() ~= owner then
		other_coroutine(who, 3)
	end
	local s = stack
	local base = top + 1
	s[base], s[base + 1], s[base + 2], s[base + 3] = MODULE, generation, code, style
	s[base + 4], s[base + 5] = slot or false, prefix or false
	s[base + 6], s[base + 7] = postfix or false, failed or false
	top = base + 7
	return HANDLE + generation * FIELD + base
end

local segment_options = { type = "string", prefix = "string", postfix = "string", failed = "style" }
local segment_option_names = sorted_keys(segment_options)

-- `{ failed }` of a text, as a style; called by a constructor.
local function read_failed(opts, who)
	if type(opts) ~= "table" then
		error(who .. ": options must be a table, not " .. type(opts), 3)
	end
	for k in next, opts do
		if k ~= "failed" then
			local file, line = caller(2)
			unknown(file, line, who .. " option", tostring(k), { "failed" })
		end
	end
	return opts.failed ~= nil and check_style(opts.failed, who, 3)
end

-- `{ type, prefix, postfix, failed }` as four values; called by a constructor.
local function read_options(opts, who)
	if type(opts) ~= "table" then
		error(who .. ": options must be a table, not " .. type(opts), 3)
	end
	local slot, prefix, postfix, failed
	for k, v in next, opts do
		local want = segment_options[k]
		if k == "failed" then
			failed = check_style(v, who, 3)
		elseif want == nil then
			local file, line = caller(2)
			unknown(file, line, who .. " option", tostring(k), segment_option_names)
		elseif type(v) ~= want then
			error(who .. ": option " .. k .. " must be a " .. want .. ", not " .. type(v), 3)
		elseif k == "type" then
			slot = v
		elseif k == "prefix" then
			prefix = v
		else
			postfix = v
		end
	end
	return slot, prefix, postfix, failed
end

-- `P.path(style, opts)` and every other module by name: a leaf, or a MODULE
-- record when it has options.
local function module_constructor(name)
	local code = module_code(name)
	local who = "lesh.prompt." .. name
	return function(style, opts)
		local id = style == nil and NONE or check_style(style, who, 2)
		if opts == nil then
			return LEAF + code * CODE + id
		end
		local slot, prefix, postfix, failed = read_options(opts, who)
		local h = push_record(who, code, id, slot, prefix, postfix, failed)
		return h
	end
end

local function check_char_text(t)
	if t ~= nil and (type(t) ~= "string" or find(t, " ", 1, true)) then
		error("lesh.prompt.char: texts are strings without blanks", 3)
	end
end

local function check_text(text, who)
	if type(text) ~= "string" or text == "" then
		error(who .. ": text must be a non-empty string, not " .. type(text), 3)
	end
end

local ENV, RIGHT = module_code("env"), module_code("right")

local prompt_constructors = {
	text = function(text)
		check_text(text, "lesh.prompt.text")
		return text
	end,
	-- The two hot records write their slots here rather than through
	-- push_record: one call fewer each. The checks' cold halves are calls.
	literal = function(text, style, opts)
		if type(text) ~= "string" or text == "" then
			check_text(text, "lesh.prompt.literal")
		end
		local id = style == nil and NONE or check_style(style, "lesh.prompt.literal", 2)
		local failed = opts ~= nil and read_failed(opts, "lesh.prompt.literal")
		if top == 0 then
			open_stack()
		elseif running() ~= owner then
			other_coroutine("lesh.prompt.literal", 2)
		end
		local s, base = stack, top + 1
		s[base], s[base + 1], s[base + 2], s[base + 3] = LITERAL, generation, id, text
		s[base + 4] = failed
		top = base + 6
		return HANDLE + generation * FIELD + base
	end,
	-- The prompt character: `normal` for a user, `root` for uid 0.
	char = function(normal, root, style, opts)
		if normal ~= nil and (type(normal) ~= "string" or find(normal, " ", 1, true)) then
			check_char_text(normal)
		end
		if root ~= nil and (type(root) ~= "string" or find(root, " ", 1, true)) then
			check_char_text(root)
		end
		local id = style == nil and NONE or check_style(style, "lesh.prompt.char", 2)
		local failed = opts ~= nil and read_failed(opts, "lesh.prompt.char")
		if top == 0 then
			open_stack()
		elseif running() ~= owner then
			other_coroutine("lesh.prompt.char", 2)
		end
		local s, base = stack, top + 1
		s[base], s[base + 1], s[base + 2] = CHAR, generation, id
		s[base + 3], s[base + 4], s[base + 5] = normal or false, root or false, failed
		char_bytes = char_bytes + (normal and #normal or 0) + 1 + (root and #root or 0)
		top = base + 6
		return HANDLE + generation * FIELD + base
	end,
	env = function(name, style, opts)
		if type(name) ~= "string" or not is_name(name) then
			error("lesh.prompt.env: a variable name, not " .. tostring(name), 2)
		end
		local id = style == nil and NONE or check_style(style, "lesh.prompt.env", 2)
		local prefix, postfix, failed
		if opts ~= nil then
			local _
			_, prefix, postfix, failed = read_options(opts, "lesh.prompt.env")
		end
		local h = push_record("lesh.prompt.env", ENV, id, name, prefix, postfix, failed)
		return h
	end,
	-- What follows it stands at the right edge (#516). The engine's marker, so a
	-- segment like a module's, without a style.
	right = function(opts)
		if opts == nil then
			return LEAF + RIGHT * CODE + NONE
		end
		local h = push_record("lesh.prompt.right", RIGHT, NONE, read_options(opts, "lesh.prompt.right"))
		return h
	end,
	group = function(...)
		if select("#", ...) == 0 then
			error("lesh.prompt.group: needs at least one segment", 2)
		end
		local h = push_list(GROUP, "lesh.prompt.group", ...)
		return h
	end,
}

-- The name in `why` a module may have been meant by, for a refused `set`. A
-- template has no constructors: only the engine's names stand in one.
local function meant(why, template)
	local name = string.match(why, "unknown module '([^']*)'")
	if name == nil then
		return ""
	end
	local names = names_from(api.prompt_module_name)
	names[#names + 1] = "right"
	if not template then
		for _, own in ipairs({ "text", "group", "space" }) do
			names[#names + 1] = own
		end
	end
	return hint(closest(name, names))
end

-- A NAME THAT IS NO MODULE YET MAY BECOME ONE: `P.weather` can stand above the
-- `P.module("weather", ...)` that makes it, or above the plugin that does, and
-- the name is looked up by the `set` that shows it. That is where a wrong one
-- raises. `leshper lua check` also names those that no `set` came to: `uses` is
-- each name's first use, kept for a check only.
local uses = checking and {} or nil
unregistered_modules = checking and function()
	local names = names_from(api.prompt_module_name)
	local known = {}
	for _, name in ipairs(names) do
		known[name] = true
	end
	for _, own in ipairs({ "text", "group", "space", "right", "set", "preset", "module" }) do
		names[#names + 1] = own
	end
	for _, use in ipairs(uses) do
		if not known[use[1]] then
			unknown(use[2], use[3], "prompt module", use[1], names)
		end
	end
end

-- `P.set`'s argument: nil, a template, or a live prompt handle.
local function check_surface(v)
	if v == nil or type(v) == "string" then
		return
	end
	local what = type(v)
	if what == "number" then
		if v >= HANDLE and v < LEAF then
			local base = record_of(v)
			if base == nil then
				error("lesh.prompt.set: " .. STALE, 3)
			end
			if running() ~= owner then
				error("lesh.prompt.set: a prompt value is being built in another coroutine", 3)
			end
			if stack[base] == PROMPT then
				return
			end
			what = "a segment"
		elseif v >= LEAF then
			what = "a segment"
		end
	end
	error("lesh.prompt.set: expected lesh.prompt(...) or a template string, not " .. what, 3)
end

prompt_methods = {
	MAIN = 0,
	CONTINUATION = 1,
	-- One blank: a plain string, so a constant.
	space = " ",
	-- `set(main[, continuation])`: prompt values or template strings; nil
	-- leaves that surface as it is. Both apply, or neither. The one C call of
	-- a typed prompt. It releases the records it consumed AND every value its
	-- coroutine built below them and never set: nothing else can be mid-build
	-- there (arguments are evaluated before the call), so a leftover value
	-- cannot pin the stack to its coroutine. Used again, a released value
	-- raises; it never renders as something else.
	set = function(main, continuation)
		check_surface(main)
		check_surface(continuation)
		local surface, why = api.prompt_set(stack or false, module_names, wide_fg, wide_bg,
			wide_attrs, main, continuation, top, char_bytes)
		if top > 0 and running() == owner then
			top, char_bytes, owner = 0, 0, nil
			generation = (generation + 1) % FIELD
		end
		if surface == false then
			return nil, "no prompt engine (no line editor)"
		end
		if surface ~= nil then
			error("lesh.prompt.set: " .. (surface == 0 and "main" or "continuation") .. ": " .. why
				.. meant(why, type(surface == 0 and main or continuation) == "string"), 2)
		end
		return true
	end,
	-- `preset(name)`: a theme by its name (#514). All of it is C's, so that a
	-- config without one loads no more than this.
	preset = function(name)
		return api.prompt_preset(name, prompt_methods.set)
	end,
	-- `module(name, fn(ctx) -> string)`: registers a Lua module, and answers
	-- its segment constructor.
	module = function(name, fn)
		if type(name) ~= "string" or find(name, "^[a-z][a-z0-9_]*$") == nil then
			error("lesh.prompt.module: name must be snake_case, not " .. tostring(name), 2)
		end
		if name == "right" then
			error("lesh.prompt.module: right is the name of the prompt's right side", 2)
		end
		if type(fn) ~= "function" then
			error("lesh.prompt.module: " .. name .. ": must be a function, not " .. type(fn), 2)
		end
		local file, line = caller(1)
		local ok, why = api.prompt_module_register(name, fn, file, line)
		if ok == nil then
			warn(file, line, "lesh.prompt.module: " .. name .. ": " .. tostring(why) .. " (no prompt engine)")
		end
		return prompt[name]
	end,
}

prompt = setmetatable({}, {
	-- `P.path(style, opts)`, `P.git(...)`, any module by name: one constructor
	-- each, made on first touch. The engine checks the name at `set`; one that
	-- could never be a module's is refused here.
	__index = function(t, name)
		local v = prompt_methods[name] or prompt_constructors[name]
		if v == nil then
			if type(name) ~= "string" or find(name, "^[a-z][a-z0-9_]*$") == nil then
				name = tostring(name)
				error("lesh.prompt: unknown module '" .. name .. "'"
					.. hint(closest(lower(name), names_from(api.prompt_module_name))), 2)
			end
			if uses ~= nil then
				uses[#uses + 1] = { name, caller(1) }
			end
			v = module_constructor(name)
			prompt_constructors[name] = v
		end
		rawset(t, name, v)
		return v
	end,
	__call = function(_, ...)
		local h = push_list(PROMPT, "lesh.prompt", ...)
		return h
	end,
})

end

return {
	api = api, opt = opt, var = var, env = env, alias = alias,
	keys = keys, actions = actions, keymaps = keymaps, keymap = keymap, action = action,
	theme = theme, color = color, ui = ui, run = run, on = on, hooks = hooks, builtin = builtin, styles = styles, prompt = prompt,
	timer = timer, sleep = api.sleep, async = api.async, job = job, reactor = reactor, lazy = lazy, own_plugins = own_plugins,
	complete = complete, banner = banner, panels = panels, terminal = terminal,
	jit = api.jit, now = api.now,
}, unregistered_modules
