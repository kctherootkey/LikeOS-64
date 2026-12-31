#!/bin/sh
# Keeps the debug information of what is built, so that a crash log can be
# turned into functions, files and lines later (host/symbolize.py) and a
# debugger finds it (host/gdb-likeos.sh).
#
#   install-debug.sh FILE KIND [NAME]
#	Stores the debug information of the unstripped ELF file FILE.  KIND is
#	one word (kernel, vdso, user, port, ...); NAME is what the index calls
#	the file when that is not FILE itself.
#   install-debug.sh --strip [STRIP-OPTION]... FILE...
#	The same for each FILE (KIND user), and then strips it.  This is what
#	the Makefile uses in the place of strip.  A failure to store the debug
#	information is only a warning here: the program is not worse for it.
#   install-debug.sh --keep [STRIP-OPTION]... FILE...
#	The same, but the symbol table stays in the file, for gdb on LikeOS
#	(NO_STRIP_USER=1): the options are not used, only the debug information
#	goes, which is several times the size of the program.
#   install-debug.sh --tree DIR [KIND]
#	Every program and library below DIR that has debug information (KIND
#	port).  Files stored already cost next to nothing.
#
# A file is known by its build ID, the hash the linker puts into it (section
# .note.gnu.build-id), which stripping does not change:
#
#	symbols/.build-id/xx/yyyy.debug		xxyyyy is the build ID
#	symbols/index				one line for each file stored:
#						date, kind, build ID, name
#
# (tab-separated, the name last as it may hold blanks).  A file without a
# build ID, or with nothing to store, is passed over silently.
#
# Kept are the last 5 kernels, and of everything else the last 5 builds of
# the same name.  Several of these may run at the same time.
#
# LIKEOS_SYMBOLS names another directory than symbols/ in the source tree.
#
# Copyright (C) 2026 The LikeOS Project

set -u
LC_ALL=C
export LC_ALL

