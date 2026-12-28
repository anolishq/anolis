#!/usr/bin/env bash
# check-hardening.sh — fail when a release binary lacks the hardening that the
# compiler of the image that builds it turns on by default (#97).
#
#   check-hardening.sh <binary>
#
# Nothing in the build asks for these: Ubuntu's GCC adds them, and Debian's adds
# only some, so another image or compiler can drop them without a word. This
# reads what the binary has.
#
# The stack protector and _FORTIFY_SOURCE show only as functions the binary
# imports. One use anywhere in it is enough to pass, so this finds a compiler
# that stopped adding them, not one source file built without them.
#
# It sits in .ci/ for the reason check-minimum-os.sh gives.
set -euo pipefail

[[ $# -eq 1 && -f "$1" ]] || { echo "usage: $0 <binary>" >&2; exit 64; }

export LC_ALL=C
header=$(readelf --file-header --wide "$1")
segments=$(readelf --program-headers --wide "$1")
dynamic=$(readelf --dynamic --wide "$1")
imports=$(readelf --dyn-syms --wide "$1" | awk '$7 == "UND" { sub(/@.*/, "", $8); print $8 }')

failed=0
# check <what> <why it failed> <text> <pattern>
check() {
    if grep -qE "$4" <<< "$3"; then
        echo "$1: yes"
    else
        echo "check-hardening: no $1: $2" >&2
        failed=1
    fi
}

check "position-independent executable" "not linked with -pie" "${header}" '^ *Type: +DYN '
check "read-only relocations" "no GNU_RELRO segment (-Wl,-z,relro)" "${segments}" '^ *GNU_RELRO '
check "immediate binding" "not linked with -Wl,-z,now" "${dynamic}" '\((FLAGS|FLAGS_1)\).*\b(BIND_NOW|NOW)\b'
check "non-executable stack" "GNU_STACK is missing or executable" "${segments}" '^ *GNU_STACK .* RW +0x'
check "stack protector" "never calls __stack_chk_fail (-fstack-protector-strong)" "${imports}" '^__stack_chk_fail$'
check "fortified libc calls" "imports no __*_chk function (_FORTIFY_SOURCE)" "${imports}" '^__[a-z]+_chk$'
exit "${failed}"
