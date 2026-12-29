#!/usr/bin/env bats
# Unit tests for do_stage() in tools/install.sh — build an offline bundle from a
# local config. These source install.sh (main() is guarded) and call do_stage
# with _stage_fetch mocked, so no network/root is needed. The fixture project
# declares providers "foo"/"bar" (not the real bread/ezo) to prove --stage is
# generic over whatever the machine-profile declares — nothing is hardcoded.

INSTALL_SH="${BATS_TEST_DIRNAME}/../../tools/install.sh"
PROJECT="${BATS_TEST_DIRNAME}/fixtures/stage-project"

setup() {
    export ANOLIS_INSTALL_SH_NO_MAIN=1
    source "${INSTALL_SH}"
    set +u  # errexit+pipefail stay on so a non-final assertion fails the test (anolishq/anolis#207)

    STAGE_DIR=""
    PROJECT_DIR="${PROJECT}"
    TARGET_ARCH="x86_64"
    PREFIX="/opt/anolis"
    GITHUB_TOKEN=""
    OUT="$(mktemp -d)"
    # Every fixture copy a test makes goes under here, so teardown removes it
    # whether or not the test reached its own cleanup.
    FIXTURES="$(mktemp -d)"

    # Mock the release download: fabricate tarballs with the expected bin/ layout.
    _stage_fetch() {
        local asset="$3" dir="$4" t
        case "${asset}" in
            install.sh)
                printf '#!/bin/bash\n' > "${dir}/install.sh" ;;
            anolis-provider-*-linux-*.tar.gz)
                local name
                name=$(printf '%s' "${asset}" | sed -E 's/^anolis-provider-([a-z0-9-]+)-.*/\1/')
                t=$(mktemp -d); mkdir -p "${t}/bin"; printf 'bin' > "${t}/bin/anolis-provider-${name}"
                tar -czf "${dir}/${asset}" -C "${t}" bin; rm -rf "${t}" ;;
            anolis-*-linux-*.tar.gz)
                t=$(mktemp -d); mkdir -p "${t}/bin"; printf 'bin' > "${t}/bin/anolis-runtime"
                tar -czf "${dir}/${asset}" -C "${t}" bin; rm -rf "${t}" ;;
        esac
    }
}

teardown() {
    rm -rf "${OUT:-}" "${STAGE_TMP:-}" "${FIXTURES:-}"
}

@test "--stage requires --project" {
    STAGE_DIR="${OUT}"; PROJECT_DIR=""
    run do_stage
    [ "$status" -ne 0 ]
    [[ "$output" == *"--project"* ]]
}

@test "--stage fails on missing machine-profile.yaml" {
    STAGE_DIR="${OUT}"; PROJECT_DIR="$(mktemp -d)"
    run do_stage
    [ "$status" -ne 0 ]
    [[ "$output" == *"machine-profile.yaml"* ]]
}

@test "--stage builds a bundle generic over the profile's providers (foo/bar)" {
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]

    local bundle="${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz"
    [ -f "${bundle}" ]

    local x; x="$(mktemp -d)"
    tar -xzf "${bundle}" -C "${x}" --strip-components=1

    # Binaries for BOTH declared providers — proves generic, no hardcoding.
    [ -f "${x}/bin/anolis-runtime" ]
    [ -f "${x}/bin/anolis-provider-foo" ]
    [ -f "${x}/bin/anolis-provider-bar" ]

    # Bundle layout install.sh --local consumes.
    [ -f "${x}/config/runtime.yaml" ]
    # Each provider config ships once, under projects/, where the rendered
    # runtime config points; config/providers/ was never read (#515).
    [ ! -e "${x}/config/providers" ]
    [ -f "${x}/projects/stage-project/config/provider-foo.yaml" ]
    [ -f "${x}/projects/stage-project/config/provider-bar.yaml" ]
    [ -f "${x}/systemd/anolis-runtime.service" ]
    [ -f "${x}/manifest.json" ]
    [ -f "${x}/checksums.sha256" ]
    [ -f "${x}/install.sh" ]

    # Render: dev-relative → production absolute. The bind: bind_render_test.bats.
    grep -q "/opt/anolis/bin/anolis-provider-foo" "${x}/config/runtime.yaml"

    # Manifest carries both providers.
    grep -q '"foo"' "${x}/manifest.json"
    grep -q '"bar"' "${x}/manifest.json"

    # Checksums verify.
    ( cd "${x}" && sha256sum -c checksums.sha256 >/dev/null )

    rm -rf "${x}"
}

# --- #928: the same project and pins give the same bytes ----------------------

