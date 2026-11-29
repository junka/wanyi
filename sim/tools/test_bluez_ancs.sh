#!/usr/bin/env bash
# Builds wanyi_ancs in a Linux container and runs it against the mock BlueZ
# (sim/tools/mock_bluez.py) on a private D-Bus session bus. No radio needed.
#
#   sim/tools/test_bluez_ancs.sh            # docker run debian:bookworm
#
# Inside the container (or on any Linux box with gio-2.0, dbus, python3-dbus):
#   sim/tools/test_bluez_ancs.sh --here
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"

if [[ "${1:-}" != "--here" ]]; then
    exec docker run --rm -v "$ROOT":/src:ro debian:bookworm bash -c '
        set -e
        apt-get update -qq >/dev/null
        DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
            build-essential cmake pkg-config libglib2.0-dev dbus python3-dbus python3-gi >/dev/null
        /src/sim/tools/test_bluez_ancs.sh --here'
fi

BUILD="${BUILD:-/tmp/wanyi-bluez-build}"
cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Debug -DAGENT_BUILD_TESTS=OFF \
    -DAGENT_WITH_CLAUDE=OFF -DAGENT_WITH_SQLITE=OFF >/dev/null
cmake --build "$BUILD" --target wanyi_ancs -j"$(nproc)" 2>&1 | grep -E "error|warning" || true
test -x "$BUILD/wanyi_ancs"

OUT="$(mktemp)"
dbus-run-session -- bash -c "
    python3 '$ROOT/sim/tools/mock_bluez.py' & MOCK=\$!
    sleep 0.5
    '$BUILD/wanyi_ancs' --session-bus --seconds 14 > '$OUT'
    wait \$MOCK
" && mock_ok=1 || mock_ok=0
echo "---- wanyi_ancs stdout"
cat "$OUT"

fail=0
expect() {  # expect <grep pattern> <what>
    if grep -q -- "$1" "$OUT"; then echo "ok   $2"; else echo "FAIL $2"; fail=1; fi
}
reject() {
    if grep -q -- "$1" "$OUT"; then echo "FAIL $2"; fail=1; else echo "ok   $2"; fi
}
expect '"passkey":482913' "pairing went through the agent"
expect '"state":"ready"' "subscribed to ANCS"
reject '旧消息' "notifications already on the phone are not replayed"
expect '"line":"微信 张三：晚上一起吃饭吗，七点老地方见"' "WeChat message over 20-byte packets, app name fetched"
expect '"level":"off".*退订' "SMS ad dropped"
expect '"level":"alert".*验证码' "verification code alerts"
expect '"level":"ring".*"speech":"妈妈来电"' "call rings"
expect '"removed":' "call end (removed) reaches the glasses"
reject '撤回' "a notification removed before it was fetched is skipped (0xA2)"
expect '"line":"微信 李四：我到楼下了"' "after the reconnect notifications flow again"
[[ $mock_ok == 1 ]] && echo "ok   mock BlueZ checks" || { echo "FAIL mock BlueZ checks"; fail=1; }
exit $fail
