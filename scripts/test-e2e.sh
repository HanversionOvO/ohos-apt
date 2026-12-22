#!/usr/bin/env bash
set -euo pipefail

ROOT="${1:-/opt/apt-ohos}"
if [ "${APT_OHOS_ACTIVE:-0}" != "1" ]; then
    exec apt-ohos-engine run --root "$ROOT" -- /bin/bash "$0" "$ROOT"
fi

echo "=== 1. Core runtime checks (User Mode: harmonyos uid=1000 + sudo uid=0) ==="
echo "which apt  : $(command -v apt)"
echo "which dpkg : $(command -v dpkg)"
echo "which bash : $(command -v bash)"
echo "HOME       : $HOME"
test "$HOME" = "/home/harmonyos"
test "$(id -u)" = "1000"
test "$(id -un)" = "harmonyos"
test "$(sudo id -u)" = "0"
test "$(sudo id -un)" = "root"
id
sudo id
dpkg --version | head -n 2
apt --version

echo "=== 2. Virtualized FHS path & non-root write protection check ==="
ls -la /etc/apt/sources.list.d/ubuntu.sources
cat /etc/os-release | head -n 4
if touch /etc/ao-nonroot-denied-test 2>/dev/null; then
    echo "FAIL: non-root unexpectedly wrote to /etc" >&2
    rm -f /etc/ao-nonroot-denied-test
    exit 1
fi
echo "PASS: non-root write to /etc denied (EACCES)"

echo "=== 3. sudo apt update ==="
sudo apt update

echo "=== 4. sudo apt install -y tree jq file ==="
sudo apt install -y tree jq file

echo "=== 5. Run freshly installed Linux arm64 packages ==="
tree --version
tree -L 1 /etc/apt
echo '{"platform":"HarmonyOS","apt_ohos":true}' | jq -r '.platform + " -> apt_ohos=" + (.apt_ohos|tostring)'
file /usr/bin/tree

echo "=== 6. Install a complex package with shared libs & postinst (ca-certificates + curl) ==="
sudo apt install -y ca-certificates curl
curl --version | head -n 2

echo "=== ALL E2E TESTS PASSED! ==="
