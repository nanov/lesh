-- Mistakes lua-language-server must report with lesh's types (#287). A line
-- ending in `--> CODE` is one it has to flag with that diagnostic;
-- `LuaTypes.TheLanguageServerAgrees` checks that it flags those and no other.

local K, A, M, S, P = lesh.keys, lesh.actions, lesh.keymaps, lesh.styles, lesh.prompt

-- The server does not check an assignment through a global's path
-- (`opt.noclobber = "yes"`), only through a local.
local opt, alias, complete, terminal = lesh.opt, lesh.alias, lesh.complete, lesh.terminal

lesh.cdm("true") --> undefined-field
lesh.cmd(42) --> param-type-mismatch
opt.noclobber = "yes" --> assign-type-mismatch
alias.ll = 3 --> assign-type-mismatch
lesh.plugins("git") --> param-type-mismatch
print(K.contrl) --> undefined-field
print(S.boldd) --> undefined-field
lesh.keymap.set(M.emacs, K(S.bold), A.yank) --> param-type-mismatch
lesh.keymap.set("emacs", "ctrl+g", 42) --> param-type-mismatch
lesh.keymap.set("emacs", "ctrl+g", function(buf)
	buf:insrt("x") --> undefined-field
	buf:insert() --> missing-parameter
	buf:set_cursor("end") --> param-type-mismatch
end)
lesh.action{ desc = "no name", run = function() end } --> missing-fields
lesh.on("precmd", function(ev) print(ev.duration) end) --> undefined-field
lesh.on("precmdd", function() end) --> param-type-mismatch
lesh.builtin{ name = "x" } --> missing-fields
lesh.timer("10", function() end) --> param-type-mismatch
lesh.run("ls -l") --> param-type-mismatch
lesh.run({ "ls" }, { timeout = "2s" }) --> assign-type-mismatch
complete.case = "clever" --> assign-type-mismatch
terminal.notify = "soon" --> assign-type-mismatch
lesh.terminal.titel = true --> inject-field
lesh.complete.csae = "smart" --> inject-field
lesh.complete.popup.max_with = 3 --> inject-field
lesh.panels.histroy{ height = 3 } --> undefined-field
lesh.color.darken("#ffffff") --> missing-parameter
print(lesh.term.caps.colours) --> undefined-field
lesh.terminal{ title = "on" } --> assign-type-mismatch
P.set(P(P.path(A.yank))) --> param-type-mismatch
P.char("$", "#", S.green, "extra") --> redundant-parameter
lesh.reactor{
	name = "r",
	events = { "buffer_change" }, --> assign-type-mismatch
	run = function(req)
		req:spam(1, 2) --> undefined-field
	end,
}
lesh.sound.note("C4", 1, "sinus") --> param-type-mismatch
require("lesh.sound").toon(1) --> undefined-field
os.execute("ls") --> deprecated
io.popen("ls") --> deprecated
os.exit(1) --> deprecated
print(io.read("q")) --> param-type-mismatch
os.setlocale("C") --> undefined-field