@test "928: two stages of one project are identical, whoever makes them and when" {
    local one="${OUT}/one" two="${OUT}/two" copy
    # Names whose order depends on the locale.
    copy="$(_copy_fixture)"; mkdir -p "${copy}/behaviors"
    : > "${copy}/behaviors/b.xml"; : > "${copy}/behaviors/B.xml"; : > "${copy}/behaviors/_a.xml"; : > "${copy}/behaviors/a-b.xml"
    PROJECT_DIR="${copy}"
    ( umask 022; export LC_ALL=C TZ=UTC; STAGE_DIR="${one}"; do_stage > /dev/null )
    # Another machine: other modes, times, locale and tool options, and a temp
    # dir whose entries inherit its group.
    find "${copy}" -type f -exec chmod 700 {} + -exec touch -d '2001-02-03' {} +
    mkdir "${OUT}/tmp"; chmod g+s "${OUT}/tmp"
    ( umask 077; export GZIP=-9 TAR_OPTIONS=--exclude=tree.xml TMPDIR="${OUT}/tmp" TZ=Asia/Tokyo; LC_ALL=$(locale -a | grep -iE '^en_US\.utf-?8$' | head -1); export LC_ALL="${LC_ALL:-C}"
      STAGE_DIR="${two}"; do_stage > /dev/null )
    cmp "${one}/anolis-stage-project-9.9.9-x86_64.tar.gz" "${two}/anolis-stage-project-9.9.9-x86_64.tar.gz"
    cmp "${one}"/*.sha256 "${two}"/*.sha256
}

@test "928: a bundle records no user, and one time for every entry" {
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    local t="${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz" list
    list=$(TZ=UTC tar --numeric-owner -tvzf "${t}")
    [ "$(awk '{print $2}' <<< "${list}" | sort -u)" = "0/0" ]
    [ "$(awk '{print $4, $5}' <<< "${list}" | sort -u)" = "1980-01-01 00:00" ]
    # No user or group name either, which tar would show instead of the numbers.
    [ "$(python3 -c 'import sys, tarfile; print(sorted({(m.uname, m.gname) for m in tarfile.open(sys.argv[1])}))' "${t}")" = "[('', '')]" ]
    # gzip's own header holds no time (bytes 4 to 7) and no name (flag 8 of byte 3).
    [ "$(od -An -tu1 -j3 -N5 "${t}" | tr -s ' ')" = " 0 0 0 0 0" ]
    SOURCE_DATE_EPOCH=1700000000
    run do_stage
    [ "$(TZ=UTC tar -tvzf "${t}" | awk '{print $4, $5}' | sort -u)" = "2023-11-14 22:13" ]
}

@test "928: the entries of a bundle are in one order, whatever order the directory has" {
    local copy n; copy="$(_copy_fixture)"; mkdir -p "${copy}/behaviors"
    for n in $(seq 1 40 | shuf --random-source=/dev/zero); do : > "${copy}/behaviors/order ${n}.xml"; done
    PROJECT_DIR="${copy}"; STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    tar -tzf "${OUT}"/*.tar.gz | grep '/behaviors/order ' > "${OUT}/list"
    [ "$(wc -l < "${OUT}/list")" -eq 40 ]
    LC_ALL=C sort -c "${OUT}/list"
    # Everything is under the name that the printed commands use.
    [ "$(tar -tzf "${OUT}"/*.tar.gz | cut -d/ -f1 | sort -u)" = "anolis-stage-project-9.9.9-x86_64" ]
    mkdir "${OUT}/x"; tar -xzf "${OUT}"/*.tar.gz -C "${OUT}/x" --strip-components=1
    ( cd "${OUT}/x" && sha256sum --quiet -c checksums.sha256 )
    [ "$(wc -l < "${OUT}/x/checksums.sha256")" -eq "$(find "${OUT}/x" -type f ! -name checksums.sha256 | wc -l)" ]
}

@test "928: a pack that fails keeps the tarball of an earlier run, and leaves no other" {
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    local t="${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz" before tool
    before=$(sha256sum < "${t}")
    mkdir "${BATS_TEST_TMPDIR}/fail"
    for tool in tar gzip; do
        rm -f "${BATS_TEST_TMPDIR}"/fail/*
        printf '#!/bin/sh\n[ "$1" = --version ] && echo "tar (GNU tar) 1"\ncase "$*" in --create*|-n) printf x; exit 2 ;; esac\nexec /usr/bin/env -i PATH=/usr/bin:/bin %s "$@"\n' "${tool}" > "${BATS_TEST_TMPDIR}/fail/${tool}"
        chmod +x "${BATS_TEST_TMPDIR}/fail/${tool}"
        PATH="${BATS_TEST_TMPDIR}/fail:${PATH}" run do_stage
        [ "$status" -ne 0 ]
        [[ "${output}" == *"could not write"* ]]
        [ "$(sha256sum < "${t}")" = "${before}" ]
        [ "$(ls -A "${OUT}" | wc -l)" -eq 2 ]
    done
}

@test "928: what packing needs is checked before anything is downloaded" {
    STAGE_DIR="${OUT}"
    _stage_fetch() { echo DOWNLOADED; }
    for SOURCE_DATE_EPOCH in abc "1 day" 1e9 1.5 -1; do
        run do_stage
        [ "$status" -ne 0 ]
        [[ "${output}" == *"SOURCE_DATE_EPOCH is '${SOURCE_DATE_EPOCH}'"* ]]
        [[ "${output}" != *DOWNLOADED* ]]
    done
    unset SOURCE_DATE_EPOCH
    tar() { echo "BusyBox v1.36"; }
    run do_stage
    unset -f tar
    [ "$status" -ne 0 ]
    [[ "${output}" == *"needs GNU tar"* ]]
    [[ "${output}" != *DOWNLOADED* ]]
    command() { [[ "$2" != gzip ]] && builtin command "$@"; }
    run do_stage
    unset -f command
    [ "$status" -ne 0 ]
    [[ "${output}" == *"needs gzip"* ]]
    [[ "${output}" != *DOWNLOADED* ]]
}

@test "928: an unpacked bundle can be read and run by others, whatever the project's modes" {
    local copy x; copy="$(_copy_fixture)"; x="$(mktemp -d -p "${FIXTURES}")"
    find "${copy}" -type f -exec chmod 700 {} +
    PROJECT_DIR="${copy}"; STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    ( umask 022; tar -xzf "${OUT}"/*.tar.gz -C "${x}" --strip-components=1 )
    [ "$(stat -c %a "${x}/install.sh")" = 755 ]
    [ "$(stat -c %a "${x}/bin/anolis-runtime")" = 755 ]
    [ "$(stat -c %a "${x}/config/runtime.yaml")" = 644 ]
    [ "$(stat -c %a "${x}/projects/stage-project/machine-profile.yaml")" = 644 ]
    [ "$(stat -c %a "${x}/projects")" = 755 ]
}

# Copy the fixture project into a writable temp dir so a test can mutate it.
# Keeps the "stage-project" basename so the produced bundle name is stable
# (the profile is derived from the project dir's basename).
_copy_fixture() {
    local d; d="$(mktemp -d "${FIXTURES}/copy.XXXXXX")/stage-project"
    cp -r "${PROJECT}" "${d}"
    printf '%s' "${d}"
}

# --- #223: consume components.optional.telemetry_export pin -------------------

@test "#223 stage bakes the profile telemetry_export pin into manifest.json" {
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    local x; x="$(mktemp -d)"
    tar -xzf "${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz" -C "${x}" --strip-components=1
    grep -q '"telemetry_export"' "${x}/manifest.json"
    grep -q '"0.9.9"' "${x}/manifest.json"
    ( cd "${x}" && sha256sum -c checksums.sha256 >/dev/null )
    rm -rf "${x}"
}

@test "#223 profile pin beats an explicit env override at assemble time" {
    export TELEMETRY_EXPORT_VERSION=8.8.8
    TELEMETRY_EXPORT_VERSION_ENV=8.8.8
    # Call assemble_bundle directly (not via run) so the global is observable.
    assemble_bundle "${OUT}/b" x86_64
    [ "${ASSEMBLED_TELEMETRY_EXPORT_PIN}" = "0.9.9" ]
    grep -q '"0.9.9"' "${OUT}/b/manifest.json"
    ! grep -q '"8.8.8"' "${OUT}/b/manifest.json"
}

@test "#223 no optional pin → no telemetry_export block in manifest" {
    PROJECT_DIR="$(_copy_fixture)"
    # Drop the whole optional: block.
    sed -i '/^  optional:/,/version: "0.9.9"/d' "${PROJECT_DIR}/machine-profile.yaml"
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    local x; x="$(mktemp -d)"
    tar -xzf "${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz" -C "${x}" --strip-components=1
    ! grep -q '"telemetry_export"' "${x}/manifest.json"
    rm -rf "${x}" "${PROJECT_DIR}"
}

# --- #222: record the staged prefix in the manifest --------------------------

@test "#222 manifest records the staged prefix (default)" {
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    local x; x="$(mktemp -d)"
    tar -xzf "${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz" -C "${x}" --strip-components=1
    grep -q '"prefix": "/opt/anolis"' "${x}/manifest.json"
    rm -rf "${x}"
}

@test "#222 manifest + render reflect a custom staged prefix" {
    PREFIX="/usr/local/anolis"
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    local x; x="$(mktemp -d)"
    tar -xzf "${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz" -C "${x}" --strip-components=1
    grep -q '"prefix": "/usr/local/anolis"' "${x}/manifest.json"
    grep -q "/usr/local/anolis/bin/anolis-provider-foo" "${x}/config/runtime.yaml"
    rm -rf "${x}"
}

# --- #226: cross-validate configured providers against pinned ----------------

@test "#226 a config referencing an unpinned provider fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    # Point bar's command at an unpinned provider 'baz'.
    sed -i 's#anolis-provider-bar#anolis-provider-baz#g' \
        "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -ne 0 ]
    [[ "$output" == *"baz"* ]]
    [[ "$output" == *"components.providers"* ]]
    [ ! -f "${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz" ]
    rm -rf "${PROJECT_DIR}"
}

@test "#226 an unpinned reference in a non-manual variant also fails" {
    PROJECT_DIR="$(_copy_fixture)"
    sed -i 's#anolis-provider-bar#anolis-provider-baz#g' \
        "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml"
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -ne 0 ]
    [[ "$output" == *"baz"* ]]
    rm -rf "${PROJECT_DIR}"
}

@test "#226 a non-provider-shaped command fails closed" {
    PROJECT_DIR="$(_copy_fixture)"
    # Replace bar's command with something the rewrite never maps to a bundled bin.
    sed -i 's#command: .*anolis-provider-bar#command: /usr/bin/env#' \
        "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -ne 0 ]
    rm -rf "${PROJECT_DIR}"
}

@test "#226 a pinned-but-unreferenced provider warns, not fails" {
    PROJECT_DIR="$(_copy_fixture)"
    # Add a third pinned provider 'qux' under components.providers that no config
    # references (write a fresh profile so indentation is unambiguous).
    cat > "${PROJECT_DIR}/machine-profile.yaml" <<'YAML'
runtime_profiles:
  manual: config/anolis-runtime.manual.yaml
  telemetry: config/anolis-runtime.telemetry.yaml
components:
  runtime:
    repo: anolishq/anolis
    version: "9.9.9"
  providers:
    foo:
      repo: anolishq/anolis-provider-foo
      version: "1.0.0"
    bar:
      repo: anolishq/anolis-provider-bar
      version: "2.0.0"
    qux:
      repo: anolishq/anolis-provider-qux
      version: "3.0.0"
YAML
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    [[ "$output" == *"qux"* ]]
    rm -rf "${PROJECT_DIR}"
}

# --- #1047: the files runtime_profiles names are staged like the pattern's ----

# A copy of the fixture whose runtime_profiles.<key> names <path>, with a copy of
# that key's file at config/<file>, when one is given.
_named_variant() {  # <key> <path> [<file>]
    PROJECT_DIR="$(_copy_fixture)"
    [ -z "${3:-}" ] || cp "${PROJECT_DIR}/config/anolis-runtime.$1.yaml" "${PROJECT_DIR}/config/$3"
    sed -i "s#  $1: config/.*#  $1: $2#" "${PROJECT_DIR}/machine-profile.yaml"
    grep -qxF "  $1: $2" "${PROJECT_DIR}/machine-profile.yaml"
}

# The bundle at <bundle> lets the install select <variant>, and it is <file>.
_selects() {  # <bundle> <variant> <file>
    local BUNDLE_DIR="$1" PREFIX="${OUT}/no-install" RUNTIME_VARIANT="$2"
    preflight_variant_selection || return 1
    [ "${RESOLVED_VARIANT_SRC}" = "$1/projects/stage-project/config/$3" ]
}

_refuses() {  # <text>...: staging fails and says each text, without a traceback
    local text dest
    dest="$(mktemp -d "${OUT}/refused.XXXXXX")"
    run assemble_bundle "${dest}" x86_64
    [ "$status" -ne 0 ] || { echo "staged"; return 1; }
    for text in "$@"; do
        [[ "$output" == *"${text}"* ]] || { echo "no '${text}' in: ${output}"; return 1; }
    done
    [[ "$output" != *Traceback* ]] || { echo "${output}"; return 1; }
}

@test "#1047 a manual variant outside anolis-runtime.*.yaml is shipped, and the install selects it" {
    local name b
    for name in manual-runtime.yaml anolis-runtime.manual.yml; do
        _named_variant manual "config/${name}" "${name}"
        b="${OUT}/${name}"
        run assemble_bundle "${b}" x86_64
        [ "$status" -eq 0 ] || { echo "${output}"; return 1; }
        cmp "${b}/config/runtime.yaml" "${b}/projects/stage-project/config/${name}"
        grep -q '/opt/anolis/bin/anolis-provider-bar' "${b}/config/runtime.yaml"
        _selects "${b}" "" "${name}"
        _selects "${b}" manual "${name}"
        _selects "${b}" telemetry anolis-runtime.telemetry.yaml
    done
}

@test "#1047 another variant outside the pattern is shipped rendered, and --variant selects it" {
    _named_variant telemetry config/tele.yaml tele.yaml
    printf 'http:\n  bind: 127.0.0.1\n' >> "${PROJECT_DIR}/config/tele.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    _selects "${OUT}/b" telemetry tele.yaml
    _selects "${OUT}/b" manual anolis-runtime.manual.yaml
    local shipped="${OUT}/b/projects/stage-project/config/tele.yaml"
    grep -q '/opt/anolis/bin/anolis-provider-bar' "${shipped}"
    grep -q '/opt/anolis/projects/stage-project/config/provider-bar.yaml' "${shipped}"
    grep -qx '  bind: 0.0.0.0' "${shipped}"
    grep -qF 'projects/stage-project/config/tele.yaml' "${OUT}/b/checksums.sha256"
}

@test "#1047 a config that no variant names and the pattern does not match is not shipped" {
    _named_variant telemetry config/tele.yaml tele.yaml
    cp "${PROJECT_DIR}/config/tele.yaml" "${PROJECT_DIR}/config/draft.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    [ -f "${OUT}/b/projects/stage-project/config/tele.yaml" ]
    [ ! -e "${OUT}/b/projects/stage-project/config/draft.yaml" ]
}

@test "#1047 a provider command in a named file must be pinned" {
    local key command
    for key in manual telemetry; do
        for command in ../anolis-provider-baz/build/dev-release/anolis-provider-baz /usr/bin/env; do
            _named_variant "${key}" config/named.yaml named.yaml
            sed -i "s#command: .*anolis-provider-bar#command: ${command}#" "${PROJECT_DIR}/config/named.yaml"
            _refuses "named.yaml: provider " "${command##*/}' does not resolve to a pinned provider binary"
        done
    done
}

