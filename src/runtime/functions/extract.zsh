# extract [-r] [-t dir] archive ...: unpacks each one with the program for its
# kind. What it holds arrives as one thing: a single file or directory under its
# own name, more than one in a directory named after the archive. Nothing that is
# there is written over: a name that is taken gets a number.
emulate -L zsh
setopt extendedglob
local usage='usage: extract [-r] [-t directory] archive ...
  -r, --remove              remove an archive once it is unpacked
  -t, --to-directory dir    unpack there, not here'
local -i remove=0 failed=0 number=0 result=0
local into=. archive full name lower stem dir part outer tar=
local -a made
while [[ $1 == -* ]]; do
	case $1 in
		(-r|--remove) remove=1 ;;
		(-t|--to-directory)
			if (( $# < 2 )); then
				print -ru2 -- "extract: $1: needs a directory"
				return 1
			fi
			into=$2
			shift ;;
		(--to-directory=*) into=${1#*=} ;;
		(-h|--help) print -r -- $usage; return 0 ;;
		(--) shift; break ;;
		(*) print -ru2 -- "extract: no such option: $1"; print -ru2 -- $usage; return 1 ;;
	esac
	shift
done
if (( ! $# )); then
	print -ru2 -- $usage
	return 1
fi
if [[ ! -d $into ]]; then
	command mkdir -p -- $into || return
fi
into=${into:a}

for archive; do
	if [[ ! -f $archive ]]; then
		print -ru2 -- "extract: no such file: $archive"
		failed=1
		continue
	fi
	full=${archive:a} name=${archive:t} lower=${${archive:t}:l}

	# The name without what the kind adds to it.
	stem=${name:r}
	[[ $lower == *.tar.[^.]## || $lower == *.7z.[0-9]## ]] && stem=${stem:r}
	[[ -n $stem && $stem != . && $stem != .. ]] || stem=extracted

	dir=$into/$stem number=2
	while [[ -e $dir || -L $dir ]]; do
		dir=$into/$stem-$(( number++ ))
	done
	command mkdir -- $dir || { failed=1; continue; }

	# bsdtar, macOS's tar, reads zip, 7z, rar, cpio, rpm, iso and xar as well.
	if [[ -z $tar ]]; then
		if (( $+commands[bsdtar] )); then
			tar=bsdtar
		elif [[ $(command tar --version 2>/dev/null) == bsdtar* ]]; then
			tar=tar
		else
			tar=none
		fi
	fi

	# In a subshell, so that a Ctrl-C leaves the shell where it was.
	(
		setopt pipefail
		cd -q -- $dir || exit
		with() {  # the first of these programs that is there
			local each
			for each; do
				[[ $each != none ]] && (( $+commands[$each] )) && { REPLY=$each; return 0 }
			done
			print -ru2 -- "extract: $archive: needs ${(j: or :)@:#none}"
			return 1
		}
		case $lower in
			(*.tar.lz4|*.tlz4) with lz4 && command lz4 -dc -- $full | command tar -xf - ;;
			(*.tar.br) with brotli && command brotli -dc -- $full | command tar -xf - ;;
			(*.tar.lrz) with lrzip && command lrzip -dq -o - $full | command tar -xf - ;;
			(*.tar|*.tar.*|*.tgz|*.taz|*.tbz|*.tbz2|*.tz2|*.txz|*.tlz|*.tzst|*.crate|*.gem)
				command tar -xf $full ;;
			(*.gz|*.z) with gzip && command gzip -dc < $full > $stem ;;
			(*.bz2) with bzip2 && command bzip2 -dc < $full > $stem ;;
			(*.xz|*.lzma) with xz && command xz -dc < $full > $stem ;;
			(*.zst) with zstd && command zstd -dcq < $full > $stem ;;
			(*.lz4) with lz4 && command lz4 -dcq < $full > $stem ;;
			(*.br) with brotli && command brotli -dc < $full > $stem ;;
			(*.lz) with lzip && command lzip -dc < $full > $stem ;;
			(*.lrz) with lrzip && command lrzip -dq -o $stem $full ;;
			(*.zip|*.jar|*.war|*.ear|*.aar|*.apk|*.ipa|*.ipsw|*.xpi|*.crx|*.vsix|*.whl|*.epub|*.nupkg|*.sublime-package|*.pk[34])
				with unzip $tar 7zz 7z && case $REPLY in
					(unzip) command unzip -q $full ;;
					(7z*) command $REPLY x -bso0 $full ;;
					(*) command $REPLY -xf $full ;;
				esac ;;
			(*.rar)
				with unrar unar $tar 7zz 7z && case $REPLY in
					(unrar) command unrar x -idq -- $full ;;
					(unar) command unar -q -D -o . $full ;;
					(7z*) command $REPLY x -bso0 $full ;;
					(*) command $REPLY -xf $full ;;
				esac ;;
			(*.7z|*.7z.[0-9]##|*.pk7)
				with 7zz 7z 7za $tar && case $REPLY in
					(7z*) command $REPLY x -bso0 $full ;;
					(*) command $REPLY -xf $full ;;
				esac ;;
			(*.cab|*.exe)
				with cabextract 7zz 7z && case $REPLY in
					(7z*) command $REPLY x -bso0 $full ;;
					(*) command cabextract -q $full ;;
				esac ;;
			(*.iso|*.xar|*.pkg)
				with $tar 7zz 7z && case $REPLY in
					(7z*) command $REPLY x -bso0 $full ;;
					(*) command $REPLY -xf $full ;;
				esac ;;
			(*.cpio|*.obscpio|*.rpm)
				if [[ $tar != none ]]; then
					command $tar -xf $full
				elif [[ $lower == *.rpm ]]; then
					with rpm2cpio && command rpm2cpio $full | command cpio -idm --quiet --no-absolute-filenames
				else
					with cpio && command cpio -idm --quiet --no-absolute-filenames < $full
				fi ;;
			(*.deb)
				# Three parts, two of them archives: each into a directory of its own.
				with ar && command ar x $full && for part in control.tar*(N) data.tar*(N); do
					command mkdir -- ${part%%.*} && command tar -xf $part -C ${part%%.*} &&
						command rm -f -- $part || exit
				done ;;
			(*) print -ru2 -- "extract: not an archive it knows: $archive"; exit 1 ;;
		esac
	)
	result=$?

	made=($dir/*(DN))
	if (( result )); then
		failed=$result
		command rmdir -- $dir 2>/dev/null ||
			print -ru2 -- "extract: $archive: not all of it; what there is, is in ${dir#"$PWD"/}"
		continue
	fi
	if (( ! $#made )); then
		command rmdir -- $dir
		print -ru2 -- "extract: $archive: there is nothing in it"
		continue
	fi
	if (( $#made == 1 )); then
		part=${made[1]:t}
		if [[ $part == ${dir:t} ]]; then
			outer=$dir.$number
			while [[ -e $outer || -L $outer ]]; do
				outer=$dir.$(( ++number ))
			done
			command mv -- $dir $outer && command mv -- $outer/$part $dir &&
				command rmdir -- $outer
		elif [[ ! -e $into/$part && ! -L $into/$part ]]; then
			command mv -- $dir/$part $into/$part && command rmdir -- $dir && dir=$into/$part
		fi
	fi
	(( remove )) && command rm -f -- $full
	[[ -d $dir ]] && part=/ || part=
	print -r -- "$archive -> ${dir#"$PWD"/}$part"
	# For take, which goes there.
	(( $+_lesh_extracted )) && _lesh_extracted=$dir
done
return $failed
