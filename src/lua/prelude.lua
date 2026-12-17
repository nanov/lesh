-- lesh.opt, lesh.var, lesh.env and lesh.alias, written over lesh.api
-- (#276, ADR-0013).
--
-- TWO LAYERS. `lesh.api` is one lua_CFunction per shell-state verb
-- (src/runtime/abi.h, src/lua/api.cpp): thin, 1:1, 0-based. This file is the
-- ergonomic layer over it: table forms, type checks before the crossing,
-- warnings for unknown names, provenance. It reaches C only through `api`.
--
-- Loaded once per state, the first time a script touches one of the five.
-- `...` is the `lesh.api` table and `debug.getinfo` as the state was created
-- with it.
--
-- The checks below run in Lua even though `api` checks types too: here an
-- error can name the user's own line, which a C function called from this
-- file cannot.

local api, getinfo = ...

local type, next, error, tostring, setmetatable = type, next, error, tostring, setmetatable
local find, byte, sort, min = string.find, string.byte, table.sort, math.min

-- --- lesh.* helpers ------------------------------------------------------------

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
	end
	local best, best_d = nil, 3
	for _, candidate in next, option_names do
		local d = distance(name, candidate)
		if d < best_d then
			best, best_d = candidate, d
		end
	end
	return best
end

local function unknown_option(file, line, name)
	local near = closest_option(name)
	warn(file, line, "unknown option '" .. name .. "'"
		.. (near and (" (did you mean '" .. near .. "'?)") or ""))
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

local opt = setmetatable({}, {
	__index = function(_, name)
		if type(name) ~= "string" then
			error("lesh.opt: option name must be a string, not " .. type(name), 2)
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
		if type(value) ~= "boolean" then
			error("lesh.opt: " .. name .. ": value must be a boolean, not " .. type(value), 2)
		end
		local file, line = caller(1)
		one[name] = value
		local failed = api.option_set(one, file, line)
		one[name] = nil
		if failed ~= 0 then
			unknown_option(file, line, name)
		end
	end,
	__call = function(_, map)
		if type(map) ~= "table" then
			error("lesh.opt: expected a table, not " .. type(map), 2)
		end
		for k, v in next, map do
			if type(k) ~= "string" then
				error("lesh.opt: option names must be strings, not " .. type(k), 2)
			end
			if type(v) ~= "boolean" then
				error("lesh.opt: " .. k .. ": value must be a boolean, not " .. type(v), 2)
			end
		end
		local file, line = caller(1)
		local failed, failures = api.option_set(map, file, line)
		if failed ~= 0 then
			for _, name in next, sorted_keys(failures) do
				unknown_option(file, line, name)
			end
		end
	end,
})

-- --- lesh.var and lesh.env -------------------------------------------------------

local function variables(which, get, set)
	local function check(name, value)
		if type(name) ~= "string" or not is_name(name) then
			error(which .. ": " .. tostring(name) .. ": bad variable name", 3)
		end
		local t = type(value)
		if t ~= "string" and t ~= "number" and value ~= false then
			error(which .. ": " .. name .. ": value must be a string, a number, false or nil, not "
				.. t, 3)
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
		__index = function(_, name)
			if type(name) ~= "string" then
				error(which .. ": variable name must be a string, not " .. type(name), 2)
			end
			return (get(name))
		end,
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

local var = variables("lesh.var", api.var_get, api.var_set)
local env = variables("lesh.env", api.env_get, api.env_set)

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

return { api = api, opt = opt, var = var, env = env, alias = alias }
