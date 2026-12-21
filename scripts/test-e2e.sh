#!/usr/bin/env bash
set -euo pipefail

ROOT="${1:-/opt/apt-ohos}"
# shellcheck disable=SC1090
source "$ROOT/env.sh"

echo "=== 1. Core runtime checks ==="
echo "which apt  : $(command -v apt)"
echo "which dpkg : $(command -v dpkg)"
echo "which bash : $(command -v bash)"
"$ROOT/usr/bin/id"
"$ROOT/usr/bin/dpkg" --version | head -n 2
"$ROOT/usr/bin/apt" --version

echo "=== 2. Virtualized FHS path check ==="
"$ROOT/usr/bin/ls" -la /etc/apt/sources.list.d/ubuntu.sources
"$ROOT/usr/bin/cat" /etc/os-release | head -n 4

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
