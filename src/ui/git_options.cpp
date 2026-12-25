#include "ui/git_options.h"

namespace lesh::ui {

// Written for lesh: the option names are git's, the words about them are ours.
// Git's own documentation is GPL; do not copy sentences from it.
std::string_view git_option_table() noexcept {
	return R"(=
*-C=DIR|run as if started in DIR
*-c=KEY|set a configuration value for this run
*--config-env=KEY|set a configuration value from the environment
--git-dir=DIR|the repository to use
--work-tree=DIR|the working tree to use
--namespace=NAME|the ref namespace to use
--exec-path[=DIR]|where git's own programs are
-p --paginate|page the output
-P --no-pager|do not page the output
--bare|treat the repository as bare
--no-replace-objects|ignore replacement refs
--no-lazy-fetch|do not fetch missing objects
--no-optional-locks|skip work that needs a lock
--no-advice|print no hints
--literal-pathspecs|take paths literally
--glob-pathspecs|match paths as globs
--noglob-pathspecs|match paths literally
--icase-pathspecs|match paths without case
--html-path|print where the HTML manual is
--man-path|print where the manual pages are
--info-path|print where the Info files are
-v --version|print the version
-h --help|show help
+add|stage changes for the next commit
+am|turn patches from a mailbox into commits
+bisect|find the commit that broke something
+blame|who last changed each line
+branch|list, create or delete branches
+checkout|switch branches or restore files
+cherry-pick|apply commits from elsewhere
+clean|delete untracked files
+clone|copy a repository into a new directory
+commit|save the staged changes
+config|read and set options
+describe|name a commit after its nearest tag
+diff|changes between commits, index and files
+fetch|download commits and refs from a remote
+grep|search the tracked files
+init|make a new repository
+log|the commit history
+merge|join another branch into this one
+mv|move or rename a file
+pull|fetch, then merge or rebase
+push|send commits to a remote
+rebase|move commits onto another base
+reflog|where the branches have been
+remote|manage the remotes
+reset|move the branch, unstage changes
+restore|put files back
+revert|undo commits with new ones
+rm|delete files and stage that
+show|show a commit or another object
+stash|put local changes aside
+status|what changed since the last commit
+submodule|manage submodules
+switch|switch branches
+tag|list, create or delete tags
+worktree|manage more than one working tree
=add
@FILE
-n --dry-run|only show what would be added
-v --verbose|name each file added
-i --interactive|choose in a menu
-p --patch|choose the hunks to stage
-e --edit|edit the diff before it is staged
-f --force|also add ignored files
-u --update|only files already tracked
-A --all|new, changed and deleted files
-N --intent-to-add|note the path, stage no content
--ignore-removal|leave deleted files alone
--renormalize|apply line-ending rules again
--refresh|only refresh the index's file times
--ignore-errors|go on past files that fail
--ignore-missing|with --dry-run: missing files may be named
--sparse|also outside the sparse checkout
--auto-advance|go to the next file by itself
--chmod=+x,-x|set or clear the executable bit
^--warn-embedded-repo
&hunks
&pathspec
=.pathspec
--pathspec-from-file=FILE|read the paths from FILE
--pathspec-file-nul|paths in that file end in NUL
=.hunks
-U --unified=N|lines of context
--inter-hunk-context=N|join hunks this close
=commit
@FILE
*-m --message=MSG|the commit message
-a --all|stage every changed tracked file first
--amend|replace the last commit
~--no-edit|keep the message as it is
-e --edit|open the message in the editor
-v --verbose|show the diff in the editor
-q --quiet|no summary afterwards
-n --no-verify|skip the commit hooks
-p --patch|choose the hunks to commit
--interactive|choose files in a menu
-i --include|also commit the staged changes
-o --only|commit only the named files
-F --file=FILE|read the message from FILE
-t --template=FILE|start the message from FILE
-C --reuse-message=REF|take message and author from a commit
-c --reedit-message=REF|as --reuse-message, but edit it
--fixup=REF|a fix to be squashed into a commit
--squash=REF|to be squashed, with its own message
--author=AUTHOR|set the author, "Name <mail>"
--date=DATE|set the author date
--reset-author|make yourself the author
*--trailer=TRAILER|add a trailer line
-s --signoff|add a Signed-off-by line
-S --gpg-sign[=KEY]|sign the commit
~--no-gpg-sign|do not sign the commit
--allow-empty|commit without any change
--allow-empty-message|commit without a message
--cleanup=strip,whitespace,verbatim,scissors,default|how the message is tidied
--dry-run|only show what would be committed
--short|dry run in short form
--branch|with --short: name the branch
--porcelain|dry run for scripts
--long|dry run in long form
-z --null|end entries with NUL
--status|status in the message template
--ahead-behind|count commits ahead and behind
-u --untracked-files[=no,normal,all]|show untracked files
--no-post-rewrite|skip the post-rewrite hook
&hunks
&pathspec
=checkout
@REF+FILE
--auto-advance|go to the next file by itself
-b=NAME|create a branch and switch to it
-B=NAME|create or reset a branch, then switch
-l|create the new branch's reflog
&switch-common
-d --detach|check out the commit, on no branch
--ours|for conflicts, take our version
--theirs|for conflicts, take their version
-p --patch|choose the hunks to restore
--overlay|never delete files from the tree
~--no-overlay|delete files the source does not have
--ignore-skip-worktree-bits|also outside the sparse checkout
&hunks
&pathspec
=switch
@BRANCH
-c --create=NAME|create a branch and switch to it
-C --force-create=NAME|create or reset a branch, then switch
-d --detach|go to a commit, on no branch
--discard-changes|throw away local changes
&switch-common
=.switch-common
-f --force|throw away local changes
-m --merge|merge local changes into the new branch
-t --track[=direct,inherit]|set the upstream of the new branch
~--no-track|set no upstream
--guess|find a remote branch of that name
~--no-guess|do not look for a remote branch
--orphan=NAME|start a branch without history
-q --quiet|print less
--progress|always show progress
--conflict=merge,diff3,zdiff3|how conflicts are marked
--recurse-submodules|update the submodules too
--ignore-other-worktrees|even if checked out in another worktree
--overwrite-ignore|overwrite ignored files
=restore
@FILE
-s --source=REF|take the content from this commit
-S --staged|restore the index
-W --worktree|restore the working tree
-p --patch|choose the hunks to restore
--ours|for conflicts, take our version
--theirs|for conflicts, take their version
-m --merge|put the conflict back
--conflict=merge,diff3,zdiff3|how conflicts are marked
--ignore-unmerged|go on past unmerged files
--overlay|never delete files
--ignore-skip-worktree-bits|also outside the sparse checkout
--recurse-submodules|restore the submodules too
-q --quiet|print less
--progress|always show progress
&hunks
&pathspec
=push
@REMOTE LOCAL+TAG
-u --set-upstream|remember the remote branch as upstream
-f --force|overwrite the remote branch
--force-with-lease[=REF]|overwrite only if nobody else pushed
--force-if-includes|and only if their work is in ours
-d --delete|delete the remote refs
--tags|push every tag
--follow-tags|push annotated tags that belong along
--all|push every branch
--branches|push every branch
--mirror|make the remote an exact copy
--prune|delete remote branches gone here
--atomic|all refs or none
-n --dry-run|only show what would be pushed
--no-verify|skip the pre-push hook
*-o --push-option=TEXT|send a string to the server
--signed[=yes,no,if-asked]|sign the push
--recurse-submodules=check,on-demand,only,no|what to do about submodules
--repo=REMOTE|the remote to push to
--porcelain|output for scripts
--thin|send a smaller pack
--receive-pack=PROGRAM|the program to run on the remote
^--exec
&talk
=.talk
-v --verbose|print more
-q --quiet|print less
--progress|always show progress
-4 --ipv4|use IPv4 only
-6 --ipv6|use IPv6 only
=.fetch
-a --append|add to FETCH_HEAD
--all|fetch from every remote
-f --force|update refs even when not fast-forward
-t --tags|fetch every tag
~--no-tags|fetch no tags
-p --prune|delete remote branches gone there
-j --jobs=N|this many at a time
-k --keep|keep the downloaded pack
--dry-run|only show what would happen
--depth=N|limit the history to N commits
--deepen=N|N commits more than now
--shallow-since=DATE|history after a date
*--shallow-exclude=REF|history not reachable from REF
--unshallow|fetch the whole history
--update-shallow|accept refs that move the shallow limit
--refmap=REFSPEC|where the fetched refs go
*--server-option=TEXT|send a string to the server
*--negotiation-tip=REF|tell the server about these commits only
--show-forced-updates|check for forced updates
--set-upstream|remember the remote branch as upstream
--upload-pack=PROGRAM|the program to run on the remote
&talk
=fetch
@REMOTE LOCAL
&fetch
--multiple|several remotes are named
-P --prune-tags|delete tags gone there
--atomic|update all refs or none
--recurse-submodules[=yes,on-demand,no]|fetch the submodules too
--recurse-submodules-default=yes,on-demand|unless configured otherwise
--filter=SPEC|leave some objects out
--refetch|download everything again
--prefetch|into refs/prefetch only
--porcelain|output for scripts
--stdin|read refspecs from standard input
--negotiate-only|only find the common commits
--write-fetch-head|write FETCH_HEAD
--write-commit-graph|write a commit graph afterwards
--auto-maintenance|run maintenance afterwards
--auto-gc|run maintenance afterwards
-u --update-head-ok|allow the current branch to move
^--submodule-prefix
=pull
@REMOTE LOCAL
-r --rebase[=true,false,merges,interactive]|rebase instead of merging
~--no-rebase|merge instead of rebasing
--recurse-submodules[=yes,on-demand,no]|fetch the submodules too
&merge-common
&fetch
=.merge-common
--ff|fast-forward when possible
~--no-ff|always make a merge commit
--ff-only|refuse anything but a fast-forward
--squash|leave the changes staged, no merge commit
--commit|commit the result
~--no-commit|stop before the commit
-e --edit|edit the merge message
~--no-edit|take the merge message as it is
--autostash|stash local changes and put them back
--allow-unrelated-histories|merge histories with no common commit
*-s --strategy=ort,recursive,resolve,octopus,ours,subtree|the merge strategy
*-X --strategy-option=ours,theirs,patience,histogram,ignore-space-change,ignore-all-space,ignore-space-at-eol,renormalize,no-renames|an option of the strategy
--stat|show a summary of the changes
-n|show no summary of the changes
--compact-summary|show a short summary of the changes
--log[=N]|list the merged commits in the message
--signoff|add a Signed-off-by line
-S --gpg-sign[=KEY]|sign the commit
--verify-signatures|refuse unsigned commits
--verify|run the hooks
--cleanup=strip,whitespace,verbatim,scissors,default|how the message is tidied
^--summary
=merge
@REF
--abort|give up and restore the old state
--continue|finish after conflicts are resolved
--quit|forget the merge, leave the files
-m --message=MSG|the merge message
-F --file=FILE|read the message from FILE
--into-name=NAME|the branch to name in the message
--no-verify|skip the hooks
--rerere-autoupdate|stage reused resolutions
--overwrite-ignore|overwrite ignored files
-v --verbose|print more
-q --quiet|print less
--progress|always show progress
&merge-common
=log
@REF+FILE
?
--oneline|one line per commit
--graph|draw the branches
--all|every branch and tag
--branches[=GLOB]|every local branch
--remotes[=GLOB]|every remote branch
--tags[=GLOB]|every tag
-n --max-count=N|at most N commits
--skip=N|leave out the first N
--since=DATE|newer than a date
--after=DATE|newer than a date
--until=DATE|older than a date
--before=DATE|older than a date
*--author=TEXT|commits by this author
*--committer=TEXT|commits by this committer
*--grep=TEXT|commits whose message matches
--all-match|match every --grep, not just one
--invert-grep|commits whose message does not match
-i --regexp-ignore-case|match without case
-E --extended-regexp|patterns are extended expressions
-F --fixed-strings|patterns are plain text
-P --perl-regexp|patterns are Perl expressions
--merges|only merges
--no-merges|no merges
--first-parent|follow only the first parent
--reverse|oldest first
--follow|go on past renames of one file
-g --walk-reflogs|walk the reflog
--ancestry-path|only commits between the two
--cherry-pick|leave out commits both sides have
--cherry-mark|mark commits both sides have
--left-right|say which side a commit is from
--left-only|only the left side of A...B
--right-only|only the right side of A...B
--boundary|show the excluded border commits
--simplify-by-decoration|only commits with a branch or tag
--full-history|do not simplify the history
--topo-order|children before parents, unmixed
--date-order|children before parents, by date
--author-date-order|as --date-order, by author date
--parents|print the parents too
--children|print the children too
-L=RANGE|the history of these lines, 1,9:file
&show-common
=show
@REF+FILE
?
&show-common
=.show-common
--pretty[=oneline,short,medium,full,fuller,reference,email,raw]|how a commit is printed
--format=FORMAT|print commits in this format
--abbrev-commit|shorten the commit names
--no-abbrev-commit|print the commit names whole
--date=relative,local,iso,iso-strict,rfc,short,raw,human,unix,default|how dates are printed
--decorate[=short,full,auto,no]|show branches and tags
*--decorate-refs=GLOB|decorate with these refs only
*--decorate-refs-exclude=GLOB|do not decorate with these refs
--clear-decorations|decorate with every ref
--source|say which ref led to the commit
--notes[=REF]|show the notes
--no-notes|do not show the notes
--show-signature|check the signature
--mailmap|names as in the mailmap
^--use-mailmap --i-still-use-this
-q --quiet|do not show the diff
-m|show the diff to each parent
-c|show a merge as a combined diff
--cc|as -c, but only the real conflicts
--remerge-diff|show how a merge was resolved
--diff-merges=off,first-parent,separate,combined,dense-combined,remerge|how merges are shown
--no-patch|do not show the diff
&diff-common
=diff
@REF+FILE
?--cached|staged changes
?--staged|staged changes
?--merge-base|since the common ancestor
?--no-index|compare two paths outside git
?-1 --base|for conflicts, against the base
?-2 --ours|for conflicts, against our version
?-3 --theirs|for conflicts, against their version
-s --no-patch|do not show the diff
--quiet|print nothing, only the exit status
&diff-common
=.diff-common
-p --patch|show the diff
--stat[=WIDTH]|changed lines per file
--shortstat|only the totals of --stat
--numstat|changed lines per file, for scripts
--summary|created, deleted and renamed files
--compact-summary|--stat with created and deleted files
--patch-with-stat|--stat and the diff
--name-only|only the file names
--name-status|file names and what happened to them
--raw|the raw format
--dirstat[=PARAMS]|changes per directory
-U --unified=N|lines of context
-W --function-context|show the whole function
--inter-hunk-context=N|join hunks this close
--word-diff[=color,plain,porcelain,none]|compare words, not lines
--word-diff-regex=REGEX|what a word is
--color-words[=REGEX]|changed words in color
--color[=always,never,auto]|color the output
~--no-color|do not color the output
--color-moved[=zebra,dimmed-zebra,plain,blocks,default,no]|color moved lines
--color-moved-ws=ignore-all-space,ignore-space-change,ignore-space-at-eol,allow-indentation-change,no|blanks in moved lines
-w --ignore-all-space|ignore all blanks
-b --ignore-space-change|ignore the amount of blanks
--ignore-space-at-eol|ignore blanks at line ends
--ignore-cr-at-eol|ignore a carriage return at line ends
--ignore-blank-lines|ignore added or removed empty lines
*-I --ignore-matching-lines=REGEX|ignore changes in these lines
-M --find-renames[=N]|find renamed files
-C --find-copies[=N]|find copied files
--find-copies-harder|look in unchanged files too
--no-renames|do not look for renames
-B --break-rewrites[=N]|show a rewrite as delete and create
-D --irreversible-delete|leave out deleted files' content
--diff-filter=A,C,D,M,R,T,U,X,B|only added, copied, deleted ... files
-S=TEXT|changes in how often TEXT occurs
-G=REGEX|changes in lines that match
--find-object=HASH|changes that involve an object
--pickaxe-all|with -S or -G: the whole change
--pickaxe-regex|-S takes an expression
--diff-algorithm=default,histogram,minimal,myers,patience|how the diff is made
--minimal|spend time on a smaller diff
--patience|the patience algorithm
--histogram|the histogram algorithm
*--anchored=TEXT|keep lines that begin so unmoved
--indent-heuristic|move hunk edges for reading
--relative[=DIR]|only here, with relative names
-a --text|treat every file as text
--binary|a binary diff that can be applied
--full-index|print object names whole
--abbrev[=N]|shorten object names
-R|swap the two sides
--exit-code|status 1 when there are changes
--check|warn of conflict marks and stray blanks
--ext-diff|allow an external diff program
~--no-ext-diff|no external diff program
--textconv|allow text conversion filters
--ignore-submodules[=none,untracked,dirty,all]|ignore changes in submodules
--submodule[=short,log,diff]|how submodules are shown
--src-prefix=PREFIX|instead of a/
--dst-prefix=PREFIX|instead of b/
--no-prefix|without a/ and b/
--default-prefix|a/ and b/ whatever is configured
--line-prefix=PREFIX|put before every line
-O=FILE|the order of the files
--output=FILE|write to FILE
-z|end names with NUL
--ws-error-highlight=all,default,none,old,new,context|where blank errors are marked
--rotate-to=FILE|begin at this file
--skip-to=FILE|leave out the files before this one
^--patch-with-raw --cumulative --dirstat-by-file --stat-width --stat-name-width --stat-graph-width --stat-count --output-indicator-new --output-indicator-old --output-indicator-context --rename-empty --ita-invisible-in-index --ita-visible-in-index
=status
@FILE
-s --short|one short line per file
-b --branch|name the branch in the short form
--show-stash|count the stash entries
-v --verbose|also show the staged diff
--porcelain[=v1,v2]|output for scripts
--long|the long form
-z --null|end entries with NUL
-u --untracked-files[=no,normal,all]|show untracked files
--ignored[=traditional,matching,no]|show ignored files
--ignore-submodules[=none,untracked,dirty,all]|ignore changes in submodules
--column[=always,never,auto]|untracked files in columns
--ahead-behind|count commits ahead and behind
--no-renames|do not look for renames
--renames|look for renames
--find-renames[=N]|look for renames, this similar
=branch
@LOCAL
-a --all|local and remote branches
-r --remotes|remote branches
-l --list|list the branches that match
--show-current|print the current branch
-d --delete|delete a merged branch
-D|delete a branch, merged or not
-m --move|rename a branch
-M|rename, even over another
-c --copy|copy a branch
-C|copy, even over another
-f --force|move, delete or rename anyway
-u --set-upstream-to=BRANCH|set the upstream
--unset-upstream|forget the upstream
-t --track[=direct,inherit]|set the upstream of the new branch
~--no-track|set no upstream
--edit-description|edit the branch's description
-v --verbose|show the last commit, twice: the upstream
-q --quiet|print less
--contains=REF|branches that contain a commit
--no-contains=REF|branches that do not contain a commit
--merged[=REF]|branches merged into REF
--no-merged[=REF]|branches not merged into REF
--points-at=REF|branches at this commit
--sort=refname,-committerdate,committerdate,-authordate,authordate,version:refname|the order
--format=FORMAT|print in this format
--color[=always,never,auto]|color the output
--column[=always,never,auto]|print in columns
--abbrev[=N]|shorten the commit names
-i --ignore-case|sort and match without case
--omit-empty|no line for an empty format
--create-reflog|create the branch's reflog
--recurse-submodules|in the submodules too
^--set-upstream --with --without
=rebase
@REF LOCAL
-i --interactive|edit the list of commits first
--continue|go on after conflicts are resolved
--abort|give up and restore the old state
--skip|leave out the current commit
--quit|forget the rebase, stay here
--edit-todo|edit the rest of the list
--show-current-patch|show the commit it stopped at
--onto=REF|the new base
--keep-base|stay on the same base
--root|every commit back to the first
-r --rebase-merges[=rebase-cousins,no-rebase-cousins]|make the merges again
--autosquash|sort in the fixup! and squash! commits
~--no-autosquash|leave fixup! commits where they are
--autostash|stash local changes and put them back
--update-refs|move the branches in between too
*-x --exec=COMMAND|run a command after each commit
--reschedule-failed-exec|run a failed command again
-f --force-rebase|even if there is nothing to do
--no-ff|make every commit again
--fork-point|use the reflog to find the base
--reapply-cherry-picks|also commits already upstream
--empty=drop,keep,stop|what to do with empty commits
--keep-empty|keep commits that start empty
--allow-empty-message|keep commits without a message
-m --merge|use the merge machinery
--apply|use git am
-s --strategy=ort,recursive,resolve,ours,subtree|the merge strategy
*-X --strategy-option=ours,theirs,patience,histogram,ignore-space-change,ignore-all-space,ignore-space-at-eol,renormalize,no-renames|an option of the strategy
--signoff|add a Signed-off-by line
*--trailer=TRAILER|add a trailer line
-S --gpg-sign[=KEY]|sign the commits
--committer-date-is-author-date|the author date for both
--reset-author-date|the current time as author date
--ignore-date|the current time as author date
--ignore-whitespace|ignore blanks when applying
--whitespace=nowarn,warn,fix,error,error-all|what to do about stray blanks
-C=N|lines of context that must match
--rerere-autoupdate|stage reused resolutions
--no-verify|skip the pre-rebase hook
-n --no-stat|do not show what changed upstream
--stat|show what changed upstream
-v --verbose|print more
-q --quiet|print less
^--preserve-merges
=stash
+push|put the local changes aside
@FILE
-m --message=MSG|describe the entry
-u --include-untracked|untracked files too
-a --all|untracked and ignored files too
-k --keep-index|leave the staged changes in place
-S --staged|only the staged changes
--auto-advance|go to the next file by itself
-p --patch|choose the hunks
-q --quiet|print less
&hunks
&pathspec
+pop|apply an entry and drop it
@STASH -
--index|restore the index too
-q --quiet|print less
+apply|apply an entry and keep it
@STASH -
--index|restore the index too
-q --quiet|print less
+list|list the entries
?
@-
--oneline|one line per entry
--stat|changed lines per file
-p --patch|show the diffs
+show|show the changes of an entry
?
@STASH -
-u --include-untracked|untracked files too
--only-untracked|only the untracked files
&diff-common
+drop|remove an entry
@STASH -
-q --quiet|print less
+clear|remove every entry
@-
+branch|make a branch from an entry
@- STASH -
+create|make an entry without storing it
@-
+store|store an entry made by create
@-
-m --message=MSG|describe the entry
-q --quiet|print less
+export|make commits of the entries
@-
+import|take entries from a commit
@REF
+save|the old form of push
@-
=reset
@REF+FILE FILE
--soft|move the branch only
--mixed|and reset the index (the default)
--hard|and the working tree: changes are lost
--merge|as --hard, but keep unstaged changes
--keep|stop if a local change is in the way
-p --patch|choose the hunks to unstage
-N --intent-to-add|removed files stay noted
--auto-advance|go to the next file by itself
--no-refresh|do not refresh the index
--refresh|refresh the index
--recurse-submodules|reset the submodules too
-q --quiet|print less
&hunks
&pathspec
=clone
@DIR
--depth=N|only the last N commits
-b --branch=NAME|check out this branch or tag
--single-branch|only the history of one branch
~--no-single-branch|the tip of every branch
--no-tags|clone no tags
--tags|clone the tags
--recurse-submodules[=PATH]|clone the submodules too
--shallow-submodules|submodules with a depth of 1
--remote-submodules|submodules at their remote branch
--filter=SPEC|leave objects out until needed
--also-filter-submodules|the filter in submodules too
--sparse|start with a sparse checkout
-n --no-checkout|check nothing out
--bare|without a working tree
--mirror|bare, with every ref
-o --origin=NAME|name the remote so, not origin
*-c --config=KEY|set a value in the new repository
-l --local|copy or link local files
--no-hardlinks|copy, never link
-s --shared|share the objects of the source
--reference=DIR|borrow objects from a repository
--reference-if-able=DIR|the same, if it is there
--dissociate|copy the borrowed objects in the end
--separate-git-dir=DIR|put the repository elsewhere
--shallow-since=DATE|history after a date
*--shallow-exclude=REF|history not reachable from REF
--reject-shallow|refuse a shallow source
--revision=REF|only this commit
--template=DIR|where the new repository's files come from
--ref-format=files,reftable|how refs are stored
--bundle-uri=URI|fetch a bundle first
*--server-option=TEXT|send a string to the server
-j --jobs=N|this many submodules at a time
-u --upload-pack=PROGRAM|the program to run on the remote
&talk
^--naked --recursive
=remote
-v --verbose|print the URLs
+add|add a remote
@-
-f --fetch|fetch from it at once
--tags|fetch every tag
~--no-tags|fetch no tags
*-t --track=BRANCH|only this branch
-m --master=BRANCH|the remote's main branch
--mirror=fetch,push|a remote that is a mirror
+remove|remove a remote
@REMOTE
+rename|rename a remote
@REMOTE -
--progress|always show progress
+set-url|change a remote's URL
@REMOTE -
--push|the URL to push to
--add|add a URL
--delete|delete the URLs that match
+show|show a remote
@REMOTE
-n|do not ask the remote
+prune|delete stale remote-tracking branches
@REMOTE
-n --dry-run|only show what would be deleted
+get-url|print a remote's URL
@REMOTE
--push|the URL to push to
--all|every URL
+set-head|set or delete the remote's default branch
@REMOTE BRANCH
-a --auto|ask the remote
-d --delete|delete it
+set-branches|change which branches are fetched
@REMOTE BRANCH
--add|add to the branches
+update|fetch from remotes or groups
@REMOTE
-p --prune|delete remote branches gone there
^rm
=tag
@TAG REF
-l --list|list the tags that match
-d --delete|delete tags
-a --annotate|a tag with a message
-m --message=MSG|the tag's message
-F --file=FILE|read the message from FILE
-e --edit|edit the message
-s --sign|sign the tag
-u --local-user=KEY|sign with this key
-f --force|replace an existing tag
-v --verify|check a tag's signature
-n[=N]|print N lines of the message
--contains=REF|tags that contain a commit
--no-contains=REF|tags that do not contain a commit
--merged[=REF]|tags reachable from REF
--no-merged[=REF]|tags not reachable from REF
--points-at=REF|tags at this commit
--sort=version:refname,-version:refname,creatordate,-creatordate,refname|the order
--format=FORMAT|print in this format
--color[=always,never,auto]|color the output
--column[=always,never,auto]|print in columns
-i --ignore-case|sort and match without case
--omit-empty|no line for an empty format
*--trailer=TRAILER|add a trailer line
--cleanup=strip,whitespace,verbatim|how the message is tidied
--create-reflog|create the tag's reflog
^--with --without
=cherry-pick
@REF
-x|name the original commit in the message
--ff|fast-forward when possible
--allow-empty|keep commits that are empty
--allow-empty-message|keep commits without a message
--keep-redundant-commits|keep commits that become empty
--empty=stop,drop,keep|what to do when one becomes empty
&sequencer
=revert
@REF
--reference|name the undone commit in short form
&sequencer
=.sequencer
-n --no-commit|change the files, make no commit
-e --edit|edit the message first
~--no-edit|take the message as it is
-m --mainline=N|for a merge: the parent to compare with
--continue|go on after conflicts are resolved
--abort|give up and restore the old state
--skip|leave out the current commit
--quit|forget the rest, stay here
-s --signoff|add a Signed-off-by line
-S --gpg-sign[=KEY]|sign the commit
--strategy=ort,recursive,resolve,ours,subtree|the merge strategy
*-X --strategy-option=ours,theirs,patience,histogram,ignore-space-change,ignore-all-space,ignore-space-at-eol,renormalize,no-renames|an option of the strategy
--cleanup=strip,whitespace,verbatim,scissors,default|how the message is tidied
--rerere-autoupdate|stage reused resolutions
^--commit
)";
}

} // namespace lesh::ui