@test "#1047 a provider that only a named file runs is not reported as unreferenced" {
    _named_variant manual config/named.yaml named.yaml
    sed -i 's#anolis-provider-bar#anolis-provider-foo#g' "${PROJECT_DIR}"/config/anolis-runtime.*.yaml
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    [[ "$output" != *"referenced by no runtime config"* ]]
    # With bar gone from it as well, the warning is there.
    sed -i 's#anolis-provider-bar#anolis-provider-foo#g' "${PROJECT_DIR}/config/named.yaml"
    run assemble_bundle "${OUT}/b2" x86_64
    [ "$status" -eq 0 ]
    [[ "$output" == *"pinned provider 'bar' is referenced by no runtime config"* ]]
}

# Point config/tele.yaml at a file outside the project.
_symlink_tele() {
    mv "${PROJECT_DIR}/config/tele.yaml" "${PROJECT_DIR%/*}/shared.yaml"
    ln -s ../../shared.yaml "${PROJECT_DIR}/config/tele.yaml"
}

@test "#1047 a token in a named file of any variant fails staging, a symlinked file too" {
    local form link
    while IFS= read -r form; do
        for link in "" yes; do
            _named_variant telemetry config/tele.yaml tele.yaml
            [ -z "${link}" ] || _symlink_tele
            printf "${form}\n" "${TOKEN}" >> "${PROJECT_DIR}/config/tele.yaml"
            _refuses "tele.yaml: " "token" || { echo "form: ${form} ${link}"; return 1; }
            [[ "$output" != *"${TOKEN}"* ]]
            ! grep -rqF -- "${TOKEN}" "${OUT}" || { echo "in the bundle: ${form} ${link}"; return 1; }
        done
    done <<'FORMS'
http:\n  auth_token: %s
# auth_token: %s
telemetry:\n  influxdb:\n    token: %s
# influx_token: %s
FORMS
}

@test "#1047 a named file that is a symlink ships as the content it points at" {
    _named_variant telemetry config/tele.yaml tele.yaml
    _symlink_tele
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    [ ! -L "${OUT}/b/projects/stage-project/config/tele.yaml" ]
    _selects "${OUT}/b" telemetry tele.yaml
}

@test "#1047 a named file that does not exist fails staging, naming the entry and the place" {
    local key path
    for key in manual telemetry; do
        for path in config/gone.yaml sub/gone.yaml /elsewhere/gone.yaml ../other/config/gone.yaml; do
            _named_variant "${key}" "${path}"
            _refuses "runtime_profiles.${key} names '${path}'" "put the file at config/gone.yaml"
        done
    done
    # One that is there, but not in config/, is where the install cannot find it.
    _named_variant telemetry runtime/tele.yaml
    mkdir "${PROJECT_DIR}/runtime"
    cp "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml" "${PROJECT_DIR}/runtime/tele.yaml"
    _refuses "runtime_profiles.telemetry names 'runtime/tele.yaml'" "put the file at config/tele.yaml"
    _named_variant telemetry config
    _refuses "runtime_profiles.telemetry names 'config'"
    _named_variant telemetry "~"
    _refuses "runtime_profiles.telemetry names no file"
}