KEEP=5
case $0 in
*/*) root=$(cd "${0%/*}/.." && pwd) ;;
*) root=$(cd .. && pwd) ;;
esac
SYMBOLS=${LIKEOS_SYMBOLS:-$root/symbols}
INDEX=$SYMBOLS/index
STRIP=${STRIP:-strip}
OBJCOPY=${OBJCOPY:-objcopy}
READELF=${READELF:-readelf}
tmp=
trap '[ -z "$tmp" ] || rm -f "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

usage() {
	echo "usage: install-debug.sh FILE KIND [NAME]
       install-debug.sh --strip|--keep [STRIP-OPTION]... FILE...
       install-debug.sh --tree DIR [KIND]" >&2
	exit 2
}

warn() {
	echo "install-debug.sh: $*" >&2
}

# The name of file $1 for the index: relative to the source tree, without the
# .tmp of a file that is renamed when it is complete.
name_of() {
	case $1 in
	/*) name=$1 ;;
	*) name=$PWD/$1 ;;
	esac
	name=${name#"$root"/}
	name=${name%.tmp}
	case $name in
	*[!A-Za-z0-9_./+,:@=-]* | *//* | */./* | */../*)
		name=$(printf '%s' "$name" | tr '\t\n' '  ')
		name=$(realpath -ms --relative-base="$root" "$root/$name" 2>/dev/null ||
			printf '%s' "$name")
		;;
	esac
}

# Looks at file $1 of kind $2, called $name, and sets
#   id	its build ID
#   new	what it has to offer: 2 for debug information, 1 for a symbol table
#	alone, 0 for neither
#   done	1 when the index has it as the newest of its name, and all it has to
#	offer is stored
# Every build of the image comes by here with every program, nearly always
# with one that is done: hence one readelf for the file and the copy that is
# stored under its name together, and one awk.
look() {
	set -- $(name=$name file=$1 awk -F '\t' -v kind="$2" -v index_file="$INDEX" \
		-v store="$SYMBOLS/.build-id/" -v readelf="$READELF" '
		function quoted(s) { gsub(/\047/, "\047\\\047\047", s)
				     return "\047" s "\047" }
		BEGIN {
			while ((getline line < index_file) > 0) {
				split(line, f, "\t")
				if (kind == "kernel" ? f[2] == kind \
						     : f[4] == ENVIRON["name"])
					last = f[3]
			}
			stored = store substr(last, 1, 2) "/" substr(last, 3) ".debug"
			if (last == "" || (getline line < stored) < 0)
				stored = "/dev/null"
			cmd = readelf " -n -S -W " quoted(ENVIRON["file"]) " " \
				quoted(stored) " 2>/dev/null"
			which = 0
			while ((cmd | getline line) > 0) {
				if (line ~ /^File: /)
					which++
				else if (match(line, /Build ID: [0-9a-f]+/) && !id[which])
					id[which] = substr(line, RSTART + 10, RLENGTH - 10)
				else if (line ~ / \.debug_info /)
					worth[which] = 2
				else if (line ~ / \.symtab / && !worth[which])
					worth[which] = 1
			}
			if (length(id[1]) >= 8)
				print id[1], worth[1] + 0, \
				      last == id[1] && worth[2] >= worth[1]
		}')
	id=${1:-}
	new=${2:-0}
	done=${3:-0}
}

# As above for a stored copy: a stored one keeps its section headers.
worth() {
	$READELF -SW "$1" 2>/dev/null | awk '
		/ \.debug_info / { w = 2 }
		/ \.symtab / && !w { w = 1 }
		END { print w + 0 }'
}

# Puts the line of this file at the end of the index and forgets what is too
# old.  Runs with the lock held.
record() { # kind id name
	touch "$INDEX"
	rm -f "$INDEX.gone"
	printf '%s\t%s\t%s\t%s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$1" "$2" "$3" |
		cat "$INDEX" - |
	awk -F '\t' -v OFS='\t' -v keep=$KEEP -v gone="$INDEX.gone" '
		# The same build stored again moves to the end.
		NF == 4 { n++; line[n] = $0; kind[n] = $2; id[n] = $3
			  slot[n] = $2 == "kernel" ? "k" : "f" $4 }
		END {
			for (i = n; i > 0; i--) {
				if (seen[slot[i], id[i]]++ ||
				    ++count[slot[i]] > keep) {
					drop[i] = 1
					continue
				}
				used[id[i]] = 1
			}
			for (i = 1; i <= n; i++)
				if (!(i in drop))
					print line[i]
				else if (!(id[i] in used) && !told[id[i]]++)
					print id[i] > gone
		}' > "$INDEX.new" && mv -f "$INDEX.new" "$INDEX" || return 1
	[ -f "$INDEX.gone" ] || return 0
	while read -r old; do
		rest=${old#??}
		rm -f "$SYMBOLS/.build-id/${old%"$rest"}/$rest.debug"
	done < "$INDEX.gone"
	rm -f "$INDEX.gone"
}

# The debug information of $1 to $2, in a file of its own that is renamed
# when it is complete.  Relocations a kernel was linked with (--emit-relocs)
# are left out: nothing reads them there.
extract() {
	tmp=$2.$$.tmp
	if $OBJCOPY --only-keep-debug --compress-debug-sections=zlib \
		$( [ "$3" != kernel ] || echo '--remove-section=.rela.*' ) \
		"$1" "$tmp" && chmod 0644 "$tmp" && mv -f "$tmp" "$2"; then
		tmp=
		return 0
	fi
	rm -f "$tmp"
	tmp=
	return 1
}

store() { # file kind [name]
	[ -f "$1" ] || { warn "$1: no such file"; return 1; }
	name_of "${3:-$1}"
	look "$1" "$2"
	[ -n "$id" ] && [ "$new" != 0 ] && [ "$done" = 0 ] || return 0
	rest=${id#??}
	dir=$SYMBOLS/.build-id/${id%"$rest"}
	file=$dir/$rest.debug
	mkdir -p "$dir" || return 1
	if [ ! -f "$file" ] || [ "$new" -gt "$(worth "$file")" ]; then
		extract "$1" "$file" "$2" || {
			warn "$1: could not store the debug information"
			return 1
		}
	fi
	(
		flock 9 || exit 1
		# Another one may have dropped it in the meantime.
		[ -f "$file" ] || { mkdir -p "$dir" && extract "$1" "$file" "$2"; } ||
			exit 1
		record "$2" "$id" "$name"
	) 9>> "$SYMBOLS/.lock" || {
		warn "$1: could not write $INDEX"
		return 1
	}
}

# One readelf for all files of the tree says which have a build ID and
# something to store; those whose name and build ID the index has are done.
tree() {
	[ -d "$1" ] || { warn "$1: no such directory"; return 1; }
	dir=$(cd "$1" && pwd) || return 1
	find "$dir" -type f \( -name '*.so' -o -name '*.so.*' -o -perm -u+x \) \
		-size +0 -print0 |
	xargs -0 -r $READELF -nSW /dev/null 2>/dev/null |
	awk -v root="$root/" -v index_file="$INDEX" -v store="$SYMBOLS/.build-id/" '
		function flush(	name, stored, line) {
			name = file
			if (substr(name, 1, length(root)) == root)
				name = substr(name, length(root) + 1)
			stored = store substr(id, 1, 2) "/" substr(id, 3) ".debug"
			if (id && worth && !(last[name] == id &&
			    (getline line < stored) >= 0))
				print file
			close(stored)
			id = worth = ""
		}
		BEGIN {
			while ((getline line < index_file) > 0) {
				split(line, f, "\t")
				last[f[4]] = f[3]
			}
		}
		/^File: / { flush(); file = substr($0, 7) }
		/ \.(symtab|debug_info) / { worth = 1 }
		!id && match($0, /Build ID: [0-9a-f]+/) {
			id = substr($0, RSTART + 10, RLENGTH - 10)
		}
		END { flush() }' |
	tr '\n' '\0' |
	xargs -0 -r -n 1 -P "${LIKEOS_JOBS:-4}" "$0" --one "$2"
}

[ $# -ge 1 ] || usage
case $1 in
--strip | --keep)
	mode=$1
	shift
	status=0
	options=
	for a; do
		case $a in
		-*) options="$options $a" ;;
		*)	store "$a" user ||
				warn "warning: $a: no debug information stored"
			[ "$mode" = --strip ] || options=--strip-debug
			$STRIP $options "$a" || status=$?
			;;
		esac
	done
	exit $status
	;;
--tree)
	[ $# -ge 2 ] || usage
	tree "$2" "${3:-port}"
	;;
--one)	# KIND FILE, from tree()
	store "$3" "$2"
	;;
-*)	usage ;;
*)
	[ $# -ge 2 ] || usage
	store "$1" "$2" "${3:-$1}"
	;;
esac
