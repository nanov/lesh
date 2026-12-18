# zsh test suite (vendored)

Upstream: https://github.com/zsh-users/zsh, directory `Test/`
Version: **zsh 5.9**, tag `zsh-5.9`, commit `73d317384c9225e46d66444f93b46f0fbe7084ef`
Licence: zsh's own permissive licence, reproduced in `LICENCE` beside this file.

## Licence

zsh's top-level `LICENCE` covers every file in the distribution "unless otherwise
noted in the header of specific files". It allows anyone to "use, copy, modify, and
distribute this software ... for any purpose, provided that the above copyright
notice and the following two paragraphs appear in all copies". `LICENCE` is copied
here unmodified, and it carries that notice and both paragraphs. The GPL exception
it mentions applies to some shell functions under `Functions/` and `Completion/`,
which are not vendored. No file in `Test/` has a licence header of its own.

## What is vendored

Every `Test/*.ztst` file, plus `Test/ztst.zsh`, zsh's own harness, kept as the
reference for the format. None of them is modified, and `.gitattributes` keeps them
byte for byte because some contain raw control bytes.

## How it runs

`tools/ztst.py` reads the format, runs each file against both the installed zsh and
lesh, and scores only the assertions that zsh passes. It is not derived from
`ztst.zsh`. The default set is the six files #295 names; pass names to run others:

    python3 tools/ztst.py                      # D05array D06subscript D09brace B07emulate B02typeset D04parameter
    python3 tools/ztst.py D07multibyte C01arith
    python3 tools/ztst.py -o build/ztst-baseline.txt

## Status

A **scoreboard, not a gate**, like `tools/conformance.py`. It is not in ctest. It
reports a number and always succeeds.
