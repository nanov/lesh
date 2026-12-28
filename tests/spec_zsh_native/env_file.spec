# lesh's env file (#355) against zsh's .zshenv, where the two agree: the same
# text is written for both, and the shell under test is started again in a HOME
# of its own. What lesh does otherwise is in tests/unit/env_file_tests.cpp.

--- functions, aliases, options and variables are there, unexported ones not in a child
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- 'alias al="echo alias"; fn() { echo fn; }; v=1; export w=2; setopt extendedglob' | tee .zshenv >c/lesh/env
"$TESTEE" -c 'al; fn; sh -c '\''echo "[$v] $w"'\''; [[ -o extendedglob ]] && echo on'

--- a script and standard input read it once, and its arguments and input are its own
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- 'echo env $# "$@"' | tee .zshenv >c/lesh/env
print -r -- 'echo script $0 $# "$@"; (echo sub); x=$(echo subst); echo $x; echo pipe | cat' >s
"$TESTEE" s a b
print 'echo one $0:t:r $LINENO\ncat\nthe rest' | "$TESTEE" >o; grep -v '^one' o
echo data | "$TESTEE" -c cat

--- an error is reported and the shell goes on
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- 'echo one
echo two )
echo three' | tee .zshenv >c/lesh/env
"$TESTEE" -c 'echo on $LINENO' 2>e; wc -l <e | tr -d ' '; grep -c ':2: parse error near' e

--- a refused write ends the file
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- 'readonly r=1
r=2
echo not here' | tee .zshenv >c/lesh/env
"$TESTEE" -c 'echo on' 2>e; grep -c ':2: read-only variable: r' e

--- errexit ends nothing in the file
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- 'set -e
false
echo after' | tee .zshenv >c/lesh/env
"$TESTEE" -c 'echo on'

--- return ends the file and exit the shell
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- 'echo a; return 3
echo b' | tee .zshenv >c/lesh/env
"$TESTEE" -c 'echo on'
print -r -- 'trap "echo bye" EXIT; exit 3
echo b' | tee .zshenv >c/lesh/env
"$TESTEE" -c 'echo not here'; echo $?

--- an EXIT trap set there runs at the end
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- 'trap "echo bye" EXIT' | tee .zshenv >c/lesh/env
"$TESTEE" -c 'echo on; /usr/bin/true'

--- -f reads no file
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- 'echo env' | tee .zshenv >c/lesh/env
"$TESTEE" -f -c 'echo on'

--- a login shell says so there
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh
print -r -- '[[ -o login ]] && echo login' | tee .zshenv >c/lesh/env
"$TESTEE" -l -c 'echo on'; "$TESTEE" -c 'echo on'

--- a script named without a slash is found on the PATH it sets
export HOME=$PWD XDG_CONFIG_HOME=$PWD/c; mkdir -p c/lesh b
print -r -- 'path=($HOME/b $path)' | tee .zshenv >c/lesh/env
echo 'echo found' >b/one; "$TESTEE" -o pathscript one