@test "#1047 a path outside config/ stages while config/ holds a file of that name" {
    local path b
    for path in anolis-runtime.telemetry.yaml sub/anolis-runtime.telemetry.yaml \
        /elsewhere/anolis-runtime.telemetry.yaml ../other/config/anolis-runtime.telemetry.yaml; do
        _named_variant telemetry "${path}"
        b="$(mktemp -d "${OUT}/b.XXXXXX")"
        run assemble_bundle "${b}" x86_64
        [ "$status" -eq 0 ] || { echo "${path}: ${output}"; return 1; }
        _selects "${b}" telemetry anolis-runtime.telemetry.yaml
    done
}

# The install takes config/anolis-runtime.telemetry.yaml, whatever is in sub/.
@test "#1047 a named file that differs from the config/ file of the same name fails staging" {
    _named_variant telemetry sub/anolis-runtime.telemetry.yaml
    mkdir "${PROJECT_DIR}/sub"
    cp "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml" "${PROJECT_DIR}/sub/"
    # With the same content there is nothing to mistake.
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    printf '# changed\n' >> "${PROJECT_DIR}/sub/anolis-runtime.telemetry.yaml"
    _refuses "runtime_profiles.telemetry names 'sub/anolis-runtime.telemetry.yaml'" \
        "the install would use config/anolis-runtime.telemetry.yaml, which is different"
}

@test "#1047 two entries that name one file stage it once" {
    _named_variant telemetry config/named.yaml named.yaml
    sed -i 's#  manual: .*#  manual: config/named.yaml#' "${PROJECT_DIR}/machine-profile.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    _selects "${OUT}/b" manual named.yaml
    _selects "${OUT}/b" telemetry named.yaml
    [ "$(grep -c 'config/named.yaml$' "${OUT}/b/checksums.sha256")" -eq 1 ]
}

@test "#1047 a runtime config named provider-*.yaml ships as a runtime config" {
    _named_variant manual config/provider-lab.yaml provider-lab.yaml
    printf 'http:\n  bind: 127.0.0.1\n' >> "${PROJECT_DIR}/config/provider-lab.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    cmp "${OUT}/b/config/runtime.yaml" "${OUT}/b/projects/stage-project/config/provider-lab.yaml"
    grep -qx '  bind: 0.0.0.0' "${OUT}/b/config/runtime.yaml"
}

@test "#1047 a named file the install would refuse, or cannot find, fails staging" {
    _named_variant telemetry config/tele.yaml tele.yaml
    printf 'http: {port: 1}\n' >> "${PROJECT_DIR}/config/tele.yaml"
    _refuses "the install would refuse projects/stage-project/config/tele.yaml"
    _named_variant telemetry config/tele.yaml tele.yaml
    printf -- '- a\n' > "${PROJECT_DIR}/config/tele.yaml"
    _refuses "tele.yaml: not a runtime config"
    # The install's reader ends a name at a space.
    _named_variant telemetry "config/my tele.yaml" "my tele.yaml"
    _refuses "the install cannot read runtime_profiles.telemetry" "could not select variant 'telemetry'"
}

# Rewrite the fixture profile's runtime_profiles lines with a sed script.
_profile() {
    PROJECT_DIR="$(_copy_fixture)"
    sed -i -E "$1" "${PROJECT_DIR}/machine-profile.yaml"
    ! cmp -s "${PROJECT}/machine-profile.yaml" "${PROJECT_DIR}/machine-profile.yaml"
}

@test "#1047 an entry the install cannot read fails staging, and says how to write it" {
    local how
    while IFS='|' read -r variant how; do
        _profile "${how}"
        _refuses "the install cannot read runtime_profiles.${variant}, which names config/anolis-runtime." \
            "Write it as a plain line" "    ${variant}: config/anolis-runtime." || { echo "how: ${how}"; return 1; }
        [[ "${output}" != *"missing file"* ]]
    done <<'HOW'
manual|s/$/\r/
manual|s/^  (manual|telemetry):/    \1:/
manual|/^  (manual|telemetry): c/d; s%^runtime_profiles:%runtime_profiles: {manual: config/anolis-runtime.manual.yaml}%
telemetry|s/^  telemetry:/  "telemetry":/
telemetry|s/^  telemetry: /  telemetry: \&t /
telemetry|s/^  manual: /  manual: \&m /; s/^  telemetry: .*/  telemetry: *m/; s/^  manual: &m (.*)/  manual: \1/; s/^runtime_profiles:/x: \&m config\/anolis-runtime.manual.yaml\nruntime_profiles:/
telemetry|s%^  telemetry: .*%  telemetry: "../my dir/config/anolis-runtime.telemetry.yaml"%
HOW
}

@test "#1047 a name with a space whose first word is another file is refused, not mistaken for it" {
    _named_variant telemetry '"config/anolis-runtime.manual.yaml new.yaml"' "anolis-runtime.manual.yaml new.yaml"
    _refuses "the install cannot read runtime_profiles.telemetry, which names config/anolis-runtime.manual.yaml new.yaml" \
        "rename a file that has one"
}

@test "#1047 a name with a quote in it is refused, and the message says why" {
    _named_variant telemetry "config/it's.yaml" "it's.yaml"
    _refuses "the install cannot read runtime_profiles.telemetry, which names config/it's.yaml" \
        "no space or quote in the key or the path (rename a file that has one)"
}

@test "#1047 a profile the install reads as the parser does stages: quoted section, comment, YAML 1.1 key" {
    local how
    while IFS='|' read -r variant how; do
        _profile "${how}"
        local b; b="$(mktemp -d "${OUT}/b.XXXXXX")"
        run assemble_bundle "${b}" x86_64
        [ "$status" -eq 0 ] || { echo "how: ${how}: ${output}"; return 1; }
        _selects "${b}" manual anolis-runtime.manual.yaml
        _selects "${b}" "${variant}" anolis-runtime.telemetry.yaml
    done <<'HOW'
telemetry|s/^components:/"components":/
telemetry|s/^(  telemetry: .*)/\1  # note/
telemetry|s/^  telemetry: (.*)/  telemetry: '\1'/
on|s/^  telemetry:/  on:/
tele.v2|s/^  telemetry:/  tele.v2:/
telemetry|s/^(  telemetry: .*)/\1\n  <<: *b/; s/^runtime_profiles:/x: \&b\n  telemetry: config\/anolis-runtime.manual.yaml\nruntime_profiles:/
HOW
}

@test "#1047 a runtime_profiles or an entry given twice fails staging" {
    _profile 's/^(  )telemetry: .*/\1manual: config\/anolis-runtime.telemetry.yaml/'
    _refuses "sets runtime_profiles.manual more than once"
    _profile 's/^components:/runtime_profiles:\n  manual: config\/anolis-runtime.telemetry.yaml\ncomponents:/'
    _refuses "sets runtime_profiles more than once"
}

@test "#1047 a config whose name holds a newline or is not UTF-8 stages" {
    PROJECT_DIR="$(_copy_fixture)"
    local name
    for name in $'anolis-runtime.a\nb.yaml' $'anolis-runtime.\xff.yaml'; do
        cp "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml" "${PROJECT_DIR}/config/${name}"
    done
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ] || { echo "${output}"; return 1; }
    for name in $'anolis-runtime.a\nb.yaml' $'anolis-runtime.\xff.yaml'; do
        grep -q '/opt/anolis/bin/anolis-provider-bar' "${OUT}/b/projects/stage-project/config/${name}"
    done
    # Each is checked as the install would.
    printf 'http: {port: 1}\n' >> "${PROJECT_DIR}/config/${name}"
    _refuses "the install would refuse projects/stage-project/config/"
}

