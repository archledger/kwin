#!/bin/bash
# SPDX-FileCopyrightText: 2026 Wisbendji Fimerlus <archledger236@gmail.com>
# SPDX-License-Identifier: GPL-2.0-or-later
# The fork's qualification suites in one system's test image. DISTRO selects it (default fedora44):
# - fedora44, fedora45 (Containerfile): as the ThinkPad qualification lane builds it, Fedora with current
#   updates, the package names of the earlier KWin builder (packages-old-builder.txt) and the build
#   dependencies of Fedora's kwin source package. Packages that no longer exist are skipped and listed
#   in /skipped.txt.
# - arch, neon, nixos (Containerfile.<name>): that system's KWin build dependencies, its own KWin and the
#   run-time tools; each records what it skipped in /skipped.txt.
# - kde-master (Containerfile.kde-master): the Fedora 44 image plus the KDE master dependencies that KWin
#   master needs beyond Fedora's release (kde-master-deps.txt, pinned commits), for a port branch to the
#   next Plasma series (port/X.Y, CANDIDATES.md); its env.sh is Fedora's.
# Every image carries /etc/kwin-ci/env.sh (from env-<system>.sh here), sourced at the start of each build
# and test container: the system's own packaging build flags and configure call, and its run-time paths.
# The targets, suites, test runs and checks below are the same on every system. Each image includes its
# system's own KWin; the suites hide its scripted effects and must load the built libkwin, no other.
# The build recipe and package lists come from this trusted helper directory, never from the candidate
# source, and the package version is parsed from the candidate without executing any of its code.
# KWIN_CI_RENDER=software uses KWin's software render device over /dev/udmabuf, as on the hosted runners,
# even when the host has a render node.
set -euo pipefail
(( $# == 2 )) || { echo "usage: $0 SOURCE_DIR WORK_DIR" >&2; exit 64; }
ci=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
distro=${DISTRO:-fedora44}
case $distro in
fedora44 | fedora45) recipe=(-f "$ci/Containerfile" --build-arg "FEDORA_RELEASE=${distro#fedora}") ;;
arch | neon | nixos | kde-master) recipe=(-f "$ci/Containerfile.$distro") ;;
*) echo "unknown DISTRO '$distro' (fedora44, fedora45, arch, neon, nixos or kde-master)" >&2; exit 64 ;;
esac
# The Memcheck selection and its suppression were chosen on Fedora 44.
[ "${MEMCHECK:-0}" != 1 ] || [ "$distro" = fedora44 ] || { echo "Memcheck runs on fedora44 only" >&2; exit 64; }
case ${KWIN_CI_RENDER:-} in
'' | software) ;;
*) echo "KWIN_CI_RENDER is unset or software" >&2; exit 64 ;;
esac
src=$(cd "$1" && pwd)
mkdir -p "$2"
work=$(cd "$2" && pwd)
[ -z "$(git -C "$src" status --porcelain)" ] || { echo "source not clean" >&2; exit 1; }
# The tested tree is HEAD exactly, as a detached worktree: no untracked files, and no .git directory for KDE's
# commit-hook module (KDEGitCommitHooks) to write into, since the source is mounted read-only.
tree=$work/source
[ ! -e "$tree" ] && [ ! -L "$tree" ] || { echo "candidate worktree already exists: $tree" >&2; exit 1; }
git -C "$src" worktree add -q --detach "$tree" HEAD
trap 'git -C "$src" worktree remove "$tree" >/dev/null 2>&1 || echo "retained non-clean candidate: $tree" >&2' EXIT
version=$(python3 "$ci/upstream.py" version "$tree")
out=$work/out
bld=$work/build
mkdir -p "$out" "$bld" "$work/tmp" "$work/empty-effects"
image=localhost/kwin-fork-ci:$distro
suites='X11Window|DecorationInput|DontCrashEmptyDeco|DontCrashAuroraeDestroyDeco|Tiles|XdgShellWindow|QuickTiling|MoveResize|FractionalScaling|OutputChanges|Maximized|ScreenChanges|OffscreenQuickView|InternalWindow|TabBox|Placement|TransientPlacement|StartupDefaults|Rect|RectF|Fifo|HangDetectorShutdown|WindowThumbnailSource|LibinputConnection|TabletModeStartup'
targets="kwin kill fakedecoshadows testWaylandSurface $(tr '|' '\n' <<<"$suites" | sed 's/^/test/' | tr '\n' ' ')"
cpus=${CPUS:-4}
stage=device
fail() {
    echo "::error::stage $stage failed (logs: $out)" >&2
    printf '%s=1\n' "$stage" >>"$out/STATUS"
    exit 1
}
node=
if [ "${KWIN_CI_RENDER:-}" != software ]; then
    # A host without /dev/dri has no render node: find fails there, and under pipefail that failure
    # would end the script before the software device below.
    node=$(find /dev/dri -maxdepth 1 -name 'renderD*' -print 2>/dev/null | sort | head -n 1 || true)
