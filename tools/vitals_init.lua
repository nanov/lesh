-- The configuration of tools/vitals.py's "configured prompt": what a usual one has,
-- a few of each kind. A change here moves the baseline, so leave it as it is unless
-- lesh stops reading it, and run `python3 tools/vitals.py --update` then.
lesh.opt{ noclobber = true, extendedglob = true }
lesh.env{ EDITOR = "vi", LESS = "-R" }
lesh.var{ HISTSIZE = "50000", SAVEHIST = "50000" }
lesh.alias{ ll = "ls -l", la = "ls -la", g = "git", gs = "git status", gd = "git diff" }
lesh.complete{ menu = "popup", auto = true, case = "smart" }
lesh.theme.set{ suggestion = "#808080", ["command.unknown"] = "red.bold" }
lesh.keymap.set("emacs", "escape escape", "toggle_sudo")
lesh.on("chpwd", function() end)

local P, S = lesh.prompt, lesh.styles
P.set(P(P.path(S.cyan), P.group(" ", P.git(S.magenta)), " ", P.char("»", "#", S.blue), " "),
	P(P.literal("\\", S.red), " "))
