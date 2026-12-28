#!/usr/bin/env bats
# #97: a release binary must keep the hardening its compiler adds by default.
# minimum_os_test.bats checks that CI and each release job run the script.

SCRIPT="${BATS_TEST_DIRNAME}/../../.ci/check-hardening.sh"

# Every flag is given here, so the result does not depend on this compiler's defaults.
HARDENED="-O2 -fPIE -pie -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
          -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack"

# Builds a program with the hardened flags plus the given ones, and checks it.
_check() {
    cat > "${BATS_TEST_TMPDIR}/t.c" <<'C'
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    char b[16];
    strcpy(b, argv[argc - 1]);
    return puts(b) < 0;
}
C
    # shellcheck disable=SC2086
    cc ${HARDENED} "$@" -o "${BATS_TEST_TMPDIR}/t" "${BATS_TEST_TMPDIR}/t.c"
    run bash "${SCRIPT}" "${BATS_TEST_TMPDIR}/t"
}

# Fails for the named property and for no other.
_lacks() {
    [ "$status" -eq 1 ]
    [[ "${output}" == *"check-hardening: no $1:"* ]] || false
    [ "$(grep -c '^check-hardening: no ' <<< "${output}")" -eq 1 ]
}

@test "97: a hardened binary passes" {
    _check
    [ "$status" -eq 0 ]
    [ "$(grep -c ': yes$' <<< "${output}")" -eq 6 ]
}

@test "97: a binary without one property fails and names it" {
    _check -no-pie
    _lacks "position-independent executable"
    _check -Wl,-z,norelro
    _lacks "read-only relocations"
    _check -Wl,-z,lazy
    _lacks "immediate binding"
    _check -Wl,-z,execstack
    _lacks "non-executable stack"
    _check -fno-stack-protector
    _lacks "stack protector"
    _check -U_FORTIFY_SOURCE
    _lacks "fortified libc calls"
}

@test "97: a file that is not a binary fails" {
    echo text > "${BATS_TEST_TMPDIR}/t"
    run bash "${SCRIPT}" "${BATS_TEST_TMPDIR}/t"
    [ "$status" -ne 0 ]
    run bash "${SCRIPT}"
    [ "$status" -eq 64 ]
}
