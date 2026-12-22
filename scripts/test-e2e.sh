#!/usr/bin/env bash
set -euo pipefail

ROOT="${1:-/opt/apt-ohos}"
if [ "${APT_OHOS_ACTIVE:-0}" != "1" ]; then
    exec apt-ohos-engine run --root "$ROOT" -- /bin/bash "$0" "$ROOT"
fi

echo "=== 1. Core runtime checks ==="
echo "which apt  : $(command -v apt)"
echo "which dpkg : $(command -v dpkg)"
echo "which bash : $(command -v bash)"
echo "HOME       : $HOME"
id
dpkg --version | head -n 2
apt --version

echo "=== 2. Virtualized FHS path check ==="
ls -la /etc/apt/sources.list.d/ubuntu.sources
cat /etc/os-release | head -n 4

echo "=== 3. apt update ==="
apt update

echo "=== 4. apt install -y tree jq file ==="
apt install -y tree jq file

echo "=== 5. Run freshly installed Linux arm64 packages ==="
tree --version
tree -L 1 /etc/apt
echo '{"platform":"HarmonyOS","apt_ohos":true}' | jq -r '.platform + " -> apt_ohos=" + (.apt_ohos|tostring)'
file /usr/bin/tree

echo "=== 6. Install a complex package with shared libs & postinst (ca-certificates + curl) ==="
apt install -y ca-certificates curl
curl --version | head -n 2

echo "=== ALL E2E TESTS PASSED! ==="
