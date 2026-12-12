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

[ $fails -eq 0 ] && { printf '\033[32m\033[1mAll tests passed.\033[0m\n'; exit 0; }
printf '\033[31m%d FAILED\033[0m\n' "$fails"; exit 1
