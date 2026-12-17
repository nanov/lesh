# umask, ulimit and hash (#274, #254), against dash. Only the forms dash shares:
# `type`'s wording, `umask -p`, `hash -t`/`-d`/`-p` and `fc` are bash's and are
# asserted in tests/unit/utility_builtins_tests.cpp instead.

--- umask sets this shell's mask
umask 077; umask

--- umask -S writes the permissions the mask leaves
umask 027; umask -S

--- umask with a symbolic mode
umask 022; umask g+w,o=; umask

--- umask reaches the files the shell creates
umask 077; f=/tmp/lesh_spec_umask_$$; : > "$f"; ls -ln "$f" | cut -c1-10; rm -f "$f"

--- ulimit sets this shell's limit and its children's
ulimit -n 64; ulimit -n; sh -c 'ulimit -n'

--- ulimit soft and hard are set apart
ulimit -Sn 50; ulimit -Hn 60; ulimit -Sn; ulimit -Hn

--- hash -r is a builtin that succeeds
hash -r; echo $?

--- a hashed command still runs after PATH changes
cat </dev/null; PATH="/nonexistent:$PATH"; echo hi | cat
