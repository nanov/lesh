---@meta _
--@ LuaCATS annotations for the whole of `lesh.*` (#287): the one place that holds
--@ the types and one-line docs the code itself does not say. src/ui/lua_types.cpp
--@ expands it when `leshper lua types` runs:
--@
--@   a line starting `--@ `         is dropped (these comments)
--@   `--@each LIST TEMPLATE`        is TEMPLATE once per name in LIST, with $q
--@                                  the name quoted, $f the name as a field and
--@                                  $ the name itself
--@   `--@each {a,b} TEMPLATE`       the same over names written here
--@
--@ The lists are read from the tables the API reads. `LuaTypes` fails when a
--@ name or an argument here is not in the API, or the other way round.

-- LuaLS types for lesh's Lua API, written by `leshper lua types`. Run it again
-- after an upgrade; edits to this file are lost. The full reference is
-- docs/lua/reference.md in lesh's repository.

--- Keys, actions, keymaps and styles --------------------------------------------

-- Numbers when a config runs. Classes of their own here, so the language server
-- can tell a key from a style.

---A key code: a base key and its modifiers in one number. Made by `lesh.keys`.
---@class lesh.Key
---@operator add(lesh.Key): lesh.Key

---The id of an editor action. Made by `lesh.actions` and `lesh.action`.
---@class lesh.Action

---The id of a keymap. Made by `lesh.keymaps` and `lesh.keymap.new`.
---@class lesh.Keymap

---A packed style: attributes, foreground and background in one number. Made by `lesh.styles`.
---@class lesh.Style

---A piece of a prompt. One with text or options in it lasts until the next `lesh.prompt.set`.
---@class lesh.PromptSegment

---A whole prompt, for `lesh.prompt.set`. Good for one `set`.
---@class lesh.PromptValue

---A key as a string: `"ctrl+g"`, or `"ctrl+x ctrl+e"` for a sequence.
---@alias lesh.KeySpec lesh.Key|string

---@alias lesh.ActionName
--@each actions ---| $q
---| string

---@alias lesh.KeymapName
--@each keymaps ---| $q
---| string

---What a key can be bound to; `false` removes the binding.
---@alias lesh.KeyTarget lesh.Action|lesh.ActionName|false|fun(buf: lesh.Buffer, inv: lesh.Invocation)

---A style value or its spelling: `"cyan.bold"`, `"#89dceb"`, `"#fff+#333"`.
---@alias lesh.StyleSpec lesh.Style|string

---A theme slot. Plugins may name slots of their own.
---@alias lesh.RoleName
--@each roles ---| $q
---| string

--- Handles -------------------------------------------------------------------------

---What a call that starts something answers.
---@class lesh.Handle
local Handle = {}

---Ends it: unsubscribes, stops or unregisters. A second call does nothing.
function Handle:close() end

---Whether this registration still runs.
---@return boolean
function Handle:alive() end

---@class lesh.ReactorHandle: lesh.Handle
local ReactorHandle = {}

---Unregisters the reactor.
function ReactorHandle:close() end

---Whether this registration still runs.
---@return boolean
function ReactorHandle:alive() end

---Runs the reactor again on the current line, with the event `"timer"`.
---@return true? ok
---@return "closed"? err
function ReactorHandle:wake() end

---@class lesh.Job: lesh.Handle
---@field pid integer The program's process id.
local Job = {}

---Waits for the job, yielding the task. Only inside a task.
---@param seconds? number Give up after this long; the job keeps running.
---@return lesh.RunResult? result
---@return "timeout"? err
function Job:wait(seconds) end

---Writes to the job's stdin. The job needs `stdin = true`.
---@param data string
---@return true? ok
---@return "closed"? err
function Job:write(data) end

---Closes the job's stdin.
function Job:close_stdin() end

---Signals the job's process group.
---@param signal? string|integer `"INT"`, `"SIGINT"` or a number; `TERM` by default.
---@return true? ok
---@return "closed"? err
function Job:kill(signal) end

---Whether the job is still running.
---@return boolean
function Job:alive() end

---Ends the job: SIGTERM, then SIGKILL two seconds later. `on_exit` still runs.
function Job:close() end

--- The line buffer -----------------------------------------------------------------

---The line, as a key binding sees it. Positions are 1-based bytes. Valid until the
---binding returns or waits.
---@class lesh.Buffer
local Buffer = {}

---The line's length in bytes.
---@return integer
function Buffer:len() end

---The cursor's position.
---@return integer
function Buffer:cursor() end

---The byte at `i`, or nil past the end.
---@param i integer
---@return integer?
function Buffer:byte(i) end

---Whether the line starts with `prefix`. Allocates nothing.
---@param prefix string
---@return boolean
function Buffer:has_prefix(prefix) end

---A copy of the whole line.
---@return string
function Buffer:text() end

---A copy of bytes `i` to `j`, as `string.sub` counts them.
---@param i integer
---@param j? integer The end of the line by default.
---@return string
function Buffer:sub(i, j) end

---Inserts `text` at the cursor.
---@param text string
function Buffer:insert(text) end

---Replaces bytes `i` to `j`. `j = i - 1` inserts before `i`.
---@param i integer
---@param j integer
---@param text string
function Buffer:replace(i, j, text) end

---Replaces the whole line.
---@param text string
function Buffer:set(text) end

---Moves the cursor.
---@param i integer
function Buffer:set_cursor(i) end

---Whether the line was edited while the binding waited in `lesh.run`.
---@return boolean
function Buffer:changed() end

---@class lesh.Invocation
---@field key? lesh.Key The last key pressed; nil when no key ran the action.
---@field count? integer The numeric argument, if one was given.

--- Events --------------------------------------------------------------------------

---@alias lesh.EventName
--@each events ---| $q

---Before an accepted line runs.
---@class lesh.Event.preexec
---@field line string

---After a line finishes, before the prompt.
---@class lesh.Event.precmd
---@field status integer The line's exit status.
---@field duration_ms integer

---After the working directory changed, once per line.
---@class lesh.Event.chpwd
---@field old string
---@field new string

---Before the shell ends.
---@class lesh.Event.exit
---@field status integer

---The terminal answered lesh's questions; the argument is `lesh.term.caps`.
---@class lesh.Event.term_caps: lesh.TermCaps

---The terminal switched between light and dark.
---@class lesh.Event.color_scheme
---@field scheme "dark"|"light"

---The terminal window gained or lost focus.
---@class lesh.Event.focus
---@field focused boolean

--- The lesh table ------------------------------------------------------------------

---lesh's Lua API.
---@class lesh
lesh = {}

---`lesh.version.api` rises with each addition, so a config can test for one.
---@class lesh.Version
---@field lesh string
---@field luajit string
---@field api integer
lesh.version = {}

---Runs shell code in this shell and answers its exit status.
---@param source string
---@return integer status
function lesh.cmd(source) end

---Runs a shell file as `. path` does: its aliases, functions, options and
---variables stay. A `~` at the start is expanded and `$PATH` is never searched.
---@param path string
---@return boolean ok
---@return string? reason
function lesh.source(path) end

---Runs init.lua again. A file that raises changes nothing.
---@return true? ok
---@return string? err
function lesh.reload() end

---Whether this code runs in a subshell: `( )`, `$( )` or a pipeline stage.
---@return boolean
function lesh.in_subshell() end

---The monotonic clock, in milliseconds.
---@return number ms
function lesh.now() end

---Lets LuaJIT compile `fn` and the functions defined inside it while the config
---loads. After the load it does so without being asked.
---@generic F: function
---@param fn F
---@return F
function lesh.jit(fn) end

---Prints the lesh banner.
---@class lesh.Banner
---@overload fun()
lesh.banner = {}

---The banner's bytes.
---@return string
function lesh.banner.text() end

--- Shell state ---------------------------------------------------------------------

---Shell options, by `set -o`'s and zsh's names. `no` in front turns one around; case
---and underscores do not count. lesh warns about a name it does not know.
---@class lesh.Opt
---@field wordchars? string The characters that count as part of a word, zsh's `$WORDCHARS`.
--@each options ---@field $f? boolean
---@field [string] boolean
---@overload fun(options: lesh.Opt)
lesh.opt = {}

---@alias lesh.VariableValue string|number|false

---Shell variables. Reading answers a string or nil; `false` or nil unsets.
---@class lesh.Var
---@field [string] any
---@overload fun(values: table<string, lesh.VariableValue>)
lesh.var = {}

---Exported variables. Writing is `export NAME=value`; `false` or nil unsets.
---@class lesh.Env
---@field [string] any
---@overload fun(values: table<string, lesh.VariableValue>)
lesh.env = {}

---Aliases. `false` or nil removes one.
---@class lesh.Alias
---@field [string] string|false|nil
---@overload fun(aliases: table<string, string|false>)
lesh.alias = {}

---@class lesh.AbbreviationOptions
---@field [1] string What it becomes.
---@field position? "command"|"anywhere" As a command's name, which is the default, or as any word.
---@field command? string|string[] Only as an argument of these commands.
---@field cursor? string Where the cursor goes: this is taken out of the text.

---Abbreviations: a word that becomes its text when you type Space, `;`, `|`, `&`,
---`<`, `>`, `)` or Enter behind it. `false` or nil removes one.
---@class lesh.Abbr
---@field [string] string|lesh.AbbreviationOptions|false|nil
---@overload fun(abbreviations: table<string, string|lesh.AbbreviationOptions|false>)
lesh.abbr = {}

---A plugin lesh ships: an alias pack, or `sudo`, `copybuffer`, `dirhistory` and
---`colored-man-pages`. `leshper plugins` lists them, `leshper plugins git`
---what one holds.
---@alias lesh.PackName
--@each packs ---| $q

---@class lesh.PackOptions
---@field except? string[] Aliases of this pack to leave out.

---A plugin of your own: `lua/plugins/<name>.lua` beside init.lua. Say when to load
---it, with `keys`, `commands`, `events` or `start = true`.
---@class lesh.PluginSpec
---@field keys? (lesh.KeySpec|lesh.LazyKey)[] At the first press. A bare key is bound in `emacs`.
---@field commands? (string|lesh.LazyCommand)[] At the first use.
---@field events? lesh.EventName[] At the first of these.
---@field start? boolean At startup.
---@field opts? table What the file's `setup` function gets.

---@class lesh.Packs
---@field [integer] lesh.PackName
--@each packs ---@field $f? lesh.PackOptions
---@field [string] lesh.PluginSpec

---Turns plugins on: `lesh.plugins{ "git", docker = { except = { "dr" } } }`, and your
---own: `mine = { keys = { "ctrl+t" } }`.
---Your own alias or function of a name wins, and so does your `unalias`.
---@param packs lesh.Packs
function lesh.plugins(packs) end

--- Keys and actions ----------------------------------------------------------------

---Base keys and modifiers. `K(K.ctrl, K.g)` makes a chord; a capital is shift and
---the letter.
---@class lesh.Keys
--@each keys ---@field $f lesh.Key
---@overload fun(key: lesh.Key, ...: lesh.Key): lesh.Key
lesh.keys = {}

---Action ids by name. An action a config registers with `lesh.action` is here too.
---@class lesh.Actions
--@each actions ---@field $f lesh.Action
---@field [string] lesh.Action
lesh.actions = {}

---Keymap ids by name. A keymap made with `lesh.keymap.new` is here too.
---@class lesh.Keymaps
--@each keymaps ---@field $f lesh.Keymap
---@field [string] lesh.Keymap
lesh.keymaps = {}

---Binds many keys at once: `lesh.keymap{ [lesh.keymaps.emacs] = { [key] = action } }`.
---@class lesh.KeymapApi
---@overload fun(maps: table<lesh.Keymap|lesh.KeymapName, table<lesh.KeySpec, lesh.KeyTarget>>)
lesh.keymap = {}

---Binds a key: `set("emacs", key, action)`, or `set("emacs", action, key1, key2, ...)`
---for a sequence.
---@param keymap lesh.Keymap|lesh.KeymapName
---@param key lesh.KeySpec
---@param action lesh.KeyTarget
---@overload fun(keymap: lesh.Keymap|lesh.KeymapName, action: lesh.KeyTarget, key: lesh.KeySpec, ...: lesh.KeySpec)
function lesh.keymap.set(keymap, key, action) end

---Creates a keymap.
---@param name string
---@param copy_of? lesh.Keymap|lesh.KeymapName Start with this keymap's bindings.
---@return lesh.Keymap
function lesh.keymap.new(name, copy_of) end

---@class lesh.Binding
---@field key string In `bind`'s notation, `<C-g>`.
---@field action string
---@field file? string Where Lua bound it; absent for a shipped binding.
---@field line? integer

---Every binding in a keymap.
---@param keymap lesh.Keymap|lesh.KeymapName
---@return lesh.Binding[]
function lesh.keymap.list(keymap) end

---@class lesh.ActionSpec
---@field name string snake_case. An existing name is replaced; the original stays as `.name`.
---@field desc? string
---@field run fun(buf: lesh.Buffer, inv: lesh.Invocation)

---Registers an editor action. Answers nil when there is no line editor.
---@class lesh.ActionApi
---@overload fun(spec: lesh.ActionSpec): lesh.Action?
lesh.action = {}

---@class lesh.ActionInfo
---@field name string
---@field desc? string Set for a Lua action, as are `file` and `line`.
---@field file? string
---@field line? integer

---Every action, by name.
---@return lesh.ActionInfo[]
function lesh.action.list() end

--- Hooks ---------------------------------------------------------------------------

---Calls `handler` on every `event`. The event table is reused, so copy a field you
---want to keep.
---@param event lesh.EventName
---@param handler function
---@return lesh.Handle? handle
---@return string? err
--@each events ---@overload fun(event: $q, handler: fun(ev: lesh.Event.$)): lesh.Handle?, string?
function lesh.on(event, handler) end

---@class lesh.Hooks
lesh.hooks = {}

---@class lesh.HookInfo
---@field event lesh.EventName
---@field file? string
---@field line? integer
---@field errors integer How often the handler raised.

---The subscribed handlers, in order.
---@return lesh.HookInfo[]
function lesh.hooks.list() end

--- Command specs -------------------------------------------------------------------

---Where a value's candidates come from.
---@alias lesh.SourceName
--@each sources ---| $q

---@class lesh.CompleteContext
---@field words string[] The command's words, unquoted.
---@field current integer The index of the word being completed.
---@field prefix string That word.
---@field context "argument"|"option"|"option_value"
---@field command string
---@field path? string[] In a spec: the subcommands named on the line.
---@field option? string In a spec: the option whose value is wanted; nil for an operand.

---@class lesh.Candidate
---@field [1]? string The word.
---@field [2]? string Its description.
---@field label? string The word, when not at `[1]`.
---@field description? string The description, when not at `[2]`.
---@field kind? "option"|"file"|"directory"|"dir"|"executable"|"plain"|"branch"|"command"|"variable"

---@class lesh.Candidates
---@field [integer] string|lesh.Candidate
---@field files? boolean Add files.
---@field dirs? boolean Add directories.
---@field commands? boolean Add commands.

---nil passes the question on.
---@alias lesh.CompleteAnswer lesh.Candidates|"files"|"dirs"|"directories"|"commands"|nil

---@alias lesh.CompleteFunction fun(ctx: lesh.CompleteContext): lesh.CompleteAnswer

---A word and its description: `{ "auto", "on a terminal" }`.
---@class lesh.Word
---@field [1] string
---@field [2]? string
---@field desc? string
---@field description? string

---@alias lesh.Words table<integer|string, string|lesh.Word>

---@class lesh.ValueSpec
---@field type? lesh.SourceName|lesh.SourceName[]
---@field choices? lesh.Words
---@field placeholder? string The name help shows.

---What an option's argument or an operand can be: words, a source, a function, or
---`{ type, choices, placeholder }`.
---@alias lesh.Value lesh.SourceName|lesh.CompleteFunction|lesh.ValueSpec|lesh.Words

---`{ "-v", "--verbose", "say more", repeatable = true }`: the spellings, then the
---description, then the fields.
---@class lesh.OptionSpec
---@field [integer] string
---@field desc? string
---@field description? string
---@field arg? lesh.Value The option takes a value.
---@field repeatable? boolean Offered again after it was used.
---@field persistent? boolean Valid in every subcommand below.
---@field excludes? string[] Options it cannot be used with.

---A subcommand, nested to any depth.
---@class lesh.CommandSpec
---@field desc? string
---@field options? table<integer|string, string|lesh.OptionSpec>
---@field positional? lesh.Value[] One value per operand, in order.
---@field args? lesh.Value Every operand after `positional`.
---@field commands? table<string, lesh.CommandSpec>

---@class lesh.ProviderSpec
---@field options? table<integer|string, string|lesh.OptionSpec>
---@field positional? lesh.Value[] One value per operand, in order.
---@field args? lesh.Value Every operand after `positional`.
---@field commands? table<string, lesh.CommandSpec>

---@class lesh.BuiltinOpts
---@field path string[] The subcommands named.
---@field options table<string, any> By long name: `true`, a count, the value, or a list of values.
---@field operands string[]

---@class lesh.BuiltinSpec: lesh.CommandSpec
---@field name string
---@field run fun(argv: string[], opts: lesh.BuiltinOpts): integer|boolean|nil
---@field usage? string Replaces the usage line `--help` prints.
---@field help? boolean `false` leaves `--help` to `run`.

---Registers a command written in Lua. The table form also gives it completion,
---`--help` and a check of its arguments. `argv[1]` is the command's name.
---@param name string
---@param run fun(argv: string[]): integer|boolean|nil The number is the exit status; nil and `true` are 0, `false` is 1.
---@return lesh.Handle
---@overload fun(spec: lesh.BuiltinSpec): lesh.Handle
function lesh.builtin(name, run) end

---@class lesh.LazyKey
---@field [1] lesh.Keymap|lesh.KeymapName
---@field [2] lesh.KeySpec

---A command with its spec, checked and completed before the module loads.
---@class lesh.LazyCommand: lesh.CommandSpec
---@field [1] string
---@field usage? string
---@field help? boolean

---@class lesh.LazySpec
---@field module string What `require` loads.
---@field keys? (lesh.KeySpec|lesh.LazyKey)[] A bare key is bound in `emacs`.
---@field commands? (string|lesh.LazyCommand)[]
---@field events? lesh.EventName[]
---@field opts? table What the module's `setup` function gets.

---Loads a module on its first key, command or event. Only while a config loads.
---@param spec lesh.LazySpec
function lesh.lazy(spec) end

--- Completion ----------------------------------------------------------------------

---@alias lesh.PopupColumn "kind"|"label"|"description"|"source"|"origin"

---@class lesh.PopupColumns
---@field [integer] lesh.PopupColumn
---@field gap? integer Cells between the group's columns, 0 to 8.

---@class lesh.PopupDoc
---@field enabled? boolean
---@field max_width? integer
---@field max_height? integer

---@class lesh.PopupSettings
---@field row? "minimal"|"short"|"medium"|"long"|string A preset or a row template.
---@field columns? (lesh.PopupColumn|lesh.PopupColumns)[] The older spelling of `row`.
---@field max_width? number A fraction of the screen, or cells.
---@field max_height? integer
---@field placement? "below"|"above"
---@field scrollbar? boolean
---@field doc? lesh.PopupDoc|boolean The description box beside the popup.
---@field chrome? lesh.ChromeSettings

---@class lesh.CompleteSettings
---@field case? "sensitive"|"insensitive"|"smart" How typed letters match names.
---@field fuzzy? boolean Fall back to names that contain the letters.
---@field menu? "select"|"below"|"cycle"|"list"|"popup" What an ambiguous Tab opens.
---@field auto? boolean Open the popup by itself while a word is typed.
---@field colors? "ls"|"none"
---@field groups? boolean A header above each kind.
---@field dirs_first? boolean
---@field preselect? boolean Tab opens the popup on its first row, with that name in the line.
---@field popup? lesh.PopupSettings
---@field enter? "moved"|"accept"|"line" What Enter does in the popup.

---The settings in force.
---@class lesh.Popup: lesh.PopupSettings
---@field columns lesh.PopupColumns[]|any
---@field doc lesh.PopupDoc|any
---@field chrome lesh.Chrome|any

---Completion settings. Call it with a table to set several.
---@class lesh.Complete: lesh.CompleteSettings
---@field popup lesh.Popup
---@overload fun(settings: lesh.CompleteSettings)
local Complete = {}

---@type lesh.Complete
lesh.complete = nil

---Answers Tab for the arguments of `command`; `"*"` is the fallback.
---@param command string
---@param provider lesh.CompleteFunction|lesh.ProviderSpec
---@return lesh.Handle? handle
---@return "no line editor"? err
function Complete.provider(command, provider) end

---A part of a row template.
---@class lesh.RowPart

---@class lesh.RowOpts
---@field type? string The column's width rule: `"max=30%"`, `"fill"`.
---@field prefix? string
---@field postfix? string

---@alias lesh.RowField fun(style?: string, opts?: lesh.RowOpts): lesh.RowPart

---Builds a row template: `R(R.kind(), " ", R.label("match"))`. A bare string is
---literal text.
---@class lesh.Row
--@each row_fields ---@field $f lesh.RowField
---@overload fun(...: string|lesh.RowPart): string
local Row = {}

---@type lesh.Row
Complete.row = nil

---A field by name.
---@param name string
---@param style? string
---@param opts? lesh.RowOpts
---@return lesh.RowPart
function Row.field(name, style, opts) end

---Text, with a style.
---@param text string
---@param style? string
---@return lesh.RowPart
function Row.literal(text, style) end

---Parts shown only on rows where a field among them has a value.
---@param ... string|lesh.RowPart
---@return lesh.RowPart
function Row.group(...) end

--- Panels --------------------------------------------------------------------------

---@class lesh.PanelOptions
---@field height? integer
---@field max_height? number Cells, or a fraction of the screen.
---@field placement? "below"|"above"
---@field input? "line"|"panel" Where the query is typed.
---@field filter? "global"|"session"|"directory"
---@field query? "empty"|"line"|"prefix" What the query starts as.
---@field row? "minimal"|"short"|"medium"|"long"|string A preset or a row template.
---@field columns? ("duration"|"age"|"exit"|"cwd"|"command")[]
---@field reverse? boolean The newest entry at the bottom.
---@field numbers? boolean
---@field hints? boolean
---@field tabs? boolean

---@class lesh.PanelSettings: lesh.PanelOptions
---@field styles? table<lesh.RoleName, lesh.StyleSpec>
---@field chrome? lesh.ChromeSettings

---Options for one action that opens the history panel.
---@class lesh.HistoryActions
--@each panel_actions ---@field $f? lesh.PanelOptions

---@class lesh.HistorySettings: lesh.PanelSettings
---@field actions? lesh.HistoryActions

---The built-in panels' settings.
---@class lesh.Panels
lesh.panels = {}

---Configures the history panel (Ctrl-R).
---@param settings lesh.HistorySettings
function lesh.panels.history(settings) end

---Configures the directories panel.
---@param settings lesh.PanelSettings
function lesh.panels.directories(settings) end

---One option as the panel has it; `""` for `action` reads the panel's defaults.
---@param panel "history"|"directories"
---@param action string?
---@param option string
---@return string
function lesh.panels.get(panel, action, option) end

--- Theme, colours and chrome ---------------------------------------------------------

---A derived colour: `{ from = "bg", darken = 0.06 }`, `{ from = a, mix = b, amount = t }`
---or `{ from = a, over = b, alpha = t }`.
---@class lesh.DerivedColor
---@field from lesh.ColorSpec
---@field darken? number
---@field lighten? number
---@field elevate? number Away from the background; below 0, toward it.
---@field saturate? number
---@field desaturate? number
---@field mix? lesh.ColorSpec
---@field amount? number
---@field over? lesh.ColorSpec
---@field alpha? number

---A colour's name, `"#rrggbb"`, `"<role>.bg"`, a palette number or a derivation.
---@alias lesh.ColorSpec string|integer|lesh.DerivedColor

---@class lesh.RoleStyle
---@field fg? lesh.ColorSpec
---@field bg? lesh.ColorSpec
---@field bold? boolean
---@field dim? boolean
---@field italic? boolean
---@field underline? boolean
---@field undercurl? boolean
---@field strikethrough? boolean
---@field reverse? boolean

---@class lesh.Kinds
---@field preset? "letters"|"nerd"
---@field command? string
---@field file? string
---@field directory? string
---@field dir? string
---@field executable? string
---@field exec? string
---@field symlink? string
---@field link? string
---@field option? string
---@field variable? string
---@field branch? string

---@class lesh.Theme
lesh.theme = {}

---Sets a slot's style, or several with a table.
---@param slot lesh.RoleName
---@param style lesh.StyleSpec|lesh.RoleStyle
---@overload fun(styles: table<lesh.RoleName, lesh.StyleSpec|lesh.RoleStyle>)
function lesh.theme.set(slot, style) end

---Sets the glyph drawn for each kind of candidate; with no argument, reads them.
---@param kinds "letters"|"nerd"|lesh.Kinds
---@overload fun(): lesh.Kinds
function lesh.theme.kinds(kinds) end

---Colour arithmetic on `"#rrggbb"` strings, in OKLab.
---@class lesh.Color
lesh.color = {}

---@param color string
---@param amount number 0 to 1.
---@return string
function lesh.color.darken(color, amount) end

---@param color string
---@param amount number 0 to 1.
---@return string
function lesh.color.lighten(color, amount) end

---Lightens a dark colour and darkens a light one.
---@param color string
---@param amount number -1 to 1; below 0 does the opposite.
---@return string
function lesh.color.elevate(color, amount) end

---@param color string
---@param amount number 0 to 1.
---@return string
function lesh.color.saturate(color, amount) end

---@param color string
---@param amount number 0 to 1.
---@return string
function lesh.color.desaturate(color, amount) end

---@param a string
---@param b string
---@param amount number How far from `a` to `b`, 0 to 1.
---@return string
function lesh.color.mix(a, b, amount) end

---`fg` at opacity `alpha` over `bg`.
---@param fg string
---@param bg string
---@param alpha number 0 to 1.
---@return string
function lesh.color.alpha_over(fg, bg, alpha) end

---@class lesh.ResolvedStyle
---@field fg? string|integer `"#rrggbb"`, or a palette number when only the slot is known.
---@field bg? string|integer
---@field attrs integer

---A role as the theme resolves it now.
---@param role lesh.RoleName
---@return lesh.ResolvedStyle?
function lesh.color.get(role) end

---@alias lesh.Border "none"|"single"|"rounded"|"double"|"heavy"|string[]

---@class lesh.Scrollbar
---@field track? string
---@field thumb? string

---The frame of a floating panel. `false` drops a key.
---@class lesh.ChromeSettings
---@field border? lesh.Border|false A style, or eight glyphs.
---@field padding? integer|integer[]|false Cells: one number, or top, right, bottom, left.
---@field shadow? boolean
---@field marker? string|false The glyph before the selected row.
---@field scrollbar? lesh.Scrollbar|false
---@field title_align? "left"|"center"|"right"|false
---@field footer_align? "left"|"center"|"right"|false

---@class lesh.Chrome
---@field border lesh.Border
---@field padding integer[]
---@field shadow boolean
---@field marker string
---@field scrollbar lesh.Scrollbar
---@field title_align "left"|"center"|"right"
---@field footer_align "left"|"center"|"right"

---The frame every floating panel wears. Call it with a table to change it, with
---nothing to read it.
---@class lesh.Ui
---@overload fun(chrome: lesh.ChromeSettings)
---@overload fun(): lesh.Chrome
lesh.ui = {}

---Puts the shipped frame back.
function lesh.ui.reset() end

---Colours and attributes. `S(S.cyan, S.bold)` combines them; a later colour wins.
---@class lesh.Styles
--@each {black,red,green,yellow,blue,magenta,cyan,white,bright_black,bright_red,bright_green,bright_yellow,bright_blue,bright_magenta,bright_cyan,bright_white,bold,dim,italic,underline,undercurl,strikethrough,reverse,none} ---@field $f lesh.Style
---@overload fun(style: lesh.StyleSpec, ...: lesh.StyleSpec): lesh.Style
lesh.styles = {}

---Palette entry `n` as a foreground.
---@param n integer 0 to 255.
---@return lesh.Style
function lesh.styles.fg(n) end

---A 24-bit foreground, `0xRRGGBB`.
---@param rgb integer
---@return lesh.Style
function lesh.styles.hex(rgb) end

---The colour of `style` as a background.
---@param style lesh.StyleSpec
---@return lesh.Style
function lesh.styles.bg(style) end

--- The prompt ----------------------------------------------------------------------

---@class lesh.SegmentOpts
---@field type? string The module's type slot, as in `{path::short}`.
---@field prefix? string Drawn before it when it shows.
---@field postfix? string Drawn after it when it shows.
---@field failed? lesh.StyleSpec Its style after a command that failed.

---@alias lesh.PromptModule fun(style?: lesh.StyleSpec, opts?: lesh.SegmentOpts): lesh.PromptSegment

---@class lesh.PromptContext
---@field status integer `$?`.
---@field arg string The module's type slot.

---Builds a prompt from segments and strings: `P(P.path(), " ", P.char(), " ")`.
---@class lesh.PromptApi
---@field MAIN integer The primary prompt's number.
---@field CONTINUATION integer The continuation prompt's number.
---@field space string One blank.
--@each modules ---@field $f lesh.PromptModule
---@field [string] lesh.PromptModule
---@overload fun(...: lesh.PromptSegment|string): lesh.PromptValue
lesh.prompt = {}

---Sets the prompt and the continuation prompt. A string is a template.
---@param main lesh.PromptValue|string|nil nil leaves it as it is.
---@param continuation? lesh.PromptValue|string
---@return true? ok
---@return string? err
function lesh.prompt.set(main, continuation) end

---A theme lesh ships, or `NAME` of a file `prompts/NAME.lua` beside init.lua.
---@alias lesh.PromptTheme
--@each themes ---| $q
---| string

---Sets the prompt to a theme. Your file wins over a shipped theme of its name.
---@param name lesh.PromptTheme
---@return true? ok
---@return string? err
function lesh.prompt.preset(name) end

---Registers a prompt module written in Lua. nil or `""` hides it. It must not wait.
---@param name string snake_case.
---@param render fun(ctx: lesh.PromptContext): string?
---@return lesh.PromptModule
function lesh.prompt.module(name, render) end

---Plain text; the same as the string itself.
---@param text string
---@return string
function lesh.prompt.text(text) end

---Text with a style.
---@param text string
---@param style? lesh.StyleSpec
---@param opts? { failed?: lesh.StyleSpec } `failed`: its style after a command that failed.
---@return lesh.PromptSegment
function lesh.prompt.literal(text, style, opts) end

---The prompt character.
---@param normal? string `»` by default.
---@param root? string For uid 0, `#` by default.
---@param style? lesh.StyleSpec
---@param opts? { failed?: lesh.StyleSpec }
---@return lesh.PromptSegment
function lesh.prompt.char(normal, root, style, opts) end

---A variable's value.
---@param name string
---@param style? lesh.StyleSpec
---@param opts? lesh.SegmentOpts
---@return lesh.PromptSegment
function lesh.prompt.env(name, style, opts) end

---What follows it stands at the right edge of the line you type on. Once, outside groups.
---@param opts? { type?: "transient" } `transient`: gone from the line once it is accepted.
---@return lesh.PromptSegment
function lesh.prompt.right(opts) end

---Segments shown only when a module among them renders.
---@param ... lesh.PromptSegment|string
---@return lesh.PromptSegment
function lesh.prompt.group(...) end

--- Programs, timers and tasks --------------------------------------------------------

---@class lesh.RunOpts
---@field cwd? string
---@field env? table<string, string|number|false> `false` removes a variable.
---@field clear_env? boolean Start from an empty environment.
---@field stdin? string `/dev/null` without it.
---@field stdout? boolean `false` discards it.
---@field stderr? boolean `false` discards it.
---@field timeout? number Seconds, then SIGTERM.
---@field max_bytes? integer Bytes kept per stream; 16 MiB by default.
---@field tty? boolean Give the program the terminal.

---@class lesh.RunResult
---@field code integer The exit status; -1 when a signal ended it.
---@field signal? string `"SIGTERM"` when a signal ended it.
---@field stdout string
---@field stderr string
---@field timed_out boolean
---@field truncated boolean A stream passed `max_bytes`.
---@field ok boolean `code == 0` and not `timed_out`.

---Runs a program and waits. In a key binding only the binding waits.
---@param argv string[] A list, never a shell string.
---@param opts? lesh.RunOpts
---@return lesh.RunResult? result nil when the program could not start.
---@return string? err
function lesh.run(argv, opts) end

---@class lesh.JobOpts
---@field cwd? string
---@field env? table<string, string|number|false> `false` removes a variable.
---@field clear_env? boolean Start from an empty environment.
---@field stdin? string|true `true` keeps it open for `job:write`.
---@field stdout? boolean|fun(chunk: string) A function gets the output as it arrives.
---@field stderr? boolean|fun(chunk: string)
---@field timeout? number Seconds, then SIGTERM.
---@field max_bytes? integer Bytes kept per stream; 16 MiB by default.
---@field lines? boolean Call `stdout` and `stderr` with whole lines.
---@field on_exit? fun(result: lesh.RunResult)
---@field detach? boolean Outlive the code that started it.

---Starts a program and answers a handle at once.
---@param argv string[] A list, never a shell string.
---@param opts? lesh.JobOpts
---@return lesh.Job? job
---@return string? err
function lesh.job(argv, opts) end

---@class lesh.TimerEvent
---@field missed integer Ticks skipped since the last call.

---Calls `fn` every `ms` milliseconds until the handle is closed.
---@param ms number At least 1.
---@param fn fun(ev: lesh.TimerEvent)
---@return lesh.Handle? handle
---@return string? err
function lesh.timer(ms, fn) end

---Yields the task for `ms` milliseconds. Only inside a task.
---@param ms number
function lesh.sleep(ms) end

---Runs `fn` as a task, which may wait with `lesh.run`, `lesh.sleep` and `job:wait`.
---@param fn fun()
function lesh.async(fn) end

--- Reactors --------------------------------------------------------------------------

---@class lesh.ReactorSpec
---@field name string snake_case.
---@field events ("buffer_changed"|"cursor_moved"|"selection_changed")[]
---@field run fun(req: lesh.Request)
---@field priority? integer Higher paints above; 0 by default.

---Runs a function when the line changes, to highlight or annotate it.
---@param spec lesh.ReactorSpec
---@return lesh.ReactorHandle? handle
---@return string? err
function lesh.reactor(spec) end

---The line as a reactor sees it. Valid only while `run` runs.
---@class lesh.Request
local Request = {}

---The line's length in bytes.
---@return integer
function Request:len() end

---The cursor's position.
---@return integer
function Request:cursor() end

---The whole line.
---@return string
function Request:text() end

---Bytes `i` to `j`.
---@param i integer
---@param j? integer The end of the line by default.
---@return string
function Request:sub(i, j) end

---The selection's first and last byte, or nil.
---@return integer? i
---@return integer? j
function Request:selection() end

---The snapshot's number; it rises with every edit.
---@return number
function Request:generation() end

---@return "buffer_changed"|"cursor_moved"|"selection_changed"|"timer"
function Request:event() end

---The clock the request was taken at, in 10 ms ticks.
---@return number
function Request:tick() end

---Runs the reactor again on this line after `ms` milliseconds.
---@param ms number
function Request:again(ms) end

---Whether a newer request replaced this one. Call it inside long loops.
---@return boolean
function Request:superseded() end

---What the shell would run for `name`.
---@param name string
---@return "external"|"builtin"|"function"|"alias"|nil
function Request:command_kind(name) end

---Highlights bytes `i` to `j`. A string is a theme slot.
---@param i integer
---@param j integer
---@param style? lesh.Style|lesh.RoleName
function Request:span(i, j, style) end

---Shows `text` before byte `i`, outside the line.
---@param i integer
---@param text string
---@param style? lesh.Style|lesh.RoleName
function Request:virtual_text(i, text, style) end

---Shows `text` in a box at byte `i`.
---@param i integer
---@param text string
---@param style? lesh.Style|lesh.RoleName
function Request:overlay(i, text, style) end

--- The terminal ----------------------------------------------------------------------

---@class lesh.TerminalSettings
---@field marks? boolean Prompt and command marks, OSC 133.
---@field cwd? boolean The working directory, OSC 7.
---@field title? boolean The window title.
---@field cursor? boolean A bar for inserting, a block in vi command mode.
---@field steady? boolean With `cursor`: no blinking.
---@field status? boolean Rex's program status.
---@field resume? boolean Program resume, OSC 7577.
---@field progress? boolean A busy bar while a command runs.
---@field notify? number|boolean Notify after a command that ran this many seconds; `true` is 10.
---@field protocols? boolean The capability probe and what depends on it.

---Terminal integration. Call it with a table to set several.
---@class lesh.Terminal: lesh.TerminalSettings
---@overload fun(settings: lesh.TerminalSettings)

---@type lesh.Terminal
lesh.terminal = nil

---@alias lesh.Capability "yes"|"no"|"unknown"

---What the terminal said it can do. Read-only.
---@class lesh.TermCaps
---@field host "rex"|"ghostty"|"kitty"|"iterm"|"wezterm"|"other"|"unknown"
---@field answered boolean Every `"unknown"` below is final.
---@field version string `""` when the terminal did not say.
---@field color_scheme "dark"|"light"|"unknown"
---@field truecolor boolean
---@field kitty_keyboard lesh.Capability
---@field synchronized_output lesh.Capability
---@field grapheme_clusters lesh.Capability
---@field color_scheme_reports lesh.Capability
---@field focus_reporting lesh.Capability
---@field sgr_mouse lesh.Capability
---@field clipboard lesh.Capability

---@class lesh.Term
---@field caps lesh.TermCaps
lesh.term = {}

---Writes `ESC ] n ; text ESC \` with the next frame.
---@param n integer
---@param text string No control characters.
---@return boolean written
function lesh.term.osc(n, text) end

---Puts `text` on the system clipboard, OSC 52.
---@param text string
---@return boolean written
---@return "no terminal"|"too large"|"not supported"|"turned off"|nil reason
function lesh.term.clipboard(text) end

---Shows a desktop notification.
---@param title string
---@param body? string
---@return boolean written
function lesh.term.notify(title, body) end

---Shows progress: 0 to 100, `true` for busy, `false` or nil to remove it.
---@param value number|boolean|"error"|"paused"|nil
---@param percent? number With `"error"` and `"paused"`.
---@return boolean written
function lesh.term.progress(value, percent) end

--- Sound -----------------------------------------------------------------------------

---A name (`"C4"`), a MIDI number or a frequency (`"440hz"`).
---@alias lesh.Pitch string|integer

---@alias lesh.Wave "sine"|"square"|"triangle"|"saw"|"noise"

---@class lesh.Note
---@field [1] lesh.Pitch
---@field dur? number Seconds, 0.3 by default.
---@field wave? lesh.Wave
---@field vel? number 0 to 1, 0.8 by default.

---@class lesh.HeldNote
---@field [1] lesh.Pitch
---@field wave? lesh.Wave
---@field vel? number 0 to 1, 0.8 by default.

---@class lesh.TuneOpts
---@field tempo? number Beats per minute, 120 by default.
---@field wave? lesh.Wave
---@field vel? number 0 to 1, 0.8 by default.

---Simple tones; also `require("lesh.sound")`. Calls answer `false` when there is no
---sound.
---@class lesh.Sound
lesh.sound = {}

---Plays a note: `note{ "C4", dur = 0.3 }`.
---@param pitch lesh.Pitch
---@param dur? number
---@param wave? lesh.Wave
---@param vel? number
---@return boolean played
---@overload fun(note: lesh.Note): boolean
function lesh.sound.note(pitch, dur, wave, vel) end

---Plays a frequency.
---@param hz number 1 to 22000.
---@param dur? number
---@param wave? lesh.Wave
---@param vel? number
---@return boolean played
function lesh.sound.tone(hz, dur, wave, vel) end

---Plays notes in a row: `"C4 E4 G4:2 r C5"`.
---@param notes string
---@param opts? lesh.TuneOpts
---@return boolean played
function lesh.sound.tune(notes, opts) end

---Starts a note that sounds until `note_off`.
---@param pitch lesh.Pitch
---@param wave? lesh.Wave
---@param vel? number
---@return integer|false handle
---@overload fun(note: lesh.HeldNote): integer|false
function lesh.sound.note_on(pitch, wave, vel) end

---Releases a held note.
---@param handle integer
---@return boolean
function lesh.sound.note_off(handle) end

---Stops one note or file, or everything.
---@param handle? integer
---@return boolean
function lesh.sound.stop(handle) end

---Plays a .wav, .flac, .mp3, .mid or .abc file.
---@param path string
---@return integer|false|nil handle
---@return string? err Set when the file cannot be played.
function lesh.sound.play(path) end

---Names the SoundFont songs play through; with no argument, answers its path.
---@param path string
---@return boolean
---@overload fun(): string?
function lesh.sound.soundfont(path) end

---Sets the master volume, 0 to 1; with no argument, answers it.
---@param level number
---@return boolean
---@overload fun(): number
function lesh.sound.volume(level) end

---Whether there is sound.
---@return boolean
function lesh.sound.available() end

--- lesh.api --------------------------------------------------------------------------

---@alias lesh.api.Status "inval"|"toosmall"|"superseded"|"recursion"|"refused"|"notfound"|"error"

---The C functions under `lesh.*`, for plugin authors. Prefer `lesh.*` where it has
---what you need. Indices are 0-based.
---@class lesh.Api
lesh.api = {}

---@param name string
---@return boolean?
---@return lesh.api.Status? err
function lesh.api.option_get(name) end

---@param options table<string, boolean>
---@param file? string
---@param line? integer
---@return integer failed
---@return table<string, lesh.api.Status>? failures
function lesh.api.option_set(options, file, line) end

---@param index integer In `set -o` order.
---@return string?
---@return lesh.api.Status? err
function lesh.api.option_name(index) end

---@param name string
---@return string?
---@return lesh.api.Status? err
function lesh.api.var_get(name) end

---@param values table<string, lesh.VariableValue>
---@param file? string
---@param line? integer
---@return integer failed
---@return table<string, lesh.api.Status>? failures
function lesh.api.var_set(values, file, line) end

---@param name string
---@return string?
---@return lesh.api.Status? err
function lesh.api.env_get(name) end

---@param values table<string, lesh.VariableValue>
---@param file? string
---@param line? integer
---@return integer failed
---@return table<string, lesh.api.Status>? failures
function lesh.api.env_set(values, file, line) end

---@param name string
---@return string?
---@return lesh.api.Status? err
function lesh.api.alias_get(name) end

---@param aliases table<string, string|false>
---@param file? string
---@param line? integer
---@return integer failed
---@return table<string, lesh.api.Status>? failures
function lesh.api.alias_set(aliases, file, line) end

---Writes `lesh: text` to stderr.
---@param text string
function lesh.api.report(text) end

---Runs a program, as `lesh.run` does after its checks.
---@param argv string[]
---@param opts? lesh.RunOpts
---@return lesh.RunResult? result
---@return string? err
function lesh.api.run(argv, opts) end

---@param argv string[]
---@param opts? lesh.JobOpts
---@param file? string
---@param line? integer
---@return lesh.Job? job
---@return string? err
function lesh.api.job(argv, opts, file, line) end

---@param ms number
---@param fn fun(ev: lesh.TimerEvent)
---@param file? string
---@param line? integer
---@return integer? id
---@return string? err
function lesh.api.timer_start(ms, fn, file, line) end

---@param id integer
---@return true?
---@return lesh.api.Status? err
function lesh.api.timer_stop(id) end

---`lesh.sleep` itself.
---@param ms number
function lesh.api.sleep(ms) end

---`lesh.async` itself.
---@param fn fun()
function lesh.api.async(fn) end

---`lesh.now` itself.
---@return number ms
function lesh.api.now() end

---`lesh.jit` itself.
---@generic F: function
---@param fn F
---@return F
function lesh.api.jit(fn) end

---@param name string
---@return lesh.Key?
---@return lesh.api.Status? err
function lesh.api.key_lookup(name) end

---@param index integer
---@return string?
---@return lesh.api.Status? err
function lesh.api.key_name(index) end

---@param name string
---@return lesh.Action?
---@return lesh.api.Status? err
function lesh.api.action_id(name) end

---@param index integer
---@return string?
---@return lesh.api.Status? err
function lesh.api.action_name(index) end

---Where Lua registered an action; nothing for any other.
---@param name string
---@return string? file
---@return integer? line
function lesh.api.action_origin(name) end

---@param name string
---@param run fun(buf: lesh.Buffer, inv: lesh.Invocation)
---@param file? string
---@param line? integer
---@param label? string
---@return lesh.Action?
---@return lesh.api.Status? err
function lesh.api.action_register(name, run, file, line, label) end

---During a reload: the name a function bound at this line had before.
---@param file string
---@param line integer
---@param label? string
---@return string?
function lesh.api.action_reuse(file, line, label) end

---@param name string
---@return lesh.Keymap?
---@return lesh.api.Status? err
function lesh.api.keymap_id(name) end

---@param index integer
---@return string?
---@return lesh.api.Status? err
function lesh.api.keymap_name(index) end

---@param name string
---@param copy_of? lesh.Keymap|0
---@return lesh.Keymap?
---@return lesh.api.Status? err
function lesh.api.keymap_create(name, copy_of) end

---Binds a flat list of `keymap, action, n, key1, ..., keyn`; action 0 unbinds.
---@param entries (integer|lesh.Keymap|lesh.Action|lesh.Key)[]
---@param file? string
---@param line? integer
---@return integer? failed
---@return table<integer, lesh.api.Status>|lesh.api.Status|nil failures
function lesh.api.keymap_bind(entries, file, line) end

---@param keymap lesh.Keymap
---@return lesh.Binding[]?
---@return lesh.api.Status? err
function lesh.api.keymap_list(keymap) end

---@return "kitty"|"legacy"|"unknown"
function lesh.api.keyboard_protocol() end

---A warning printed only if the terminal turns out to have the legacy keyboard protocol.
---@param text string
function lesh.api.keyboard_defer(text) end

---@param name string
---@return integer?
---@return lesh.api.Status? err
function lesh.api.hook_event_id(name) end

---@param index integer
---@return string?
---@return lesh.api.Status? err
function lesh.api.hook_event_name(index) end

---@param event integer
---@param fn function
---@param file? string
---@param line? integer
---@return integer? id
---@return lesh.api.Status? err
function lesh.api.hook_add(event, fn, file, line) end

---@param id integer
---@return true?
---@return lesh.api.Status? err
function lesh.api.hook_remove(id) end

---What `lesh.hooks.list` answers.
---@return lesh.HookInfo[]
function lesh.api.hook_list() end

---@param name string
---@param run fun(argv: string[], opts: lesh.BuiltinOpts?): integer|boolean|nil
---@param file? string
---@param line? integer
---@param spec? lesh.CommandSpec
---@param usage? string
---@param flags? integer 1 leaves `--help` to `run`.
---@return integer? generation
---@return lesh.api.Status? err
function lesh.api.builtin_register(name, run, file, line, spec, usage, flags) end

---The spec of a command a `lesh.lazy` line declared.
---@param name string
---@param spec lesh.CommandSpec
---@param usage? string
---@param flags? integer
---@param file? string
---@param line? integer
function lesh.api.builtin_spec(name, spec, usage, flags, file, line) end

---@param name string
---@param mask integer 1 `buffer_changed`, 2 `cursor_moved`, 4 `selection_changed`.
---@param run fun(req: lesh.Request)
---@param file? string
---@param line? integer
---@param style_parts? function
---@param priority? integer
---@return integer? generation
---@return string? err
function lesh.api.reactor_register(name, mask, run, file, line, style_parts, priority) end

---@param name string
---@param generation integer
---@return true?
---@return lesh.api.Status? err
function lesh.api.reactor_wake(name, generation) end

---@param name string
---@param provider lesh.CompleteFunction|lesh.ProviderSpec
---@param file? string
---@param line? integer
---@return integer? generation
---@return lesh.api.Status? err
function lesh.api.complete_provider(name, provider, file, line) end

---Ends what a handle names. `kind`: 1 hook, 2 timer, 3 builtin, 4 reactor, 5 provider.
---@param kind 1|2|3|4|5
---@param key integer|string
---@param generation? integer
---@return true?
---@return lesh.api.Status? err
function lesh.api.handle_close(kind, key, generation) end

---@param kind 1|2|3|4|5
---@param key integer|string
---@param generation? integer
---@return boolean
function lesh.api.handle_alive(kind, key, generation) end

---Whether a config is loading.
---@return boolean
function lesh.api.config_time() end

---What `lesh.lazy` calls after its checks; answers a refused command's name.
---@param module string
---@param keys (integer|lesh.Keymap|lesh.Key)[]
---@param commands string[]
---@param events integer[]
---@param file? string
---@param line? integer
---@param opts? table
---@return string? refused
function lesh.api.lazy_register(module, keys, commands, events, file, line, opts) end

---@param list table[]
---@param file? string
---@param line? integer
---@return string? refused
function lesh.api.plugins_register(list, file, line) end

---`t[k]` is about to be `v`. A reload or a plugin's load that fails puts it back.
---@param t table
---@param k any
---@param v any
function lesh.api.remember(t, k, v) end

---@param name string
---@param render fun(ctx: lesh.PromptContext): string?
---@param file? string
---@param line? integer
---@return true?
---@return lesh.api.Status? err
function lesh.api.prompt_module_register(name, render, file, line) end

---@param index integer
---@return string?
---@return lesh.api.Status? err
function lesh.api.prompt_module_name(index) end

---@param index integer
---@return string?
---@return lesh.api.Status? err
function lesh.api.complete_source_name(index) end

---What `lesh.prompt.set` calls with its own records.
---@param stack table|false
---@param names string[]
---@param wide_fg integer[]
---@param wide_bg integer[]
---@param wide_attrs integer[]
---@param main lesh.PromptValue|string|nil
---@param continuation lesh.PromptValue|string|nil
---@param top integer
---@param char_bytes integer
---@return integer|false|nil surface
---@return string? err
function lesh.api.prompt_set(stack, names, wide_fg, wide_bg, wide_attrs, main, continuation, top, char_bytes) end

---What `lesh.prompt.preset` calls.
---@param name string
---@param set function
---@return true? ok
---@return string? err
function lesh.api.prompt_preset(name, set) end

---@param spec string
---@return integer? fg
---@return integer|lesh.api.Status|nil bg
---@return integer? attrs
function lesh.api.style_parse(spec) end

---The first slot whose style the theme refuses, or nil.
---@param styles table<string, string>
---@return string?
function lesh.api.style_check(styles) end

---The first role refused, the byte offset and why.
---@param styles table<string, string>
---@return string? role
---@return integer? at
---@return "syntax"|"cycle"|nil why
function lesh.api.theme_spec_check(styles) end

---@param kinds lesh.Kinds
---@return string? bad
---@return string? why
function lesh.api.theme_kinds(kinds) end

---@return lesh.Kinds
function lesh.api.theme_kinds_get() end

---@param op "darken"|"lighten"|"elevate"|"saturate"|"desaturate"|"mix"|"alpha"
---@param a string
---@param b string|number The amount, or the second colour for `mix` and `alpha`.
---@param amount? number
---@return string?
---@return integer? bad The argument at fault.
function lesh.api.color_op(op, a, b, amount) end

---@param role string
---@return lesh.ResolvedStyle?
function lesh.api.color_get(role) end

---@param text string
---@return integer? at
---@return string? why
function lesh.api.chrome_check(text) end

---@param ui_text? string
---@param own_text? string
---@param component? integer 0 every panel, 1 popup, 2 history, 3 directories.
---@return lesh.Chrome
function lesh.api.chrome_get(ui_text, own_text, component) end

---@param settings table<string, string|boolean>
---@return string? bad
---@return string? why
function lesh.api.complete_set(settings) end

---@param name string
---@return string|boolean|nil
---@return "name"? err
function lesh.api.complete_get(name) end

---@param settings lesh.TerminalSettings
---@return string? bad
---@return string? why
function lesh.api.terminal_set(settings) end

---@param name string
---@return number|boolean|nil
---@return "name"? err
function lesh.api.terminal_get(name) end

---@param panel string
---@param entries table[]
---@return integer? bad
---@return string? why
function lesh.api.panel_set(panel, entries) end

---@param panel string
---@param action string
---@param option string
---@return string?
---@return "panel"|"action"|"name"|nil err
function lesh.api.panel_get(panel, action, option) end

---@param chars string
---@return string? why
function lesh.api.wordchars_set(chars) end

---@return string
function lesh.api.wordchars_get() end

---@param as_text? boolean
---@return string?
function lesh.api.banner(as_text) end

--- os and io, as lesh ships them -------------------------------------------------------

---@class lesh.Date
---@field year integer
---@field month integer
---@field day integer
---@field hour? integer
---@field min? integer
---@field sec? integer
---@field wday? integer
---@field yday? integer
---@field isdst? boolean

---@class oslib
os = {}

---Processor time used, in seconds.
---@return number
function os.clock() end

---The date as `format` writes it: `!` for UTC, `*t` for a table.
---@param format? string
---@param time? number
---@return string
---@overload fun(format: "*t"|"!*t", time?: number): lesh.Date
function os.date(format, time) end

---@param later number
---@param earlier? number
---@return number
function os.difftime(later, earlier) end

---What `lesh.env[name]` answers: an exported variable of the shell, as it is
---now, or nil.
---@param name string
---@return string?
function os.getenv(name) end

---Removes a file; not a directory.
---@param path string
---@return true? ok
---@return string? err
---@return integer? errno
function os.remove(path) end

---@param from string
---@param to string
---@return true? ok
---@return string? err
---@return integer? errno
function os.rename(from, to) end

---@param date? lesh.Date
---@return integer?
---@overload fun(): integer
function os.time(date) end

---Raises. Use `lesh.run{...}`.
---@deprecated
---@param ... any
function os.execute(...) end

---Raises. Use `lesh.cmd("exit")`.
---@deprecated
---@param ... any
function os.exit(...) end

---`"l"` a line, `"L"` a line with its newline, `"a"` the rest, or a byte count.
---@alias lesh.ReadFormat "l"|"L"|"a"|"*l"|"*L"|"*a"|integer

---@class lesh.File
local File = {}

---@param ... lesh.ReadFormat A line by default.
---@return string? ...
function File:read(...) end

---@param ... string|number
---@return lesh.File? file
---@return string? err
function File:write(...) end

---@return fun(): string?
function File:lines() end

---@return true? ok
---@return string? err
function File:flush() end

---@return true? ok
---@return string? err
function File:close() end

---`"n"` is a number.
---@alias lesh.StdinFormat lesh.ReadFormat|"n"|"*n"

---@class lesh.Stdin: lesh.File
---@field read fun(self: lesh.Stdin, ...: lesh.StdinFormat): any ...

---@class iolib
io = {}

---@type lesh.File
io.stdout = nil

---@type lesh.File
io.stderr = nil

---The standard input of the `lesh.builtin` that is running. Raises when used
---anywhere else: there stdin is the terminal the line editor owns.
---@type lesh.Stdin
io.stdin = nil

---@param path string
---@param mode? string
---@return lesh.File? file
---@return string? err
---@return integer? errno
function io.open(path, mode) end

---The lines of a file, or with no path, of the running `lesh.builtin`'s
---standard input.
---@param path? string
---@return fun(): string?
function io.lines(path) end

---@param ... string|number
---@return lesh.File? file
---@return string? err
function io.write(...) end

---@return true? ok
---@return string? err
function io.flush() end

---@param file? lesh.File
---@return true? ok
---@return string? err
function io.close(file) end

---@param value any
---@return "file"|"closed file"|nil
function io.type(value) end

---Raises. Use `lesh.run{...}`.
---@deprecated
---@param ... any
function io.popen(...) end

---Reads the standard input of the `lesh.builtin` that is running. Raises
---anywhere else: there stdin is the terminal the line editor owns.
---@param ... lesh.StdinFormat A line by default.
---@return any ...
function io.read(...) end