@test "#1047 a named file that cannot be loaded or compared is named, without its text" {
    _named_variant telemetry config/tele.yaml
    printf 'providers: {a: b}\n' > "${PROJECT_DIR}/config/tele.yaml"
    _refuses "tele.yaml: not a runtime config: providers is not a list of mappings"
    printf 'mqtt:\n  password: !vault hunter2\n' > "${PROJECT_DIR}/config/tele.yaml"
    _refuses "tele.yaml: not a runtime config: "
    [[ "${output}" != *hunter2* ]]
    printf 'mqtt:\n  password: !!int hunter2\n' > "${PROJECT_DIR}/config/tele.yaml"
    _refuses "tele.yaml: not a runtime config: "
    [[ "${output}" != *hunter2* ]]
    [ "$(id -u)" -ne 0 ] || skip "root reads every file"
    _named_variant telemetry sub/anolis-runtime.telemetry.yaml
    mkdir "${PROJECT_DIR}/sub"
    cp "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml" "${PROJECT_DIR}/sub/"
    chmod 000 "${PROJECT_DIR}/sub/anolis-runtime.telemetry.yaml"
    _refuses "cannot compare what runtime_profiles.telemetry names with config/anolis-runtime.telemetry.yaml"
}

# --- #268: the sidecar must be consumable by sha256sum -c ---------------------

@test "#268 the .sha256 sidecar verifies with sha256sum -c" {
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]

    local bundle="anolis-stage-project-9.9.9-x86_64.tar.gz"
    [ -f "${OUT}/${bundle}.sha256" ]

    # The air-gap operator's first command, run from the directory they carried
    # both files into. A bare digest fails here with "no properly formatted
    # checksum lines found".
    ( cd "${OUT}" && sha256sum -c "${bundle}.sha256" >/dev/null )
}

@test "#268 the sidecar names the bundle relatively, not by staging path" {
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]

    local bundle="anolis-stage-project-9.9.9-x86_64.tar.gz"
    # An absolute staging path would not exist on the target machine, so
    # sha256sum -c would look for the wrong file after the USB handoff. The
    # two-space separator is what rules a path out: `<digest>  /abs/…/x.tar.gz`
    # does not end in two spaces followed by the bare name.
    [[ "$(cat "${OUT}/${bundle}.sha256")" == *"  ${bundle}" ]]
}

@test "#268 --stage tells the operator how to verify" {
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -eq 0 ]
    [[ "$output" == *"sha256sum -c"* ]]
}

# --- #529: a literal http.auth_token never reaches a bundle -------------------

TOKEN="shared-literal-token-123"

# Give the fixture's <file> an http block that sets auth_token to <value>.
_set_token() {
    local file="$1" value="$2"
    printf 'http:\n  bind: 127.0.0.1\n  auth_enabled: true\n  auth_token: %s\n' "${value}" >> "${file}"
}

# Staging must fail naming <file>, point at the per-device token, never print
# the token, and leave no file holding it, in the output dir or the staging dir.
_assert_token_refused() {
    local file="$1"
    STAGE_DIR="${OUT}"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"${file}"* ]]
    [[ "$output" == *"http.auth_token"* ]]
    [[ "$output" == *"ANOLIS_API_TOKEN"* ]]
    [[ "$output" == *"runtime.env"* ]]
    [[ "$output" != *"${TOKEN}"* ]]
    ! grep -rqF -- "${TOKEN}" "${OUT}"
}

@test "#529 a literal auth_token in the manual runtime config fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    _set_token "${PROJECT_DIR}/config/anolis-runtime.manual.yaml" "\"${TOKEN}\""
    _assert_token_refused anolis-runtime.manual.yaml
    rm -rf "${PROJECT_DIR}"
}

@test "#529 a literal auth_token in another variant fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    _set_token "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml" "${TOKEN}"
    _assert_token_refused anolis-runtime.telemetry.yaml
    rm -rf "${PROJECT_DIR}"
}

@test "#529 a literal auth_token in a provider config fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    _set_token "${PROJECT_DIR}/config/provider-foo.yaml" "'${TOKEN}'"
    _assert_token_refused provider-foo.yaml
    rm -rf "${PROJECT_DIR}"
}

@test "#529 do_stage writes no bundle when a config carries a token" {
    PROJECT_DIR="$(_copy_fixture)"
    _set_token "${PROJECT_DIR}/config/anolis-runtime.manual.yaml" "\"${TOKEN}\""
    STAGE_DIR="${OUT}"
    run do_stage
    [ "$status" -ne 0 ]
    [ ! -e "${OUT}/anolis-stage-project-9.9.9-x86_64.tar.gz" ]
    ! grep -rqF -- "${TOKEN}" "${OUT}"
    rm -rf "${PROJECT_DIR}"
}

@test "#529 a config that does not parse fails staging, without quoting it" {
    PROJECT_DIR="$(_copy_fixture)"
    # An unclosed quote: the parser's own message quotes this line in full.
    printf 'http:\n  auth_token: "%s\n' "${TOKEN}" >> "${PROJECT_DIR}/config/provider-bar.yaml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"provider-bar.yaml: not valid YAML"* ]]
    [[ "$output" != *"${TOKEN}"* ]]
    ! grep -rqF -- "${TOKEN}" "${OUT}"
    rm -rf "${PROJECT_DIR}"
}

@test "#529 a quoted empty auth_token is not a token: staging succeeds" {
    local v
    for v in '""' "''"; do
        PROJECT_DIR="$(_copy_fixture)"
        _set_token "${PROJECT_DIR}/config/anolis-runtime.manual.yaml" "${v}"
        run assemble_bundle "${OUT}/staging-${#v}" x86_64
        [ "$status" -eq 0 ] || { echo "refused: ${v}"; return 1; }
        rm -rf "${PROJECT_DIR}"
    done
}

# A bundle may hold only the quoted empty string: a null value is refused too.
@test "#529 a null auth_token is refused: staging fails" {
    local v
    for v in '' '~' 'null' 'Null' '!!null'; do
        PROJECT_DIR="$(_copy_fixture)"
        _set_token "${PROJECT_DIR}/config/anolis-runtime.manual.yaml" "${v}"
        run assemble_bundle "${OUT}/staging" x86_64
        [ "$status" -ne 0 ] || { echo "staged: [${v}]"; return 1; }
        [[ "$output" == *"anolis-runtime.manual.yaml: sets http.auth_token"* ]]
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done
}

# Where PyYAML's loaded data and yaml-cpp disagree, the check goes by what
# yaml-cpp reads (tests/shell can't run yaml-cpp; each case names its reading).
@test "#529 a token PyYAML would overwrite with a later empty duplicate key fails staging" {
    # yaml-cpp reads the first auth_token; PyYAML's load keeps the last.
    PROJECT_DIR="$(_copy_fixture)"
    printf 'http:\n  auth_token: %s\n  auth_token: ""\n' "${TOKEN}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    _assert_token_refused anolis-runtime.manual.yaml
}

@test "#529 a token in the first of two http blocks fails staging" {
    # yaml-cpp reads the first http block; PyYAML's load keeps the last.
    PROJECT_DIR="$(_copy_fixture)"
    printf 'http:\n  auth_token: %s\nhttp:\n  port: 8080\n' "${TOKEN}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    _assert_token_refused anolis-runtime.manual.yaml
}

@test "#529 a token with an explicit !!null tag fails staging" {
    # PyYAML loads it as None; yaml-cpp keeps the scalar's text.
    PROJECT_DIR="$(_copy_fixture)"
    _set_token "${PROJECT_DIR}/config/anolis-runtime.manual.yaml" "!!null ${TOKEN}"
    _assert_token_refused anolis-runtime.manual.yaml
}

@test "#529 a token brought into http by a merge key fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    printf 'base: &b {auth_token: %s}\nhttp:\n  <<: *b\n' "${TOKEN}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    _assert_token_refused anolis-runtime.manual.yaml
}

@test "#529 a token in machine-profile.yaml fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    _set_token "${PROJECT_DIR}/machine-profile.yaml" "${TOKEN}"
    _assert_token_refused machine-profile.yaml
}

