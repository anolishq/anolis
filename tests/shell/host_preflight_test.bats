#!/usr/bin/env bats
# Tests for the host preflight (anolis#318): before anything starts, install.sh
# runs every binary and each provider's --check-host as the service user, prints
# what providers report, and fails on unmet requirements unless
# --allow-unmet-host. Source install.sh (main() guarded); runuser is stubbed to
# run the command as the current user, and the "binaries" are small scripts. No
# root, network or systemd.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    source "${INSTALL_SH}"
    set +u
    PREFIX="${BATS_TEST_TMPDIR}/prefix"
    mkdir -p "${PREFIX}/bin" "${PREFIX}/config"
    # runuser -u <user> -- <cmd...>: record the user, run the command as us.
    runuser() {
        echo "$2" >> "${BATS_TEST_TMPDIR}/runuser.log"
        shift 3
        "$@"
    }
    _fake_bin anolis-runtime 'echo "anolis-runtime 0.1.43"'
}

# _fake_bin <name> <body> — an executable script under ${PREFIX}/bin.
_fake_bin() {
    printf '#!/usr/bin/env bash\n%s\n' "$2" > "${PREFIX}/bin/$1"
    chmod +x "${PREFIX}/bin/$1"
}

# _provider <name> <check-host stdout> <check-host exit> — a provider that
# answers --version and --check-host.
_provider() {
    _fake_bin "anolis-provider-$1" "case \"\$1\" in
  --version) echo 1.0.0 ;;
  --check-host) printf '%s\n' '$2'; exit $3 ;;
esac"
}

# _runtime_yaml <id>... — a rendered runtime.yaml naming each provider with a
# flow-style args list, as install.sh's config render produces.
_runtime_yaml() {
    {
        echo "runtime:"
        echo "  name: test"
        echo "providers:"
        for id in "$@"; do
            echo "  - id: ${id}0"
            echo "    command: ${PREFIX}/bin/anolis-provider-${id}"
            echo "    args: [\"--config\", \"${PREFIX}/config/${id}.yaml\"]"
            echo "    timeout_ms: 5000"
        done
        echo "http:"
        echo "  port: 8080"
    } > "${PREFIX}/config/runtime.yaml"
}

MET='{"check_host_version":1,"requirements":[{"id":"i2c.bus_present","status":"met","detail":"/dev/i2c-1 exists"}]}'
UNMET='{"check_host_version":1,"requirements":[{"id":"i2c.bus_access","status":"unmet","detail":"anolis cannot open /dev/i2c-1 read-write (group '"'"'i2c'"'"', mode 0660)","remedy":"add anolis to group '"'"'i2c'"'"'"}]}'

# ---------------------------------------------------------------------------
# _runtime_providers
# ---------------------------------------------------------------------------

@test "_runtime_providers: one line per provider with its command and --config" {
    _runtime_yaml bread ezo
    run _runtime_providers "${PREFIX}/config/runtime.yaml"
    [ "$status" -eq 0 ]
    [ "${lines[0]}" = "bread0	${PREFIX}/bin/anolis-provider-bread	${PREFIX}/config/bread.yaml" ]
    [ "${lines[1]}" = "ezo0	${PREFIX}/bin/anolis-provider-ezo	${PREFIX}/config/ezo.yaml" ]
    [ "${#lines[@]}" -eq 2 ]
}

@test "_runtime_providers: reads a block-style args list" {
    printf 'providers:\n  - id: sim0\n    command: /opt/anolis/bin/anolis-provider-sim\n    args:\n      - --config\n      - "/opt/anolis/config/sim.yaml"\n    timeout_ms: 5000\n' > "${PREFIX}/config/runtime.yaml"
    run _runtime_providers "${PREFIX}/config/runtime.yaml"
    [ "${lines[0]}" = "sim0	/opt/anolis/bin/anolis-provider-sim	/opt/anolis/config/sim.yaml" ]
}

