#!/bin/sh
# Host regression test for user/ed (ROADMAP3 17.2): drives the host-compiled
# editor with scripted input and compares its output / resulting file.
# Usage: ed_test.sh <path-to-host-ed>   (tests/Makefile passes bin/ed_host)
ED=${1:-bin/ed_host}
[ -x "$ED" ] || ED="$(dirname "$0")/ed_host"
T=$(mktemp -d) || exit 1
trap 'rm -rf "$T"' EXIT
cd "$T" || exit 1
fails=0
check() {   # name expected actual
    if [ "$2" = "$3" ]; then echo "  PASS: $1"
    else echo "  FAIL: $1"; printf '    expected: %s\n    actual:   %s\n' "$2" "$3"; fails=$((fails+1)); fi
}
echo "[ed]"

out=$(printf 'a\none\ntwo\nthree\n.\n,n\nQ\n' | "$ED" 2>&1)
check "append + number" "$(printf '1\tone\n2\ttwo\n3\tthree')" "$out"

printf 'one\ntwo\nthree\n' > f.txt
out=$(printf '2d\n,p\nQ\n' | "$ED" f.txt 2>&1)
check "open file, delete, print" "$(printf '14\none\nthree')" "$out"

printf 'hello world\nfoo bar\n' > f.txt
printf '1s/o/0/g\n2s/ba*r/[&]/\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "s///g and & written back" "$(printf 'hell0 w0rld\nfoo [bar]')" "$(cat f.txt)"

printf 'a\nb\nc\nd\n' > f.txt
printf '1m$\n2,3j\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "move + join" "$(printf 'b\ncd\na')" "$(cat f.txt)"

printf 'x\ny\n' > f.txt
printf '1t$\n0a\nfirst\n.\n$c\nlast\n.\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "copy, insert at 0, change" "$(printf 'first\nx\ny\nlast')" "$(cat f.txt)"

printf 'alpha\nbeta\ngamma\n' > f.txt
out=$(printf '/^b/p\n/a$/p\n?alp?p\n$=\nQ\n' | "$ED" f.txt 2>&1)
check "regex addresses" "$(printf '17\nbeta\ngamma\nalpha\n3')" "$out"

out=$(printf 'bogus\nq\n' | "$ED" 2>&1)
check "error prints ?" "?" "$out"

out=$(printf 'a\nx\n.\nq\nq\n' | "$ED" 2>&1)
check "q warns once when modified" "?" "$out"

printf 'one\n' > f.txt
printf 'r f.txt\nr f.txt\nw g.txt\nq\n' | "$ED" >/dev/null 2>&1
check "r reads files in, w writes" "$(printf 'one\none')" "$(cat g.txt)"

# -- Gap 8 ----------------------------------------------------------------------
printf 'one\ntwo\n' > f.txt
printf 'a\nthree\n.\nwq\n' | "$ED" f.txt >/dev/null 2>&1
check "wq writes the file and quits (no file named q)" "$(printf 'one\ntwo\nthree') q:$([ -e q ] && echo yes || echo no)" "$(cat f.txt) q:$([ -e q ] && echo yes || echo no)"
out=$(printf 'a\nx\n.\nwq\n,p\n' | "$ED" w2.txt 2>&1); rm -f w2.txt
check "wq really quits (later commands are not run)" "$(printf 'w2.txt: no such file\n2')" "$out"

out=$(printf 'a\nx\n\003\n,p\nQ\n' | "$ED" 2>&1)
check "Ctrl-C in text input: leaves input mode, prints ?, keeps lines" "$(printf '?\nx')" "$out"
out=$(printf 'a\nfoo\n.\n,p\003\n,p\nQ\n' | "$ED" 2>&1)
check "Ctrl-C at the prompt: command abandoned, buffer kept" "$(printf '?\nfoo')" "$out"