# The bundle's config/runtime.yaml is rendered from whatever file
# runtime_profiles.manual names, which need not match anolis-runtime.*.yaml.
@test "#529 a token in a manual variant outside anolis-runtime.*.yaml fails staging" {
    local name
    for name in manual-runtime.yaml anolis-runtime.manual.yml; do
        PROJECT_DIR="$(_copy_fixture)"
        cp "${PROJECT_DIR}/config/anolis-runtime.manual.yaml" "${PROJECT_DIR}/config/${name}"
        _set_token "${PROJECT_DIR}/config/${name}" "${TOKEN}"
        sed -i "s#manual: config/anolis-runtime.manual.yaml#manual: config/${name}#" "${PROJECT_DIR}/machine-profile.yaml"
        _assert_token_refused "${name}"
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done
}

@test "#529 a manual variant outside anolis-runtime.*.yaml that does not parse fails without quoting it" {
    PROJECT_DIR="$(_copy_fixture)"
    cp "${PROJECT_DIR}/config/anolis-runtime.manual.yaml" "${PROJECT_DIR}/config/manual-runtime.yaml"
    printf 'http:\n  auth_token: "%s\n' "${TOKEN}" >> "${PROJECT_DIR}/config/manual-runtime.yaml"
    sed -i "s#manual: config/anolis-runtime.manual.yaml#manual: config/manual-runtime.yaml#" "${PROJECT_DIR}/machine-profile.yaml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"manual-runtime.yaml: not valid YAML"* ]]
    [[ "$output" != *"${TOKEN}"* ]]
}

# A rewrite runs after the first check; it must not be able to uncover a token
# the check passed. Here, before the provider-command rewrite, `b` is one
# quoted string that hides the http block; a rewrite whose build-dir group
# crossed lines and quotes would remove its opening quote.
#
# Three things refuse these, each enough alone: the build-dir group cannot
# cross a line or a quote, so nothing is uncovered; the token check runs again
# on the rewritten text; and the token's text is refused wherever it is.
_hidden_by_quote() {
    printf 'a: ../anolis-provider-q/build/x\nb: %sy/anolis-provider-q\nhttp:\n  auth_token:%s\nc: x%s\n' "$1" "$2" "$1"
}

_assert_hidden_refused() {
    local file="$1"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"${file}: "*"auth_token"* ]] || { echo "${output}"; return 1; }
    [[ "$output" != *"${TOKEN}"* ]]
    ! grep -rqF -- "${TOKEN}" "${OUT}"
}

@test "#529 a rewrite cannot uncover a token: double quote, single quote, provider config" {
    local q
    for q in '"' "'"; do
        PROJECT_DIR="$(_copy_fixture)"
        _hidden_by_quote "${q}" " ${TOKEN}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
        _assert_hidden_refused anolis-runtime.manual.yaml || { echo "quote ${q}"; return 1; }
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done
    PROJECT_DIR="$(_copy_fixture)"
    _hidden_by_quote '"' " ${TOKEN}" >> "${PROJECT_DIR}/config/provider-foo.yaml"
    _assert_hidden_refused provider-foo.yaml
}

# A string that runs over lines, with no token in it: the rewrite leaves the
# string as it was. The install preflight cannot read an http line inside one, so
# the bundle is refused when it is made, not on the machine (#525).
@test "#529 a rewrite leaves a quoted string whole" {
    PROJECT_DIR="$(_copy_fixture)"
    printf 'a: ../anolis-provider-q/build/x\nb: "y/anolis-provider-q\nhttp:\n  port: 1\nc: x"\n' \
        >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "${output}" == *"cannot verify the http settings in config/runtime.yaml"* ]]
    grep -qx 'a: ../anolis-provider-q/build/x' "${OUT}/staging/config/runtime.yaml"
    grep -qx 'b: "y/anolis-provider-q' "${OUT}/staging/config/runtime.yaml"
}

# The bundle carries no token's text at all, whether or not the runtime would
# read it as a token.
_assert_token_text_refused() {
    local file="$1"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"${file}: names auth_token in a line other than"* ]] || { echo "${output}"; return 1; }
    [[ "$output" != *"${TOKEN}"* ]]
    ! grep -rqF -- "${TOKEN}" "${OUT}"
}

@test "#529 a token's text is refused in any form: comment, flow, BOM, odd space, behaviour, profile" {
    local form
    while IFS= read -r form; do
        PROJECT_DIR="$(_copy_fixture)"
        printf "${form}\n" "${TOKEN}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
        _assert_token_text_refused anolis-runtime.manual.yaml || { echo "form: ${form}"; return 1; }
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done <<'FORMS'
# auth_token: %s
# auth_token: "%s"
# auth_token: %s#1
http: {auth_token:%s}
http: [auth_token: %s]
\xef\xbb\xbfhttp:\n  \xef\xbb\xbfauth_token: %s
http:\n  auth_token\xc2\xa0: %s
# auth_token: ""}%s
http:\n  auth_token: ""  # was %s
# auth_token: #%s
# auth_token: '', %s
# AUTH_TOKEN: %s
# auth_token = %s
description: "set auth_token: %s"
FORMS
    PROJECT_DIR="$(_copy_fixture)"
    printf '<!-- auth_token: %s -->\n' "${TOKEN}" >> "${PROJECT_DIR}/behaviors/tree.xml"
    _assert_token_text_refused tree.xml
    rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    PROJECT_DIR="$(_copy_fixture)"
    printf '# auth_token: %s\n' "${TOKEN}" >> "${PROJECT_DIR}/machine-profile.yaml"
    _assert_token_text_refused machine-profile.yaml
}

@test "#529 only a block-style auth_token: \"\" or '' line, alone, stages" {
    local form
    # LF, CRLF and CR-only line endings all count as line ends.
    for form in 'http:\n  auth_token: ""\n' "http:\n  auth_token: ''   \n" \
        'http:\r\n  auth_token: ""\r\n' 'http:\r  auth_token: ""\r'; do
        PROJECT_DIR="$(_copy_fixture)"
        printf -- "${form}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
        run assemble_bundle "${OUT}/staging" x86_64
        [ "$status" -eq 0 ] || { echo "refused: ${form}"; echo "${output}"; return 1; }
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done
    # A longer key that ends in auth_token is not the token.
    PROJECT_DIR="$(_copy_fixture)"
    printf 'mqtt_auth_token: x\n' >> "${PROJECT_DIR}/config/provider-foo.yaml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -eq 0 ]
}

@test "#529 a longer key that starts with auth_token is not the token; auth_token itself still is" {
    local key
    for key in auth_token_file auth_tokens AUTH_TOKEN_PATH auth_token1; do
        PROJECT_DIR="$(_copy_fixture)"
        printf 'http:\n  %s: /etc/anolis/token\n' "${key}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
        run assemble_bundle "${OUT}/staging" x86_64
        [ "$status" -eq 0 ] || { echo "refused: ${key}"; echo "${output}"; return 1; }
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done
    PROJECT_DIR="$(_copy_fixture)"
    printf 'http:\n  auth_token_file: /etc/anolis/token\n  auth_token: %s\n' "${TOKEN}" \
        >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    _assert_token_refused anolis-runtime.manual.yaml
}

# A project copied from this repo's example configs must not be refused for
# its comments. A behaviour gets the same line rule and nothing else, so the
# examples are staged as behaviours here.
@test "#529 the example runtime configs pass the auth_token line rule" {
    PROJECT_DIR="$(_copy_fixture)"
    cp "${BATS_TEST_DIRNAME}/../../examples/"anolis-runtime*.yaml "${PROJECT_DIR}/behaviors/"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -eq 0 ] || { echo "${output}"; return 1; }
    [ -f "${OUT}/staging/projects/stage-project/behaviors/anolis-runtime.yaml" ]
}