@test "_runtime_providers: same answer under mawk and gawk" {
    _runtime_yaml bread ezo
    local want got bin
    want=$(_runtime_providers "${PREFIX}/config/runtime.yaml")
    for bin in mawk gawk; do
        command -v "${bin}" >/dev/null || continue
        got=$(awk() { command "${bin}" "$@"; }; _runtime_providers "${PREFIX}/config/runtime.yaml")
        [ "${got}" = "${want}" ]
    done
}

# ---------------------------------------------------------------------------
# phase_host_preflight
# ---------------------------------------------------------------------------

@test "preflight: met requirements pass, run as the service user" {
    _provider bread "${MET}" 0
    _runtime_yaml bread
    run phase_host_preflight
    [ "$status" -eq 0 ]
    [[ "${output}" == *"bread0: host requirements met"* ]]
    # Every run went through runuser as anolis.
    ! grep -qv '^anolis$' "${BATS_TEST_TMPDIR}/runuser.log"
}

@test "preflight: unmet requirements fail and print the provider's detail and fix" {
    _provider bread "${UNMET}" 1
    _runtime_yaml bread
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" == *"bread0: host requirements unmet"* ]]
    [[ "${output}" == *"i2c.bus_access (unmet)"* ]]
    [[ "${output}" == *"add anolis to group"* ]]
    [[ "${output}" == *"--allow-unmet-host"* ]]
}

@test "preflight: --allow-unmet-host continues past unmet requirements" {
    _provider bread "${UNMET}" 1
    _runtime_yaml bread
    ALLOW_UNMET_HOST=1
    run phase_host_preflight
    [ "$status" -eq 0 ]
    [[ "${output}" == *"continuing (--allow-unmet-host)"* ]]
}

@test "preflight: exit 2 with no JSON is no answer: shown with its stderr, skipped" {
    # The profile lets a provider exit 2 with empty stdout on a config it cannot
    # read, which looks the same as an argparse-style unknown flag; like the
    # conformance harness, the preflight does not fail on it, but shows stderr.
    _fake_bin anolis-provider-bread 'case "$1" in
  --version) echo 1.0.0 ;;
  --check-host) echo "Invalid config: hardware.bogus: unknown key" >&2; exit 2 ;;
esac'
    _runtime_yaml bread
    run phase_host_preflight
    [ "$status" -eq 0 ]
    [[ "${output}" == *"bread0: --check-host gave no answer (exit 2)"* ]]
    [[ "${output}" == *"hardware.bogus: unknown key"* ]]
}

@test "preflight: exit 2 with an envelope fails, even with --allow-unmet-host" {
    _provider bread '{"check_host_version":1,"requirements":[]}' 2
    _runtime_yaml bread
    ALLOW_UNMET_HOST=1
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" == *"could not evaluate"* ]]
}

@test "preflight: a provider that predates --check-host is skipped, not failed" {
    # bread <= 0.4.0 rejects an unknown flag with its usage text on stdout.
    _fake_bin anolis-provider-bread 'case "$1" in
  --version) echo 0.4.0 ;;
  *) printf "Usage:\n  anolis-provider-bread --version\n"; exit 1 ;;
esac'
    _runtime_yaml bread
    run phase_host_preflight
    [ "$status" -eq 0 ]
    [[ "${output}" == *"bread0: --check-host gave no answer (exit 1)"* ]]
}

@test "preflight: a provider binary that cannot run fails, even with --allow-unmet-host" {
    # What a too-old glibc looks like: the loader refuses before main().
    _fake_bin anolis-provider-bread 'echo "anolis-provider-bread: /lib/aarch64-linux-gnu/libc.so.6: version \`GLIBC_2.38'"'"' not found" >&2; exit 1'
    _runtime_yaml bread
    ALLOW_UNMET_HOST=1
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" == *"bread0:"*"cannot run on this host"* ]]
    [[ "${output}" == *"GLIBC_2.38"* ]]
}

@test "preflight: a runtime binary that cannot run fails" {
    _fake_bin anolis-runtime 'echo "version GLIBC_2.38 not found" >&2; exit 1'
    _provider bread "${MET}" 0
    _runtime_yaml bread
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" == *"anolis-runtime cannot run on this host"* ]]
}