printf 'ax\nb\naxe\nc\n' > f.txt
printf 'g/x/d\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "g/re/d" "$(printf 'b\nc')" "$(cat f.txt)"
printf 'ax\nb\naxe\nc\n' > f.txt
out=$(printf 'g/x/n\nQ\n' | "$ED" f.txt 2>&1)
check "g/re/n prints the matching lines" "$(printf '11\n1\tax\n3\taxe')" "$out"
printf 'ax\nb\naxe\nc\n' > f.txt
printf 'v/x/d\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "v/re/d keeps only matching lines" "$(printf 'ax\naxe')" "$(cat f.txt)"
printf 'a\nb\nc\n' > f.txt
printf 'g/^/m0\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "g/^/m0 reverses the buffer" "$(printf 'c\nb\na')" "$(cat f.txt)"
printf 'a1\nb1\na2\n' > f.txt
printf 'g/a/s/$/!/\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "g with s (lines changed while marked)" "$(printf 'a1!\nb1\na2!')" "$(cat f.txt)"
printf 'a\nb\n' > f.txt
out=$(printf 'g/zzz/d\nQ\n' | "$ED" f.txt 2>&1)
check "g with no match is an error" "$(printf '4\n?')" "$out"
out=$(printf '2,3g/x/p\nQ\n' | "$ED" f.txt 2>&1)
check "g honours an address range" "$(printf '4\n?')" "$out"
printf 'x1\nx2\nx3\n' > f.txt
printf '2,3g/x/d\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "2,3g/re/d only touches the range" "x1" "$(cat f.txt)"

printf 'one\ntwo\nthree\n' > f.txt
printf '2d\nu\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "u undoes a delete" "$(printf 'one\ntwo\nthree')" "$(cat f.txt)"
printf '1s/one/ONE/\nu\nu\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "u twice redoes" "$(printf 'ONE\ntwo\nthree')" "$(cat f.txt)"
printf 'one\ntwo\nthree\n' > f.txt
printf 'g/o/d\nu\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "u undoes a whole g command" "$(printf 'one\ntwo\nthree')" "$(cat f.txt)"
printf 'a\nb\n' > f.txt
out=$(printf 'u\nQ\n' | "$ED" f.txt 2>&1)
check "u with nothing to undo is an error" "$(printf '4\n?')" "$out"
printf 'a\nb\n' > f.txt
printf '1d\n1s/zzz/y/\nu\nw\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "a failed command does not replace the undo state" "$(printf 'a\nb')" "$(cat f.txt)"

printf 'a\nb\nc\nd\n' > f.txt
out=$(printf '2ka\n4kb\n'"'"'a,'"'"'bp\nQ\n' | "$ED" f.txt 2>&1)
check "k marks and 'x addresses" "$(printf '8\nb\nc\nd')" "$out"
out=$(printf "'zp\nQ\n" | "$ED" f.txt 2>&1)
check "unset mark is an error" "$(printf '8\n?')" "$out"

printf '1\n2\n3\n4\n5\n' > f.txt
out=$(printf '2z2\nz\nQ\n' | "$ED" f.txt 2>&1)
check "z prints a window" "$(printf '10\n2\n3\n4\n5')" "$out"

out=$(printf 'a\nx\n.\n!echo hi\nQ\n' | "$ED" 2>&1)
check "! runs a command" "$(printf 'hi\n!')" "$out"

# a long line survives intact (no splitting at 1023 bytes)
long=$(awk 'BEGIN{for(i=0;i<3000;i++) printf "x"}')
printf '%s\nshort\n' "$long" > f.txt
printf '1s/x$/y/\nw g.txt\nq\n' | "$ED" f.txt >/dev/null 2>&1
check "a 3000-byte line is read, edited and written whole" "$(printf '%s\nshort' "$(echo "$long" | sed 's/x$/y/')")" "$(cat g.txt)"
check "line count unchanged" "2" "$(wc -l < g.txt | tr -d ' ')"
printf 'a\n' > f.txt
printf 's/a/%s/\nw g.txt\nq\n' "$(awk 'BEGIN{for(i=0;i<5000;i++) printf "z"}')" | "$ED" f.txt >/dev/null 2>&1
check "s///: a result over 2 KB is not truncated" "5001" "$(wc -c < g.txt | tr -d ' ')"

[ $fails -eq 0 ] && { printf '\033[32m\033[1mAll tests passed.\033[0m\n'; exit 0; }
printf '\033[31m%d FAILED\033[0m\n' "$fails"; exit 1