# Python reads text in the locale's encoding unless told otherwise. With
# LC_ALL=C and UTF-8 mode off that is ASCII, and a valid UTF-8 config would be
# refused as "not valid UTF-8".
@test "#529 a UTF-8 config stages under the C locale, and ships unchanged" {
    PROJECT_DIR="$(_copy_fixture)"
    local f
    for f in config/anolis-runtime.manual.yaml config/anolis-runtime.telemetry.yaml \
        config/provider-foo.yaml machine-profile.yaml; do
        printf '# caf\xc3\xa9\n' >> "${PROJECT_DIR}/${f}"
    done
    export LC_ALL=C PYTHONUTF8=0 PYTHONCOERCECLOCALE=0
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -eq 0 ] || { echo "${output}"; return 1; }
    grep -qx $'# caf\xc3\xa9' "${OUT}/staging/config/runtime.yaml"
    grep -qx $'# caf\xc3\xa9' "${OUT}/staging/projects/stage-project/config/provider-foo.yaml"
    grep -qx $'# caf\xc3\xa9' "${OUT}/staging/projects/stage-project/config/anolis-runtime.telemetry.yaml"
}

@test "#529 a mention of auth_token, or the flow form, is refused: write it in block style" {
    local form
    for form in '# auth_token comes from runtime.env\n' 'http: {auth_token: "", port: 8080}\n'; do
        PROJECT_DIR="$(_copy_fixture)"
        printf -- "${form}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
        run assemble_bundle "${OUT}/staging" x86_64
        [ "$status" -ne 0 ] || { echo "staged: ${form}"; return 1; }
        [[ "$output" == *"anolis-runtime.manual.yaml: names auth_token in a line other than"* ]]
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done
}

@test "#529 behaviour files need not be text; their bytes are still scanned for auth_token" {
    PROJECT_DIR="$(_copy_fixture)"
    printf '\x89PNG\r\n\x1a\n\xff\xfe\x00' > "${PROJECT_DIR}/behaviors/diagram.png"
    printf '<!-- caf\xe9 -->\n' >> "${PROJECT_DIR}/behaviors/tree.xml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -eq 0 ]
    printf '<!-- caf\xe9 auth_token: %s -->\n' "${TOKEN}" >> "${PROJECT_DIR}/behaviors/tree.xml"
    _assert_token_text_refused tree.xml
}

@test "#529 a behaviour's CRLF or CR line ends are line ends too" {
    # Behaviours are read as bytes, so their line ends are not translated.
    PROJECT_DIR="$(_copy_fixture)"
    printf '<x/>\r\nauth_token: ""\r\n' > "${PROJECT_DIR}/behaviors/a.txt"
    printf "<x/>\rauth_token: ''\r" > "${PROJECT_DIR}/behaviors/b.txt"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -eq 0 ] || { echo "${output}"; return 1; }
}

# --- #529/#694: the directory name is written into the configs ---------------

@test "#529 a project directory name outside [A-Za-z0-9._-] is refused before anything is staged" {
    local name
    for name in 'p" #' "p' #" 'my #reactor' 'a b' 'x:y'; do
        PROJECT_DIR="$(_copy_fixture_as "${name}")"
        run assemble_bundle "${OUT}/staging" x86_64
        [ "$status" -ne 0 ] || { echo "staged: ${name}"; return 1; }
        [[ "$output" == *"project directory name '${name}' has characters other than letters, digits, '.', '_' and '-'"* ]]
        [ ! -e "${OUT}/staging" ]
    done
}

# With the name check off, a quote in the name can close a string the token
# was hidden in, by a key the text check does not see (an escaped one). Only
# the check on the rendered text is left to refuse it.
@test "#529 the check on the rendered text catches what a rewrite uncovers" {
    _check_project_name() { :; }
    PROJECT_DIR="$(_copy_fixture_as "p' #")"
    sed -i 's#\.\./anolis-projects/projects/stage-project/config/#/etc/x/#' \
        "${PROJECT_DIR}/config/anolis-runtime.manual.yaml" "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml"
    printf "b: '../anolis-projects/projects/stage-project/config/provider-foo.yaml\nhttp:\n  \"auth\\\\x5ftoken\": %s\nc: x'\n" "${TOKEN}" \
        >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"anolis-runtime.manual.yaml: sets http.auth_token"* ]] || { echo "${output}"; return 1; }
    ! grep -rqF -- "${TOKEN}" "${OUT}"
}

@test "#529 a merge key that brings in its own mapping fails staging cleanly" {
    PROJECT_DIR="$(_copy_fixture)"
    printf 'http: &h\n  <<: *h\n  auth_token: ""\n' >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"anolis-runtime.manual.yaml: a merge key (<<) brings in its own mapping"* ]]
    [[ "$output" != *"Traceback"* && "$output" != *"RecursionError"* ]]
}

@test "#529 a config that is not UTF-8 fails staging cleanly, without quoting it" {
    PROJECT_DIR="$(_copy_fixture)"
    printf 'http:\n  auth_token: \xff%s\n' "${TOKEN}" >> "${PROJECT_DIR}/config/provider-foo.yaml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"provider-foo.yaml: not valid UTF-8"* ]]
    [[ "$output" != *"Traceback"* ]]
    [[ "$output" != *"${TOKEN}"* ]]
}

# --- #694: a project copied under a new name installs under that name ---------

# Copy the fixture project into a temp dir named <name>. Its paths still name
# stage-project, as a copied project's do.
_copy_fixture_as() {
    local d; d="$(mktemp -d "${FIXTURES}/copy.XXXXXX")/$1"
    cp -r "${PROJECT}" "${d}"
    printf '%s' "${d}"
}

# Every --config path in the rendered runtime configs, one per line.
_config_paths() {
    grep -ho -- '"--config", "[^"]*"' "$@" | sed 's/^"--config", "//; s/"$//' | sort -u
}