fi
if [ -n "$node" ]; then
    dri=(--device="$node:$node:rw" --group-add=keep-groups)
elif [ -w /dev/udmabuf ]; then
    # No GPU: KWin's software render device (GpuManager, llvmpipe over udmabuf).
    dri=(--device=/dev/udmabuf:/dev/udmabuf:rw)
else
    echo "::error::no render node and no writable /dev/udmabuf: KWin 6.8 cannot composite" >&2
    fail
fi
printf '%s\n' "${node:-/dev/udmabuf (software)}" >"$out/render-device.txt"
printf 'device=0\n' >>"$out/STATUS"
stage=image
git -C "$src" rev-parse HEAD 'HEAD^{tree}' >"$out/source-commit.txt"
podman build --pull=newer -t "$image" "${recipe[@]}" "$ci" >"$out/image.log" 2>&1 || fail
podman image inspect "$image" --format '{{.Id}}' >"$out/image-id.txt"
for f in packages.tsv skipped.txt; do podman run --rm "$image" cat "/$f" >"$out/$f"; done
printf 'image=0\n' >>"$out/STATUS"
# shellcheck disable=SC2054 # the commas belong to the --tmpfs option value
common=(--rm --userns=keep-id --network=none --ulimit core=1:1 --cap-drop=all --security-opt=no-new-privileges --read-only
    --cpus="$cpus" --memory=12g --memory-swap=12g --tmpfs /tmp:rw,nosuid,nodev,size=1g)
# With --userns=keep-id, Podman 4 (the hosted runners') runs as the invoking user only when the image names
# no user. The neon and NixOS images name one, so their containers get the invoking user explicitly.
if [ -n "$(podman image inspect "$image" --format '{{.Config.User}}')" ]; then
    common+=(--user "$(id -u):$(id -g)")
fi
container() {
    # The image's env.sh sets the system's packaging build environment (on Fedora, the package identity
    # that its linker specs read, as in rpmbuild) and defines kwin_ci_configure.
    podman run "${common[@]}" -e TMPDIR=/scratch -e KWIN_CI_VERSION="$version" \
        -v "$tree:/source:ro,z" -v "$bld:/build:rw,z" -v "$work/tmp:/scratch:rw,z" \
        --entrypoint bash "$image" -euc '. /etc/kwin-ci/env.sh build
          '"$1"
}
run_test() {
    # The image's system KWin installs its scripted effects under /usr/share/kwin/effects (on NixOS, the
    # system profile linked as /usr/share); the empty directory hides them.
    podman run "${common[@]}" "${dri[@]}" \
        -e HOME=/tmp/home -e XDG_CONFIG_HOME=/tmp/home/config -e XDG_CACHE_HOME=/tmp/home/cache \
        -e XDG_RUNTIME_DIR=/tmp/runtime -e LD_LIBRARY_PATH=/build/bin -e QT_QPA_PLATFORM=offscreen \
        -e QSG_RHI_BACKEND=opengl -e KWIN_FORCE_SW_CURSOR=1 -v "$work/empty-effects:/usr/share/kwin/effects:ro,z" \
        -v "$tree:/source:ro,z" -v "$bld:/build:rw,z" --entrypoint bash "$image" \
        -euc 'mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR"
          chmod 700 "$XDG_RUNTIME_DIR"
          if [ ! -d /tmp/.X11-unix ]; then mkdir /tmp/.X11-unix; chmod 1777 /tmp/.X11-unix; fi
          . /etc/kwin-ci/env.sh test
          '"$1"
}
stage=configure
# A build directory records the system it was configured for and is not reused for another one. A build
# directory without the record comes from before suites.sh built systems other than fedora44. A failed
# configure can leave a cache; it is removed, so the next run configures again.
if [ ! -f "$bld/CMakeCache.txt" ]; then
    container kwin_ci_configure >"$out/configure.log" 2>&1 || { rm -f "$bld/CMakeCache.txt"; fail; }
    printf '%s\n' "$distro" >"$bld/kwin-ci-distro"