# #743: the installer's own reader passes some configs that yaml-cpp cannot
# parse, so the runtime that was just installed says whether it can load the file.
# It records the token it was given, its arguments, and who runs it.
_checking_runtime() {  # <exit status of --check-config> <what it prints>
    _fake_bin anolis-runtime "case \"\$1\" in
  --version) echo 'anolis-runtime 0.19.0' ;;
  --check-config) echo \"token=\${ANOLIS_API_TOKEN:-none} as=\${RUN_AS:-nobody} args=\$*\" > '${BATS_TEST_TMPDIR}/checked'
    printf '%s\n' '$2' >&2; exit $1 ;;
esac"
}

# The tokens come from a file of the test's, not /etc/anolis.
_with_env_file() {
    printf '%s\n' "$@" > "${BATS_TEST_TMPDIR}/runtime.env"
    eval "$(declare -f _export_runtime_tokens | sed '1s/.*/_read_tokens ()/')"
    _export_runtime_tokens() { _read_tokens "${BATS_TEST_TMPDIR}/runtime.env"; }
    runuser() { local user="$2"; shift 3; RUN_AS="${user}" "$@"; }
}

@test "743: a config the runtime cannot load fails the install, with the reason and the file to fix" {
    _provider bread "${MET}" 0
    _runtime_yaml bread
    _checking_runtime 1 "ERROR: yaml-cpp: error at line 4, column 5: end of map not found"
    for ALLOW_UNMET_HOST in 0 1; do
        run phase_host_preflight
        [ "$status" -ne 0 ]
        [[ "${output}" == *"cannot load ${PREFIX}/config/runtime.yaml"* ]]
        [[ "${output}" == *"line 4, column 5"* ]]
        [[ "${output}" == *"a little higher than the line named"* ]]
        [[ "${output}" == *"one this machine already had"* ]]
    done
    RUNTIME_CONFIG_NEW=1 RESOLVED_VARIANT_SRC=/b/projects/rig/config/anolis-runtime.manual.yaml
    run phase_host_preflight
    [[ "${output}" == *"the project's anolis-runtime.manual.yaml; fix it there"* ]]
}

@test "1096: a refusal that names a line says the installer may have moved it" {
    _provider bread "${MET}" 0
    _runtime_yaml bread
    _checking_runtime 1 "ERROR: the YAML merge key << in polling (line 14) is not supported"
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" == *"in polling (line 14)"* ]] || false
    [[ "${output}" == *"a little higher than the line named"* ]] || false

    _checking_runtime 1 "ERROR: http.port must be between 1 and 65535"
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" != *"a little higher than the line named"* ]] || false
}

@test "743: nothing of the config's text is shown, as a token can be on any line" {
    local form n
    for form in 'auth_token: s3cret' $'auth_token:\n    "s3cret" x' $'auth_token: |\n        \n      s3cret'; do
        _runtime_yaml
        printf '  %s\n' "${form}" >> "${PREFIX}/config/runtime.yaml"
        for ((n = 1; n <= $(wc -l < "${PREFIX}/config/runtime.yaml"); n++)); do
            _checking_runtime 1 "ERROR: yaml-cpp: error at line ${n}, column 5: x"
            run phase_host_preflight
            [ "$status" -ne 0 ]
            [[ "${output}" != *"s3cret"* ]]
        done
    done
}

@test "743: a behaviour tree that does not load is not blamed on runtime.yaml" {
    _runtime_yaml
    _checking_runtime 1 "ERROR: automation.behavior_tree: failed to parse automation definition: Error at line 3: -> Node not recognized: Nope"
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" == *"Node not recognized: Nope"* ]]
    [[ "${output}" != *"fix it"* ]]
    [[ "${output}" != *"line named"* ]]
}

@test "205: a refused automation.behavior_tree_path is blamed on runtime.yaml, not the tree" {
    _runtime_yaml
    _checking_runtime 1 "ERROR: automation.behavior_tree_path is no longer accepted; use automation.behavior_tree"
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" == *"use automation.behavior_tree"* ]]
    [[ "${output}" == *"fix it in ${PREFIX}/config/runtime.yaml"* ]]
}

