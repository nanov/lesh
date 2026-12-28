# ADR-0011: One thread, cooperative fibers

**Status:** Accepted
**Date:** 2026-08-28

Supersedes [ADR-0009](0009-two-owner-threads.md). Written when step 3 of #145
landed (#203), against the design recorded on #145 — the grilling record, the
architecture review, the tick statement and the later notes — and implemented by
#198, #199, #200, #201 and #202. Amended by #206 (the yield's price), #208
(phase 2a: execution as a fiber), #209 (phase 2b: `read` awaits its
descriptor), #242 (an input wait ends at an abandoning Ctrl-C) and #217 (the
timed wait takes descriptors), #455 (readers of the line share its parse),
#462 (the last frame of an accepted line waits for the highlighter alone) and
#474 and #477 (a file that may not answer is a child's to ask).
The library evidence is the research note,
[2026-08-26 stackful fibers: Tarantool and minicoro](../superpowers/research/2026-08-26-stackful-fibers-tarantool-minicoro.md).

## Context

ADR-0009 gave the process two owner threads because *worker threads read shell
state*: the highlighter needed the alias, function and builtin tables while the
loop could be mutating them. #151 made the shell-state reactor the one reader and
that premise expired. What was left was a pile of machinery whose entire job was
to make two threads look like one: a condition variable, three latest-wins slots,
a reply pool, a `shell` topic, a `worker` topic, a four-thread helper pool with
per-worker arenas and a completion pipe, a park-before-fork handshake (#91), and
a signal mask on every spawned thread so Ctrl-C would land where it was wanted.

The mechanisms were correct and each was cheap. Together they were the price of
concurrency nothing needed: a shell's editing-time computes are microseconds,
already latest-wins-cancellable, and none of them may run while a command runs.

## Decision

**One OS thread hosts a scheduler of stackful fibers. Nothing in the interactive
shell runs in parallel.** The library is minicoro, vendored, with a `PROT_NONE`
guard page added to its virtual-memory reserve; `src/fiber/` is the scheduler,
the stack allocator and the one channel type. A scheduler is **instantiable,
never global** — the cord door stays open.

**Two roles survive, and they are all ADR-0009 ever bought.** The shell owns
`shell_state`; the loop owns editor state and the terminal. They take turns
instead of taking locks, and the turn-taking is a call: `event_loop` calls
`shell_side::execute` and `shell_side::port_call` directly. `shell_executing_flag`
stays as the tripwire that says the premise still holds - renamed by #211, because
since #208 it is raised for a whole command's wall-clock and not for one write.

**The host is the loop, not a fiber.** `event_loop::run` is the tick. The UI part
never parks, and a fiber that never parks is the loop with extra ceremony.

**EXECUTION *IS* A FIBER, and that is what phase 2 bought (#208).** One fiber in a
lane of its own — `execution`, never parked by phase, because it is what the phase
is ABOUT — with an 8 MB reserve stack (16 under ASan) given per spawn, committed on
touch, spawned on the first accepted line and parked on its inbox between
commands. Its body is `for(;;){ line = inbox.recv();
done.send(shell.execute(line)); }`; the accept path sends and then KEEPS TURNING
until the answer is there, and the foreground wait at the bottom of the
interpreter is a park rather than a blocked thread. **Phase is still written at
exactly the two host places.** While `executing`, the tty and timer topics are out
of the poll set — the terminal is the child's, and a timer would dispatch an action
into an editor that is not on screen — render is suppressed, and the signal
topic's byte is drained without producing an editor event, because a SIGINT turned
into `cancel_line` there would call `execute` from inside `execute`. The signal
NUMBERS are held and replayed on the first turn after the command, which is the
delivery the self-pipe byte used to make by simply staying in the pipe.

**AND EXECUTION IS ALSO RUNNABLE INLINE, first-class, chosen per `execute` by the
host** (`loop_options::execution`, `LESH_EXECUTION=inline` at the wiring site). On
that path `shell_side::execute` runs on the host's own stack, `current()` is null
throughout, and every wait is a blocking `::waitpid` — the shell exactly as it ran
before #208. It is not a degraded mode: it is what an action's `port_call` and the
EXIT trap after `run()` has returned take anyway, and it is the recorded way out if
a fiber stack ever turns out to be the wrong place to fork from. Both modes are
covered by `UiLoop*` and `UiPty*`, because a path that is not exercised is a path
that does not work.

**The fiber-or-inline decision is ONE SCHEDULER PRIMITIVE, and nothing above it
branches.** `scheduler::block_or_park(slot, run_blocking, enlist)`:
`current() == nullptr` runs the blocking thing on the stack it is already on and
answers with its result; on a fiber it `enlist`s the caller's `await_slot` with
whoever will complete it, parks, and answers with what `complete` stored.
Completing from inside `enlist` is legal and means the fiber never parks — which is
how a caller says "this has already happened", and how `sleep 0.1 & wait` finds a
zombie whose SIGCHLD was drained turns ago. `src/fiber/` therefore never sees a pid
or a file descriptor: `await_slot` is one word of answer and the fiber to wake, and
the waiter TABLE belongs to the host, which is the only side that knows what it is
waiting for. `cooperation::wait_child` is a five-line adapter over it, and #209's
`await_readable` IS another - the same primitive, the same table of entries on the
awaiting fiber's own frame, the same "complete from inside `enlist`" for the case
that has already happened.

**THE RUN ORDER IS AN INTRUSIVE READY LIST** (#211). A fiber is linked exactly while
it is `ready` or `running`, and arrival order IS list order: `spawn` and every
parked-to-ready `wake` append at the tail, a `park` unlinks, and a yield touches
neither - which is what keeps a reactor yielding at every poll point from reshuffling
the tick. A tick walks from the head to the tail it saw on entry, so a fiber woken
during a tick still waits for the next one; `runnable(mask)` is eight comparisons
against per-group counts. What went with it was a per-tick vector, a `std::sort` by
an arrival stamp, and two scans over every fiber per tick. `tick()` with one yielding
fiber: 21 ns before, 17 after, release, arm64.

**Phase is where the session is**, written at exactly two places — `quiesce()`
(→`executing`) and `resume_after_execution()` (→`boundary`→`editing`). **Groups
are scheduler tags**, one bit each, and a group's bit is derived FROM the phase,
never set beside it. Parking a set is one store: under cooperative scheduling
suspended is every fiber's default state, so there is no handshake and no race.
That is what made #91's quiesce structural rather than negotiated.

**Emitters and observers are the two reactor kinds, and they differ in channel
policy and lifetime, not in mechanism.**

| | emitter | observer |
|---|---|---|
| input | a buffer state, per keystroke | an event: a line was accepted |
| may touch the line | yes — that is its purpose | never |
| **lifetime** | **the LINE's**: superseded on every edit, cancelled at accept | **the SESSION's**: outlives every line |
| channel | `slot<T>`, conflating — overwrite IS cancellation | ordered `queue<T,N>`, never conflated |
| examples | highlighter, autosuggester | history persistence, telemetry |

The highlighter and the autosuggester are emitters and are fibers. `observers`
is a named, reserved, empty group: naming it is what keeps `emitters` from
quietly meaning "all fibers".

**The tick, in the owner's words: reactor slices before and after the UI part.**
A turn gives every runnable emitter one slice, polls — timeout 0 while any of
them is runnable, the ordinary deadline otherwise — drains the topics, dispatches
what arrived, gives every runnable emitter another slice, and renders. A buffer
change bumps the generation and SENDS into each emitter's slot; a cursor move
cancels nothing (#90's rule, unchanged).

**`slot<T>` is the cancellation.** Every `send` supersedes every outstanding
token — not only a send that overwrites an unconsumed value, because the case
that matters is the reactor that already consumed line 1 and is computing when
line 2 arrives. The reactor notices at its next cancellation poll, and **that
poll is also its yield** (`lesh_request::cooperate`): a `$PATH` stat storm is
spread over turns that each read the terminal first. How OFTEN a reactor polls is
the reactor's own, and is a statement about the size of its unit of work — per
`$PATH` lookup, per 256 tokens, per 256 history entries (#206, in Consequences). **The paint therefore lands
one turn after the keystroke, and that is the semantics, not a regression** — a
reactor that polls has yielded, so its compute finishes in a leading slice of the
following turn, and that turn is immediate because a runnable emitter makes the
poll timeout 0.

**The runtime's seam is `runtime::cooperation`, and it is never null.** The
executor knows two sentences — "a command just finished, whoever is hosting me may
run" and "I have nothing to do until this child does something" — and says them
through an abstract class, not a template: whether a shell is
interactive is a runtime fact decided in `main()`. `shell_state` starts with a
static no-op, so there is not one null check in the runtime and no site can
forget one. `lesh -c`, a script, a unit test and a forked child all cooperate
with nobody at the cost of an indirect call to a `return`; `enter_subshell` puts
the no-op back, for every role, because nothing a child can do makes its parent's
host the right thing to talk to.

**THE SECOND VERB IS `wait_child`, AND ITS NO-OP IMPLEMENTATION *IS* `::waitpid`
(#208)** — which is why it could be introduced without moving one behaviour.
`tree_walking_executor::reap` is the runtime's ONE wait: all seven former direct
`waitpid` calls go through it, `WUNTRACED` staying exactly where the file already
had it (the two foreground waits Ctrl-Z can reach), and `run_async`'s
bookkeeping untouched. A script, `lesh -c`, a unit test and every forked child
reach the identical syscall with the identical arguments through one indirect call.
**The host reaps ONLY AWAITED PIDS, never `-1`**, so a background child stays a
zombie until `wait` asks for it exactly as before and no job-control semantics
moved in that ticket. Since #275 a foreground pipeline under job control is
awaited as `-pgid`, its own group and still never `-1`, and the job table asks
about a background child's pid when it is looked at: before a prompt, on SIGCHLD
while a line is edited, and in `jobs`, `fg`, `bg`, `wait` and `kill`. The "notices mid-command" upgrade is a later ticket built on
this seam, not a side effect of it.

**AND THE THIRD VERB IS `await_readable`, WHOSE NO-OP IMPLEMENTATION IS EMPTY
(#209)** - which is why it, too, was introduced without moving a behaviour. `read`
is the shell's one builtin that blocks for as long as a user is willing to think,
and on the thread that is also the line editor; `read_byte` now says
`await_readable(0)` before each of its one-byte reads, and the loop keeps turning
for the length of the wait. BEFORE EACH READ and not once per line: a byte is the
unit that loop works in, the second byte of a line may be minutes after the first,
and an await on a descriptor that is ready already never parks at all. THE VERB
ANSWERS NOTHING - no bytes, no error, not even readiness - so every one of `read`'s
POSIX behaviours stays on the runtime's side of the seam and the read that follows
is the read it always was.

**The host's half is an FD INTEREST, and an interest is not a topic.** A topic is a
fixed descriptor with a drain behind it; an interest is one fiber's question about
one descriptor, for the length of one wait, with nothing behind it - the waiter's
own `::read` is what takes the bytes. **THERE IS ONE WAITER TABLE FOR EVERY KIND OF
WAIT** (#211): an `awaiter` is a probe (`bool(void* self, intptr_t& answer)`), the
`void*` it reads, the descriptor the poll set needs - `-1` for a child, whose wake is
the SIGCHLD byte - and the `await_slot`; the pid, the flags, the status pointer and
the fd live in the awaiting fiber's own frame. An eight-entry inline array, because
both verbs are reached through a `noexcept` interface with no constructor to reserve
in, and the descriptors it names are appended to the poll set each turn. #208
declined `request<Req,Rep>` because it would not have removed code, and that was true
until #209 made a second copy of the same ten lines. **That is also how the tty gets back into the poll set while a command runs**:
#208 took its TOPIC out, and `await_readable(0)` puts the same descriptor back as an
interest - polled, never drained, so the byte that ended the wait is still in the
kernel for the builtin. A key that arrives while nothing awaits the tty does what it
always did: nothing. It waits in the kernel buffer for the next `read` or for the
next prompt.

**A SIGNAL DOES NOT END AN INPUT WAIT, and that is the shell lesh already was.** The
handlers carry `SA_RESTART`, so a SIGINT has never interrupted `read`'s `::read`: it
sets `g_pending`, the read is restarted, the line the user goes on to type is
assigned, and the command boundary settles `$?` at 130. Under the fiber the same
byte wakes the HOST - which drains it, defers the number past the command and goes
back to polling - while the fiber stays parked on its descriptor. Completing the
wait with an EINTR-shaped answer was the alternative and is rejected: `await_readable`
answers nothing, so the woken fiber would go straight into a `::read` that then
blocks the whole loop - strictly worse than what it replaced.

**#242 changed the behaviour and kept the verb.** zsh and bash end `read` at Ctrl-C,
abandon the line and assign nothing, and the paragraph above is the bug the owner
filed against it. `await_readable` still answers nothing. What ends the wait is
narrower than "a signal": on a drained signal the fd probe asks
`shell_knowledge::interrupt_abandons_command` (a pending SIGINT, no INT trap, an
interactive shell), and completes only on yes. In exactly that case `read_byte`
looks before its `::read` and returns without reading, so the woken fiber never
reaches a read that could block. Inline, the hub's SIGINT handler has no
`SA_RESTART`, so the `::read` itself returns EINTR and `read_byte` looks there.
With an INT trap the read goes on, as in zsh; the trap runs at the boundary after it.

**#217 GAVE THE TIMED WAIT DESCRIPTORS, AND NOT THE INPUT WAIT A TIMEOUT.** `tail -f`
on a kqueue/inotify watch needs readable-or-deadline: the watch's descriptor, its
output pipe (a reader leaving must end the follow), and a deadline only for
`--pid` or a name's periodic re-check. Two shapes were weighed. A timeout on
`await_readable` would break that verb's one promise - the read after it does not
block - since a timeout returns precisely when there is nothing to read; and the
no-op could not keep it anyway, because its `await_readable` is empty and the
blocking `::read` IS its wait. `await_deadline` promised neither: its caller goes
back to looking, not into a read, and it already ends on any drained signal. So it
became `await_deadline(ms, wake_on)`: at most two descriptors
(`kMaxWakeDescriptors`), `ms < 0` for no deadline, still no answer. The no-op is
`poll(wake_on, n, ms)`; inline mode calls the no-op; on the fiber the descriptors
ride in the same `awaiter` entry (which now holds two, and the poll array two per
entry), join the poll set for the length of the wait, and the probe asks each with
the fd interest's readiness rule. #242 holds because the timed wait already ends
on every drained signal, a superset of the abandoning Ctrl-C. The descriptor is a
`file_watch` (CONTEXT.md **Watch**), in the substrate so the prompt, the history
and the completion caches can hold one too; the history's #195 directory watch is
that class now.

**The watch topic is a list of consumers, each with its own watch (#247).** The
loop's `watch` topic held one descriptor, the history's. With the git prompt
cache (#247), the shared history log (#248) and the completion caches (#249)
queued behind it, there were two shapes to choose from. One shared, host-owned
`file_watch` that consumers add paths to would cost one kernel instance per shell
instead of one per consumer. It fails on what a drain can say: `drain()` reports
the KINDS of change and never which entry, so a shared instance cannot tell two
consumers whose change it was. It also has no way to remove one consumer's
entries, which a re-target on `cd` needs, and on Linux two consumers watching one
inode in one instance share a single watch descriptor whose mask the second add
replaces. So each consumer owns its watch, and the topic is a fixed array of
`kMaxWatches` (4) `(fd, hook, consumer)` registrations keyed by the consumer's
address. `attach_watch` with a consumer already there replaces its descriptor in
place, which is how a consumer re-targets. `detach_watch(consumer)` frees the
slot, and a full topic refuses, which is the same degradation a kernel that will
not give out an instance already forces. Nothing allocates on attach or dispatch.
The price is one kqueue or inotify instance per consumer: three per shell with
all three consumers, against Linux's default `max_user_instances` of 128, and
past that limit the consumer falls back as it would on any refusal.

**The git cache drains at the read and is not on the topic.** A `git checkout`
typed in this shell queues its event before the command exits, and the prompt
drawn after it can come before the loop's next poll. In `LESH_EXECUTION=inline`
no poll runs during a command at all. So the read has to ask the kernel itself in
any case, and a drain is one `kevent64(..., KEVENT_FLAG_IMMEDIATE)` (macOS) or one
`read` answering EAGAIN (Linux). Registering on the topic as well would wake the
loop for every `git status` an editor runs in the background and buy nothing,
because the prompt is not repainted while the user waits at it (zsh and fish do
not repaint either). If a live repaint is ever wanted, the cache's `watch_fd()`
joins the topic with a hook that re-renders. #248 can add its log-file watch to
the history store's existing `file_watch`, where the kinds tell the two apart
(`watch_content` for the log, `watch_entries` for the directory), and then needs
no new registration. #249's consumer takes a slot of its own if it wants a wake,
or drains at completion time on the same argument as git.

**There is no fiber call stack.** Fibers are long-lived and wait for messages;
they are never called. The host is the sole resumer, every yield returns to the
host, and fibers reach each other only through a `slot` and a wake. minicoro's
`prev_co` resume chain is present and unused; `scheduler::run_one_slice` asserts
that slices do not nest. Phase 2's nested cases are park-and-wake, not nested
resumes.

**Background threads stay possible, and only as independent ones.** A thread is
admitted when blocking I/O is the job itself — the history's append and fsync are
the candidate, because `O_NONBLOCK` does not apply to regular files and poll
cannot express them. Such a thread owns its inputs by copy, touches no shell or
editor state, reports through one ordered channel and an fd the loop polls
("indistinguishable from a spawned child, and cheaper"), **blocks the caught
signal set** and **never forks** — main is the only forking thread, and a mask
survives `execve`. `BS::thread_pool` (single header, MIT) is the recorded
candidate for the plain-pool branch; a Tarantool-style **cord** — a thread
carrying its own scheduler — is the other branch, wanted only if observer
*plugins* must run off-thread. Neither is built: the branch is decided by the
first customer.

**The accepted ledger line.** A long-running builtin blocks everything, and under
threads that dormancy was POLICY — the loop thread existed and was parked — while
under fibers it is PHYSICS. Behaviourally identical today, because the policy
parked everything anyway; what moves is the optionality. Accepted as-is, with the
door priced: the executor's command boundary is a yield point that already exists
(`on_command_boundary`, beside the `g_pending` poll), and turning it on makes the
shell strictly MORE live during execution than the parked-thread design ever was.
**Detection, not preemption**, is the ceiling a C++ runtime can reach — no
compiler safepoints, and an async stack switch at an arbitrary instruction is UB
— so the debug watchdog is the mechanism: a slice that runs 50 ms without
yielding logs in a shell and aborts under `lesh_tests`.

**Interactive-only, and it is measured.** A non-interactive shell constructs no
scheduler, no stack and no channel; the proof obligation carried from #134 is
per-file conformance, byte-identical across every landing of this work, and it
has held for all five steps.

## Consequences

- Deleted: `shell_actor` and its slots, the condvar, the reply pool, the `shell`
  and `worker` topics, `worker_pool` with its threads, arenas, pooled messages,
  `parked_scope` and `current_worker_arena`, the loop's `std::thread`,
  `block_caught_signals_on_this_thread`, and #91's park-depth counter. Roughly
  2,100 lines out for ~500 in.
- **A green `lesh_tests` is not a green gate.** minicoro hands ASan's stack
  bounds back only on a coroutine-to-coroutine switch, which under the
  no-call-stack rule is a switch lesh never takes — so the thread's recorded
  bounds stayed a fiber's from its first yield, `__asan_handle_no_return`
  declined before every `_exit` in a forked child, and #198's LeakSanitizer
  negative control had been passing because LSan was scanning the fiber stack as
  if it were the thread's. `run_one_slice` restores the host bounds after every
  resume and `spawn` registers every live fiber stack with
  `__lsan_register_root_region` — tracing rather than suppressing. LSan runs at
  process exit, so the leak a fiber's stack holds appears after the last
  `[ PASSED ]` line and only `ctest` turns it into a red case (#202: 1915/1915
  green, 512 KB leaked).
- A fiber's stack is not free: 512 KB reserved per fiber, 1 MB under ASan,
  committed on touch, with a guard page below. Two fibers was the v1 inventory;
  #208 makes it three, the third being the execution fiber's 8 MB reserve (16
  under ASan) through `spawn`'s per-spawn size override. Reserve is not memory —
  the pages a `run_input` actually walks are what get committed — and the size is
  what a thread gets on Linux by default, so a deeply nested script survives to
  the same depth interactively as it does in a script.
- **FORKING FROM A FIBER STACK UNDER ASan IS FINE, and that was the ticket's
  first-contact risk** (#202 flagged it, #208 measured it). Every fork lane the
  interactive shell has — a subshell, a command substitution, both stages of a
  pipeline, an `&` child, a function calling an external — is taken from the
  execution fiber's stack in `UiPtyExecution.EveryForkLaneRuns...` and in
  `UiLoopExecution`'s own forking shell, under ASan/UBSan/LSan, on the real
  binary, and there is nothing to report. The reason it works is #202's own fix:
  minicoro announces the switch INTO a coroutine, so ASan's record of the current
  stack is correct for the whole of a slice, which is exactly when a fork happens;
  `run_one_slice` restores the host bounds after the resume, and
  `__asan_handle_no_return` before the child's `_exit` therefore has the right
  bounds on both sides. No leak is reported for the execution fiber parked on its
  inbox at shutdown either: its frame owns nothing, and `spawn` registered the
  stack as an LSan root region in any case.
- **The park needs a wake, and the wake is SIGCHLD — so the host asks the kernel
  whether it still has it** (`signal_hub::catches`). `reassert`'s rule 3 leaves an
  inherited `SIG_IGN` and a user's `trap '' CHLD` alone, both legitimate, and both
  mean nothing will ever ring the self-pipe again; with SIGCHLD ignored the kernel
  reaps children itself, so even a poll woken for another reason would find
  nothing. `await_child` therefore takes the wait inline when the answer is no,
  which is one `sigaction` query per foreground command and the difference between
  a shell that runs `trap '' CHLD; sleep 1` and a shell that hangs on it.
- **`turn` is re-entrant now, and it is safe by exclusion rather than by design.**
  The accept path's turns run from inside the outer turn's event walk. Nothing is
  pushed onto `_events` while `executing` — the signal drain defers instead, and no
  other topic is polled — so the swap that would move the outer walk's storage out
  from under it never happens. Written down because the next verb to park inside a
  command inherits this and not a rule - and #209's `await_readable` is that verb,
  inheriting it unchanged, because an fd interest produces no event either.
- **A closed descriptor must not be waited on** (#209). `poll` answers POLLNVAL for
  one, which is not a readable bit, so a host that waited for readability would wait
  for ever on `read x 0<&-` - a line that used to report an error and carry on.
  the readable probe therefore treats anything that is not a definite "nothing there
  yet" as go-and-read-it: POLLIN, a hangup, an error, an invalid descriptor, or a
  poll that refuses the set outright. The caller's own `::read` is the thing with the
  right answer in every one of those.
- **The interest is asked PER WAITER rather than read off the turn's `revents`.** One
  zero-timeout `select` per outstanding wait per wake - 0.2 us on this platform, and
  only while a wait is outstanding - buys ONE probe with the two call sites
  `service_awaits` has: the turn, and the verb's own `enlist`, which has no poll set
  to read. Mapping poll slots back to table entries would have been
  the same work plus an index that goes stale the moment an entry is removed.
- A keystroke costs no more than it did: the reactors' contribution to 100
  keystrokes is **0 mallocs**, measured against a loop with no reactors at all.
- Serialization is the cost and is bounded the same way it always was: a stat
  storm delays the next highlight, never a keystroke's dispatch.
- **A yield's price is one readiness check, and the platform charges for it**
  (#206). The switch is 12 ns and the tick is 20; `turn(0)` was 6.7 µs, of which
  ~6.5 was a `poll(2)` that found nothing — XNU takes a "wait for zero
  nanoseconds" path through the scheduler for that case, and charges 8 µs for it
  whether or not there are any descriptors, where `select` with a zero `timeval`
  charges 0.2. The zero-timeout case now asks `select` (`ready_now` in
  `loop.cpp`); the blocking case keeps `poll`, where the cost is the wait.
- **A poll site strides to the size of its unit, and the walk was the one that
  did not.** A history entry is 4 ns of work and a yield is ~155, so the
  autosuggester's 5000-entry walk paid 760 µs to protect 20 — 25x its own
  no-yield time even with the turn made cheap. `history_search::run` therefore
  polls every `history_search::poll_every` (256) entries, exactly as the
  highlighter's segment sweep already polls every 256 tokens; the walk is then
  1.2x its no-yield time, ~1 µs of latency before a keystroke is looked at, and
  ~1 µs of work done past a supersede nobody noticed. **The stride is on the WALK
  and not on the yield**, because `classify_command` polls immediately before
  each command NAME it classifies — one `$PATH` walk, not one stat — and a stride
  on `lesh_request::cooperate` would have been a stride over syscalls.
- **AND THE `$PATH` WALK IS THE ONE SLICE THAT STAYS UN-YIELDED, MEASURED AND
  LEFT ALONE (#212).** The unit `classify_command` cannot interrupt is one name's
  whole walk, a `::stat` plus, on a hit, an `::access` per `$PATH` entry, and the
  numbers say leave it: over this machine's real 35-entry `$PATH`, release, a
  full miss is 18–36 µs (a name the kernel has been asked about before against
  one it has not — a typed prefix is always the second, since `g`, `gi` and `git`
  are three names), a hit mid-`$PATH` is 8 µs, and a name a table answers is
  10 ns with no walk at all. Through the real loop the worst keystroke wait
  observed was **114 µs** — and that under load average 34, with three other
  agents on the machine — against a 50 ms watchdog. An ordinary line walks one
  to four times — once per pipeline stage — and the token's memo makes a repeated
  name free within the highlight. Yielding per stat would spend ~35 yields
  (~0.22 µs each) to shorten a 35 µs slice, which is the stride rule above read
  backwards; and it would not buy the thing the ticket feared, because a yield
  BETWEEN stats cannot shorten one stat that blocks — a hung mount in `$PATH`
  freezes the loop for the length of that single syscall either way. The measurement
  is `tools/bench.cpp`, section "`$PATH` walk on the highlighting path".

## Deferred — phase 2, priced and not built

`wait_child(pid)` LANDED IN #208 and `await_readable(fd)` IN #209, with `read` as
its first customer; both are struck from this list, and `wait` was already one. What
#209 deliberately did NOT build is the rest of coost's `io_event(fd, ev).wait(ms)`:
there is one interest, readable, with no timeout and no writable case, because
building a `select` nobody has asked for is how a ten-line waiter table becomes an
event library. `tail -f` brought the timeout as its OWN verb, `await_deadline(ms)`
(#179), and not as a timeout on `await_readable`: the stat-polling follow needs a
deadline and nothing else, so the waiter table grew a due instant (bounding the
turn's poll timeout, the one clock a running command may bring) and a probe that
is over when the instant passes OR when a signal byte has been drained since it
enlisted - the no-op's `poll` EINTR, in the loop's words, and the opposite of
`await_readable`'s rule for a reason: the caller goes back to stat'ing files, not
into a blocking `::read`. Readable-or-deadline LANDED IN #217 as descriptors on
that verb (see Decision), which is also the first, bounded step of the
`select`-shaped composite waiter: two descriptors and a deadline, answering
nothing. What is left of the line is:
**`vared`'s nested read as a plain nested await**, which is
what retires its slot-refusal plumbing; `request<Req,Rep>` for the port, WHICH #208
DECLINED TO BUILD because it would not have removed code (the waiter table is
pointers into the awaiting fibers' own frames, ten lines, and a request/reply type
over it would have been more machinery for the same shape); **`queue<T,N>` with
`close()`** — a receiver
parked on a channel whose producer is destroyed must wake with "closed", not
sleep for ever (coost `chan::close`) — as the observers group's first customer;
prompt modules as fibers (`git_head` is I/O, so cord material); Lua plugins,
whose capability surface supplies the I/O verbs because stock LuaJIT has none;
reactors running during execution (do not flip the bit); the `select`-shaped
composite waiter, which arrives with phase 2's second customer.

**Rejected from coost, with the reasons**: shared copy-out stacks — a pointer
into a suspended stack is exactly the mid-parse reactor case, and copying is
worse than owning; and libc syscall hooking — process-global state in a forking,
exec'ing, job-controlling shell.

**The line has one parse, and its readers share it** (#455). ADR-0008 gives a
reactor a snapshot of the buffer and ADR-0009 made whoever wanted the line's
grammar work it out from that copy, because the reader could be on another
thread. On one thread the copy buys nothing for the readers inside `lesh::ui`:
`line_context` parses the line once per edit, for whoever asks first, and the
highlighter and completion walk that tree. A native reader with no reactor of its
own subscribes and is called from one that exists only while there is a
subscriber.
What is left to guard against is a fiber that yields in the middle of the tree
and is resumed after the line moved on. It keeps a handle, asks for the tree
again after each yield and is told "stale"; and a text an action is still staging
is parsed beside the line's, in a second arena, never over it. The token ABI
keeps its snapshot: a reactor written against it still sees text and nothing
else.

**The last frame of an accepted line has its highlighting** (#462). Enter used
to abandon whatever was computing, and to draw nothing: keys read together with
their Enter left a prompt with no text behind it. Now a frame that is behind the
line is drawn before the command starts, and if the highlighter has not answered
the final text it gets one slice with no yield in it. No other reactor is waited
for. What one had said about an earlier text is dropped from that frame.
That slice may not wait for a filesystem that can hang. The shell's tables, the
cached listings and files on the system's own disk answer. For a command
anywhere else (a network mount, FUSE, an automounter, another disk under
`/Volumes`) it takes the answer given while the line was typed, and with none it
leaves the word plain. Not known is not `command.unknown`, which is red.

**A file that may not answer is a child's to ask** (#474, #477). A `stat` on a server
that is gone does not return, and one thread cannot be interrupted out of it. So
whatever the prompt looks up between two keys goes through `ui::slow_paths`. It
walks the path a component at a time against the kernel's mount table and stops
before a mount that can hang (the list above). What it lets through is asked on
the thread, as before. The rest:

- A command's name stays plain, and a child is asked, with two seconds to answer.
  The highlighter runs again when it has. The answers stand until the next command.
- An automatic popup reads no network directory (#453).
- At a Tab the child lists the directory and hands over its names and then their
  kinds, and the thread opens nothing. The completion waits as it does for git
  (#475), with the keys and Ctrl-C at work. A server that goes after the names
  leaves a list without all its kinds; one that goes before leaves none. A list
  is good for two seconds, and until the next command at most.
- A file's contents (a repository's refs, a fish file) the thread still reads
  itself. A child has read the same file or directory first, and on a network its
  answer is good only for the completion it was asked for.
- An external disk sleeps but does not go away, so for thirty seconds after an
  answer the thread reads it itself.
- The prompt's `git` module sends git there, within the time it has.
- A mount that did not answer is left alone for thirty seconds, except by a key
  that names a path on it.

The mount table is read again at every command, and by a look a second or more
after the last reading.

**A home directory on a server** (#477). The history and the visited directories
stay in memory until a child has read their directory, and are written in the
call that takes its answer. While the server is gone they wait; a shell that ends
asks once more, unless the server failed to answer within the last thirty seconds,
and then gives up what it could not write.
fish's files, the spec cache and git's configuration are asked about in the same
way, but only where their path is spelled under a mount that can hang, or under a
home that `statfs` found to be remote. So a user of local disks makes no system
call for it. A prompt whose directory is on a network shows `$PWD` as it is
instead of comparing it with `.` each time.

What still blocks: startup, commands (`cd`, `z`, the `cd` that leaves such a
directory), and a server that goes in the moment between a child's answer and the
read or write that it allowed.

**The prompt asks git behind its own frame** (#515). Uncommitted changes and the
distance to the upstream need `git status`, which reads the whole tree, so the prompt
is drawn first and `event_loop::run_aside` runs git after it. `ui::prompt_git` holds
what git said and what it is asked next.

- The prompt has a lane of its own beside the one for completions, so a slow
  repository holds up no Tab. Each lane runs one program at a time, and the prompt's
  is served only while a line is being edited.
- An accepted line that is not empty voids the question. Its process group is killed when
  the line starts a process, expands a pattern, runs an extension's builtin or waits, and
  else behind the next frame (`lua::kill_dropped`). Nobody waits for it; the
  child is collected in the turn its SIGCHLD makes or by a later start, also one that is stuck on a dead mount. Only with a CHLD
  trap does the line wait, 50 ms at most, and the child's signal is taken off again.
  An `exec` waits too, or the new program would have a child it does not know.
  So the trap sees only the user's children. The child is never in the job table.
- Until the answer the prompt shows the last one of the same repository. Most commands
  change nothing, and a mark that went and came back at every Enter would flicker.
  Another repository starts with nothing.
- An answer re-renders only the items with a module that reads it
  (`engine::render_late`). When no byte changed there is no frame.
- `module::needs` says which facts a module reads. A prompt without these modules asks
  git nothing and does not look for a repository.

`git status` runs programs that the repository's configuration names: the monitor in
`core.fsmonitor` and the filters of changed files. `safe.directory` does not help when
the user unpacked the archive himself. #515 ran git twice, first for the names of the
filters and then for the status without them, and a configuration that changed between
the two still ran something. Since #518 git does not read that configuration at all.
`GIT_COMMON_DIR` names a folder of lesh's own in `$TMPDIR`, with links to the objects
and refs and a `config` that lesh wrote: the settings a status needs, from a fixed list,
none of which names a program (`ui/git_stand_in.h`). The user's own configuration is
read as ever. Turning off all filters was declined, because every git-lfs file would
count as changed.

The settings come from `git config --list --show-scope`, a run of its own, needed when a
shell first asks about a repository and when `config` or `config.worktree` has other
bytes. With an `include` in them it is needed every time. The completion of `git add`
uses the same folder (#517).

What an Enter pays for this was measured with two shells taking turns, one with a mark
and one without: 0.05 ms before #518, nearly all of it the look for the repository, for
which the kernel's mount table is read anew after each command. In the directory of the
last prompt that look is now behind the frame. An empty line lets a question go on, for
it ran nothing.

In a repository of 18,000 files one Enter in twenty took 8 ms (12 ms at most) while git
ran. The shell was waiting for a processor: git reads the index with up to 20 threads.
System calls made beside it were as fast as ever. The shell's own git now has the
utility QoS class, and with it takes as long as before (36 ms against 38 ms).

A `:` entered while git ran still cost about 0.1 ms more (#520). 0.04 to 0.07 ms of it was
the call of `kill`, which takes as long with signal 0, so it is not git's dying. For a
builtin the kill now comes behind the frame. It is not left until later than a spawn or a
walk of files: with git still running a `/usr/bin/true` took 0.4 ms longer and a glob over
18,000 files 2 ms. The rest is git's load on the machine: a `git status` that a script
runs beside a shell without a mark costs that shell nearly the same.

The branch module looks for the repository in the frame itself. Where it finds none, the
marks of the last answer are not drawn (`state::no_repository`, #520), without a look of
their own.

A spawn copies every descriptor the shell has open, and on macOS 27 each file or
directory costs it about 42,000 instructions, close-on-exec or not. The directories that
are only watched are therefore made close-on-fork before the first question
(`file_watch::keep_from_children`); a shell that asks git nothing saves the calls.

The time since the last commit is not shown. The status does not have it, so it would
take a third process, and the text would age while the prompt stands.

**Asio was considered and declined.** Asio has no stackful coroutines of its own,
so "Asio instead of minicoro" means Asio plus C++20 stackless coroutines, and
three things lesh must suspend live under frames it will not rewrite: reactors
behind the flat-C `lesh_reactor_fn` pointer, Lua inside `lua_pcall`, and the
tree-walking executor beneath phase 2's awaits. Its `io_context` would also own
`run()`, which is to say it would own the deterministic tick, the phase and the
group park that this ADR is mostly about.

## Open

- **What a stopped foreground job does to the loop: resolved by #275.** Under job
  control a pipeline is waited for by its process group, so a stop of any stage is
  seen whichever stage it is, and the wait ends once no stage runs. The job goes
  into the job table (`src/runtime/jobs.h`), where `jobs`, `fg` and `bg` find it.
- **LSan on Linux is unverified** — no environment. Darwin needed the explicit
  root-region registration; the registration is unconditional, so it should be
  right either way, and the fix if it is not is `__lsan_ignore_object` on parked
  stacks rather than a redesign.

## References

- #145 (the design record), #82 (the umbrella), #198–#203 (phase 1), #206 (the
  yield stride), #208 (phase 2a: execution as a fiber), #209 (phase 2b: the input
  wait).
- Research note: `docs/superpowers/research/2026-08-26-stackful-fibers-tarantool-minicoro.md`.
- ADR-0007 (one owner per message in flight), ADR-0008 (the token capability
  surface, whose `superseded` poll is now also the yield), ADR-0009 (superseded).