fi
configured=$(cat "$bld/kwin-ci-distro" 2>/dev/null || echo fedora44)
[ "$configured" = "$distro" ] || { echo "$bld is configured for $configured, not $distro" >&2; fail; }
printf 'configure=0\n' >>"$out/STATUS"
stage=build
container "cmake --build /build --parallel $cpus --target $targets -- -k 0" >"$out/build.log" 2>&1 || {
    grep -E "error:|FAILED:" "$out/build.log" | head -n 40 >&2
    fail
}
printf 'build=0\n' >>"$out/STATUS"
(cd "$bld/bin" && sha256sum "libkwin.so.$version" testXdgShellWindow testTiles testOffscreenQuickView testStartupDefaults testFifo testHangDetectorShutdown testWaylandSurface testWindowThumbnailSource testLibinputConnection testTabletModeStartup) >"$out/binaries.sha256"
stage=inventory
run_test "ctest --test-dir /build --show-only=json-v1 -R '^(kwin-test($suites)|kwayland-testWaylandSurface)\$'" \
    >"$out/test-inventory.json" 2>"$out/test-inventory.stderr" || fail
stage=core
rc=0
junit=$(mktemp "$bld/ci-results-XXXXXX.xml")
run_test "export LD_DEBUG=libs; ctest --test-dir /build -V --no-tests=error --timeout 300 --repeat until-pass:3 --output-junit /build/${junit##*/} -R '^(kwin-test($suites)|kwayland-testWaylandSurface)\$'" \
    >"$work/core-full.log" 2>&1 || rc=$?
cp "$junit" "$out/ctest.xml"
rm -- "$junit"
# The dynamic loader's trace is only needed for the libkwin check below; keep its init lines.
grep -vE '^[0-9]+: +[0-9]+:[[:space:]]' "$work/core-full.log" >"$out/core.log" || true
grep -E 'calling init: .*libkwin\.so' "$work/core-full.log" | sed -E 's/^[0-9]+: +[0-9]+:[[:space:]]+//' | sort | uniq -c >"$out/libkwin-init.txt" || true
rm -f "$work/core-full.log"
grep -E 'tests passed|tests failed' "$out/core.log" | tail -n 1 >"$out/summary.txt" || true
# Suites that passed only after a repeat: ctest reports the failed attempt before the passing one.
grep -E 'Test +#[0-9]+: (kwin|kwayland)-test[A-Za-z0-9]+ .*\*\*\*(Failed|Timeout|Exception)' "$out/core.log" |
    grep -oE '(kwin|kwayland)-test[A-Za-z0-9]+' | sort | uniq -c >"$out/repeats.txt" || true
(( rc == 0 )) || fail
python3 "$ci/suite_results.py" --discovery "$out/test-inventory.json" --junit "$out/ctest.xml" \
    --log "$out/core.log" --libkwin-init "$out/libkwin-init.txt" --output "$out/test-validation.json" || fail