# With errexit on, as in an install: run turns it off.
@test "743: a refusal that names no error still says what it printed, and its exit status" {
    _runtime_yaml
    local said
    for said in "Unknown argument: --check-config" ""; do
        _checking_runtime 3 "${said}"
        run bash -c "export ANOLIS_INSTALL_SH_NO_MAIN=1; source '${INSTALL_SH}'; set -euo pipefail
            $(declare -f runuser); BATS_TEST_TMPDIR='${BATS_TEST_TMPDIR}' PREFIX='${PREFIX}'; phase_host_preflight"
        [ "$status" -ne 0 ]
        [[ "${output}" == *"${said:-it printed nothing}"* ]]
        [[ "${output}" == *"--check-config exited 3"* ]]
        [[ "${output}" == *"host preflight failed"* ]]
    done
}

@test "743: the check gets the API token in its environment, as the service user, and nothing after it does" {
    _runtime_yaml bread
    _checking_runtime 0 "Config valid"
    _fake_bin anolis-provider-bread "echo \"provider=\${ANOLIS_API_TOKEN:-none}\" >> '${BATS_TEST_TMPDIR}/provider'; [ \"\$1\" = --version ] || printf '%s\n' '${MET}'"
    _with_env_file 'ANOLIS_API_TOKEN=abc123' 'PREFIX=/nowhere' 'UID=7'
    run phase_host_preflight
    [ "$status" -eq 0 ]
    [[ "${output}" == *"loads ${PREFIX}/config/runtime.yaml"* ]]
    [ "$(cat "${BATS_TEST_TMPDIR}/checked")" = "token=abc123 as=anolis args=--check-config ${PREFIX}/config/runtime.yaml" ]
    [ "$(sort -u "${BATS_TEST_TMPDIR}/provider")" = "provider=none" ]
    [[ "${output}" != *abc123* ]]
}

@test "743: a runtime that cannot run is not asked about the config too" {
    _runtime_yaml
    _fake_bin anolis-runtime 'exit 126'
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" != *"cannot load"* ]]
}

@test "743: the tokens are read as data, not run" {
    local f="${BATS_TEST_TMPDIR}/runtime.env" ran="${BATS_TEST_TMPDIR}/ran"
    printf '%s\n' '# a comment' 'ANOLIS_API_TOKEN="abc $(touch '"${ran}"') =="' "INFLUXDB_TOKEN='s'" 'touch '"${ran}" > "${f}"
    (
        _export_runtime_tokens "${f}"
        [ "${ANOLIS_API_TOKEN}" = 'abc $(touch '"${ran}"') ==' ]
        bash -c '[ "$INFLUXDB_TOKEN" = s ]'
    )
    [ ! -e "${ran}" ]
    _export_runtime_tokens "${BATS_TEST_TMPDIR}/none"  # no file yet is no error
}

@test "preflight: every provider is checked, and one unmet fails the install" {
    _provider bread "${MET}" 0
    _provider ezo "${UNMET}" 1
    _runtime_yaml bread ezo
    run phase_host_preflight
    [ "$status" -ne 0 ]
    [[ "${output}" == *"bread0: host requirements met"* ]]
    [[ "${output}" == *"ezo0: host requirements unmet"* ]]
}

# ---------------------------------------------------------------------------
# CLI surface
# ---------------------------------------------------------------------------

@test "--allow-unmet-host is parsed and documented" {
    parse_args --allow-unmet-host
    [ "${ALLOW_UNMET_HOST}" -eq 1 ]
    run show_help
    [[ "${output}" == *"--allow-unmet-host"* ]]
}

@test "dry run lists the host preflight and no I2C steps" {
    run bash "${BATS_TEST_DIRNAME}/helpers/run_as_root.sh" "${INSTALL_SH}" --dry-run --local "${BATS_TEST_TMPDIR}"
    [ "$status" -eq 0 ]
    [[ "${output}" == *"host preflight"* ]]
    [[ "${output}" != *"I2C"* ]]
    [[ "${output}" != *"i2c-tools"* ]]
}