@test "#694 a project copied under a new name: provider paths point at its own directory" {
    PROJECT_DIR="$(_copy_fixture_as my-reactor)"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    local paths p
    paths=$(_config_paths "${OUT}/b/config/runtime.yaml" "${OUT}/b/projects/my-reactor/config/"anolis-runtime.*.yaml)
    [ "$(wc -l <<< "${paths}")" -eq 2 ]
    while IFS= read -r p; do
        [[ "${p}" == /opt/anolis/projects/my-reactor/config/* ]]
        # The file it names is in the bundle, where the install puts it.
        [ -f "${OUT}/b/${p#/opt/anolis/}" ]
    done <<< "${paths}"
    ! grep -rq 'projects/stage-project' "${OUT}/b/config" "${OUT}/b/projects"
    [[ "$output" == *"note: paths naming project 'stage-project' point at projects/my-reactor/"* ]]
    rm -rf "${PROJECT_DIR}"
}

# A directory name may hold `_`; a path's project name may not, so a path
# written with the directory's own name is not rewritten.
@test "#694 a directory named with _: a path must name the project in lower case, digits and -" {
    PROJECT_DIR="$(_copy_fixture_as my_reactor)"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    grep -q '/opt/anolis/projects/my_reactor/config/provider-foo.yaml' "${OUT}/b/config/runtime.yaml"
    [ -f "${OUT}/b/projects/my_reactor/config/provider-foo.yaml" ]
    sed -i 's#projects/stage-project/#projects/my_reactor/#' "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/b2" x86_64
    [ "$status" -eq 0 ]
    grep -q '\.\./anolis-projects/projects/my_reactor/config/provider-foo.yaml' "${OUT}/b2/config/runtime.yaml"
}

@test "#694 a project under its own name stages without a rename note" {
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    [[ "$output" != *"note: paths naming project"* ]]
    grep -q '/opt/anolis/projects/stage-project/config/provider-foo.yaml' "${OUT}/b/config/runtime.yaml"
}

@test "#694 a path to a file the project does not have fails staging, naming it" {
    PROJECT_DIR="$(_copy_fixture)"
    sed -i 's#config/provider-bar.yaml#config/provider-gone.yaml#' \
        "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"anolis-runtime.manual.yaml"* ]]
    [[ "$output" == *"config/provider-gone.yaml"* ]]
}

@test "#694 an unquoted flow list keeps its commas and brackets" {
    PROJECT_DIR="$(_copy_fixture_as my-reactor)"
    local old='../anolis-projects/projects/stage-project/config'
    sed -i "s#args: \[\"--config\", \"${old}/provider-foo.yaml\"\]#args: [--config, ${old}/provider-foo.yaml, --verbose]#; s#args: \[\"--config\", \"${old}/provider-bar.yaml\"\]#args: [--config, ${old}/provider-bar.yaml]#" \
        "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    grep -q 'args: \[--config, \.\./anolis-projects' "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    grep -qF 'args: [--config, /opt/anolis/projects/my-reactor/config/provider-foo.yaml, --verbose]' "${OUT}/b/config/runtime.yaml"
    grep -qF 'args: [--config, /opt/anolis/projects/my-reactor/config/provider-bar.yaml]' "${OUT}/b/config/runtime.yaml"
}

@test "#694 a behaviour tree path is rewritten and checked like a config path" {
    PROJECT_DIR="$(_copy_fixture_as my-reactor)"
    printf 'automation:\n  enabled: false\n  behavior_tree: ../anolis-projects/projects/stage-project/behaviors/tree.xml\n' \
        >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    grep -qx '  behavior_tree: /opt/anolis/projects/my-reactor/behaviors/tree.xml' "${OUT}/b/config/runtime.yaml"
    [ -f "${OUT}/b/projects/my-reactor/behaviors/tree.xml" ]
    sed -i 's#behaviors/tree.xml#behaviors/gone.xml#' "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/b2" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"behaviors/gone.xml"* ]]
}

@test "#694 a path inside a comment is rewritten but not checked" {
    PROJECT_DIR="$(_copy_fixture)"
    printf '# formerly ../anolis-projects/projects/old-name/config/notes.txt\nnote: x  # ../anolis-projects/projects/x/config/gone.yaml\n' \
        >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -eq 0 ]
    grep -qx '# formerly /opt/anolis/projects/stage-project/config/notes.txt' "${OUT}/b/config/runtime.yaml"
    # A '#' inside quotes does not start a comment: this path is still checked.
    sed -i 's%^note: x .*%note: "a # b ../anolis-projects/projects/x/config/gone.yaml"%' "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    grep -q '^note: "a # b' "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/b2" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"config/gone.yaml"* ]]
}

@test "#694 a path that climbs out of the project fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    sed -i 's#config/provider-bar.yaml#config/../../other/config/provider-bar.yaml#' \
        "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    run assemble_bundle "${OUT}/b" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"config/../../other/config/provider-bar.yaml"* ]]
}

# --- #742: a literal InfluxDB token never reaches a bundle --------------------

INFLUX_TOKEN="shared-influx-secret-123"

# Staging must fail naming <file> and <key>, point at the per-device token,
# never print the token, and leave no file holding it.
_assert_influx_refused() {
    local file="$1" key="$2"
    STAGE_DIR="${OUT}"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ] || { echo "staged"; return 1; }
    [[ "$output" == *"${file}"* ]] || { echo "${output}"; return 1; }
    [[ "$output" == *"${key}"* ]] || { echo "${output}"; return 1; }
    [[ "$output" == *"INFLUXDB_TOKEN"* ]] || { echo "${output}"; return 1; }
    [[ "$output" == *"runtime.env"* ]] || { echo "${output}"; return 1; }
    [[ "$output" != *"${INFLUX_TOKEN}"* ]]
    ! grep -rqF -- "${INFLUX_TOKEN}" "${OUT}"
}

@test "#742 a literal telemetry.influxdb.token fails staging (the issue's reproduction)" {
    PROJECT_DIR="$(_copy_fixture)"
    printf '  influxdb:\n    url: http://influx.example:8086\n    token: "%s"\n' "${INFLUX_TOKEN}" \
        >> "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml"
    _assert_influx_refused anolis-runtime.telemetry.yaml telemetry.influxdb.token
    rm -rf "${PROJECT_DIR}"
}

@test "#742 a literal flat telemetry.influx_token fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    printf 'telemetry:\n  enabled: true\n  influx_token: %s\n' "${INFLUX_TOKEN}" \
        >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    _assert_influx_refused anolis-runtime.manual.yaml telemetry.influx_token
    rm -rf "${PROJECT_DIR}"
}

@test "#742 a token brought in by a merge key fails staging" {
    PROJECT_DIR="$(_copy_fixture)"
    printf 'base: &b {token: %s}\ntelemetry:\n  influxdb:\n    <<: *b\n' "${INFLUX_TOKEN}" \
        >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
    _assert_influx_refused anolis-runtime.manual.yaml telemetry.influxdb.token
    rm -rf "${PROJECT_DIR}"
}

@test "#742 a quoted empty InfluxDB token is not a token: staging succeeds" {
    local v
    for v in '""' "''"; do
        PROJECT_DIR="$(_copy_fixture)"
        printf '  influxdb:\n    token: %s\n' "${v}" >> "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml"
        printf 'telemetry:\n  influx_token: %s\n' "${v}" >> "${PROJECT_DIR}/config/anolis-runtime.manual.yaml"
        run assemble_bundle "${OUT}/staging-${#v}" x86_64
        [ "$status" -eq 0 ] || { echo "refused: ${v}: ${output}"; return 1; }
        rm -rf "${PROJECT_DIR}"
    done
}

@test "#742 a null InfluxDB token is refused: staging fails" {
    local v
    for v in '' '~' 'null'; do
        PROJECT_DIR="$(_copy_fixture)"
        printf '  influxdb:\n    token: %s\n' "${v}" >> "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml"
        run assemble_bundle "${OUT}/staging" x86_64
        [ "$status" -ne 0 ] || { echo "staged: [${v}]"; return 1; }
        [[ "$output" == *"anolis-runtime.telemetry.yaml: sets telemetry.influxdb.token"* ]] || { echo "${output}"; return 1; }
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done
}

@test "#742 an influx_token named in a comment is refused" {
    PROJECT_DIR="$(_copy_fixture)"
    printf '# influx_token: %s\n' "${INFLUX_TOKEN}" >> "${PROJECT_DIR}/config/provider-foo.yaml"
    STAGE_DIR="${OUT}"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -ne 0 ]
    [[ "$output" == *"provider-foo.yaml: names influx_token in a line other than"* ]] || { echo "${output}"; return 1; }
    [[ "$output" != *"${INFLUX_TOKEN}"* ]]
    rm -rf "${PROJECT_DIR}"
}

@test "#742 a token key outside telemetry.influxdb is not the InfluxDB token" {
    PROJECT_DIR="$(_copy_fixture)"
    printf 'token: not-influx\n' >> "${PROJECT_DIR}/config/provider-foo.yaml"
    run assemble_bundle "${OUT}/staging" x86_64
    [ "$status" -eq 0 ] || { echo "${output}"; return 1; }
    rm -rf "${PROJECT_DIR}"
}

@test "#742 a token in either of duplicate token keys fails staging" {
    local first second
    for first in '""' "${INFLUX_TOKEN}"; do
        if [[ "${first}" == '""' ]]; then second="${INFLUX_TOKEN}"; else second='""'; fi
        PROJECT_DIR="$(_copy_fixture)"
        printf '  influxdb:\n    token: %s\n    token: %s\n' "${first}" "${second}" \
            >> "${PROJECT_DIR}/config/anolis-runtime.telemetry.yaml"
        _assert_influx_refused anolis-runtime.telemetry.yaml telemetry.influxdb.token || { echo "first ${first}"; return 1; }
        rm -rf "${PROJECT_DIR}" "${OUT}/staging"
    done
}