# Every suite must have loaded the built libkwin and no other, such as the system's (/usr/lib64, /usr/lib,
# /usr/lib/x86_64-linux-gnu or a /nix/store path).
grep -q 'calling init: /build/bin/libkwin\.so' "$out/libkwin-init.txt" || { echo "built libkwin not loaded" >&2; fail; }
others=$(grep -vE 'calling init: /build/bin/libkwin\.so' "$out/libkwin-init.txt" | grep -E 'calling init: .*libkwin\.so' || true)
[ -z "$others" ] || { printf 'a libkwin other than the built one was loaded:\n%s\n' "$others" >&2; fail; }
printf 'core=0\n' >>"$out/STATUS"
if [ "${MEMCHECK:-0}" = 1 ]; then
    stage=memcheck
    status=0
    # The only documented suppression: the pinned Qt 6.11 startup over-read in
    # QObject::connect(const char*) during QApplication init (see the file's
    # header). It comes from this trusted helper directory, never candidate
    # source, so imported code cannot widen the weekly gate.
    supp=(-v "$ci/memcheck-qt611-known.supp:/ci-known.supp:ro,z")
    # Entries limited to what passes deterministically under valgrind on the hosted
    # software-rendering runner, chosen from three dispatch runs on this branch
    # (42622615853, 42627504561, 42632270739) and weekly run 49377716461: the six
    # below passed every time; testDecorationRecreationTraversal,
    # testDecorationBridgeReentry, testMaximizeRestoreRecursion and
    # testConfigureContentHandoff each failed all retry attempts on at least one
    # software-rendering run (QTest event-loop deadlines under ~30x valgrind +
    # llvmpipe; zero memory errors every time — in testConfigureContentHandoff,
    # the first cold server-side Breeze decoration composite under valgrind +
    # llvmpipe takes 5.1-7.8s, exceeding Test::waylandSync()'s 5000ms deadline,
    # while passing all 8 rows with zero memory errors under GPU-backed valgrind).
    # The excluded entries, like the fifo/tiles ones, stay covered by the
    # GPU-backed native lane and the functional CI, and must not randomly turn
    # the weekly gate red. Every attempt keeps its own log and is reported; an
    # unsuppressed memory finding is sticky and fails the gate.
    for run in "testXdgShellWindow testDecorationSettingsReentry" \
        "testXdgShellWindow testRequestedGeometryReentrantMove" \
        "testXdgShellWindow testGeometryCallbackClose" "testXdgShellWindow testGeometrySupersession" \
        "testXdgShellWindow testConfigureDiscardReentry" \
        "testHangDetectorShutdown"; do
        read -r binary function <<<"$run"
        code=0
        # Bounded retries, as for the functional suites, for intermittent QTest
        # timeouts under valgrind on the software-rendering runner. An
        # unsuppressed memory finding is sticky: memory errors can depend on
        # scheduling or heap layout, so any attempt reporting one fails the
        # entry immediately and is never retried away, and every attempt keeps
        # its own log.
        sticky=0
        for attempt in 1 2 3; do
            code=0
            log="$out/memcheck-$binary-$function-attempt$attempt.log"
            # shellcheck disable=SC2154 # dri is defined for test runs above
            podman run "${common[@]}" "${dri[@]}" "${supp[@]}" \
                -e HOME=/tmp/home -e XDG_CONFIG_HOME=/tmp/home/config -e XDG_CACHE_HOME=/tmp/home/cache \
                -e XDG_RUNTIME_DIR=/tmp/runtime -e LD_LIBRARY_PATH=/build/bin -e QT_QPA_PLATFORM=offscreen \
                -e QSG_RHI_BACKEND=opengl -e KWIN_FORCE_SW_CURSOR=1 -v "$work/empty-effects:/usr/share/kwin/effects:ro,z" \
                -v "$tree:/source:ro,z" -v "$bld:/build:rw,z" --entrypoint bash "$image" \
                -euc 'mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR" /tmp/.X11-unix
                  chmod 700 "$XDG_RUNTIME_DIR"
                  if [ ! -d /tmp/.X11-unix ]; then mkdir /tmp/.X11-unix; chmod 1777 /tmp/.X11-unix; fi
                  cd /build/bin
                  dbus-run-session valgrind --suppressions=/ci-known.supp --error-exitcode=91 --track-origins=yes --leak-check=no --num-callers=28 ./'"$binary $function" \
                >"$log" 2>&1 || code=$?
            if grep -qE 'ERROR SUMMARY: [1-9][0-9]* errors' "$log"; then
                sticky=1
            fi
            printf '%s %s attempt=%s exit=%s%s %s\n' "$binary" "$function" "$attempt" "$code" \
                "$([[ $sticky = 1 ]] && printf ' unsuppressed-memory-error')" \
                "$(grep -E 'ERROR SUMMARY' "$log" | tail -n 1 | sed -E 's/^==[0-9]+== //')" | tee -a "$out/memcheck.txt"
            (( sticky == 1 )) && break
            (( code == 0 )) && break
        done
        (( code == 0 && sticky == 0 )) || status=1
    done
    (( status == 0 )) || fail
    printf 'memcheck=0\n' >>"$out/STATUS"
fi
stage=identity
[ "$(git -C "$src" rev-parse HEAD 'HEAD^{tree}')" = "$(cat "$out/source-commit.txt")" ] || fail
[ "$(git -C "$tree" rev-parse HEAD 'HEAD^{tree}')" = "$(cat "$out/source-commit.txt")" ] || fail
[ -z "$(git -C "$tree" status --porcelain)" ] || fail
(cd "$bld/bin" && sha256sum --check "$out/binaries.sha256") >"$out/binaries-after.txt" || fail
printf 'done=0\n' >>"$out/STATUS"
