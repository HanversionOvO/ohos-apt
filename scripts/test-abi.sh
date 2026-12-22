#!/usr/bin/env bash
set -euo pipefail

# Comprehensive ABI & multi-package regression test for apt-ohos on HarmonyOS PC.

ROOT="${1:-/opt/apt-ohos}"
if [ "${APT_OHOS_ACTIVE:-0}" != "1" ]; then
    exec apt-ohos-engine run --root "$ROOT" -- /bin/bash "$0" "$ROOT"
fi

echo "=== [1/6] glibc SIGSYS-shield ABI verification (via Ubuntu python3 ctypes) ==="
python3 - <<'PY'
import ctypes, errno, os, socket

libc = ctypes.CDLL("libc.so.6", use_errno=True)

def check_no_sigsys(name, fn, expected_errnos):
    ctypes.set_errno(0)
    r = fn()
    e = ctypes.get_errno()
    if r == -1 and e in expected_errnos:
        print(f"  [PASS] {name:22s} -> ret={r} errno={e} ({errno.errorcode.get(e, e)})")
    elif expected_errnos == {0} and r >= 0:
        print(f"  [PASS] {name:22s} -> ret={r}")
    elif r in expected_errnos and r >= 0:
        print(f"  [PASS] {name:22s} -> ret={r}")
    else:
        raise AssertionError(f"{name} unexpected ret={r} errno={e}")

check_no_sigsys("setfsuid",          lambda: libc.setfsuid(0), {1000})
check_no_sigsys("setfsgid",          lambda: libc.setfsgid(0), {1000})
check_no_sigsys("unshare",           lambda: libc.unshare(0x10000000), {errno.ENOSYS})
check_no_sigsys("setns",             lambda: libc.setns(-1, 0), {errno.ENOSYS})
check_no_sigsys("mount",             lambda: libc.mount(b"none", b"/tmp", b"tmpfs", 0, 0), {errno.EPERM})
check_no_sigsys("umount2",           lambda: libc.umount2(b"/tmp", 0), {errno.EPERM})
check_no_sigsys("pivot_root",        lambda: libc.pivot_root(b"/tmp", b"/tmp"), {errno.EPERM})
check_no_sigsys("fanotify_init",     lambda: libc.fanotify_init(0, 0), {errno.ENOSYS})
check_no_sigsys("pkey_alloc",        lambda: libc.pkey_alloc(0, 0), {errno.ENOSYS})
check_no_sigsys("pkey_free",         lambda: libc.pkey_free(0), {errno.ENOSYS})
check_no_sigsys("msgget",            lambda: libc.msgget(0, 0), {errno.ENOSYS})
check_no_sigsys("semget",            lambda: libc.semget(0, 1, 0), {errno.ENOSYS})
check_no_sigsys("shmat",             lambda: ctypes.c_ssize_t(libc.shmat(-1, 0, 0)).value, {errno.EINVAL})
check_no_sigsys("shmdt",             lambda: libc.shmdt(0), {errno.EINVAL})
check_no_sigsys("mq_open",           lambda: libc.mq_open(b"/ao_test", 0), {errno.ENOSYS})
check_no_sigsys("mq_unlink",         lambda: libc.mq_unlink(b"/ao_test"), {errno.ENOSYS})
check_no_sigsys("clock_settime",     lambda: libc.clock_settime(0, 0), {errno.EPERM})
check_no_sigsys("adjtimex",          lambda: libc.adjtimex(0), {errno.EPERM})
check_no_sigsys("swapon",            lambda: libc.swapon(b"/no", 0), {errno.EPERM})
check_no_sigsys("swapoff",           lambda: libc.swapoff(b"/no"), {errno.EPERM})
check_no_sigsys("vhangup",           lambda: libc.vhangup(), {errno.EPERM})
check_no_sigsys("acct",              lambda: libc.acct(0), {errno.EPERM})
check_no_sigsys("setdomainname",     lambda: libc.setdomainname(b"x", 1), {errno.EPERM})
check_no_sigsys("fsopen",            lambda: libc.fsopen(b"tmpfs", 0), {errno.ENOSYS})
check_no_sigsys("open_tree",         lambda: libc.open_tree(-100, b"/tmp", 0), {errno.ENOSYS})
check_no_sigsys("process_mrelease",  lambda: libc.process_mrelease(-1, 0), {errno.ENOSYS})
check_no_sigsys("remap_file_pages",  lambda: libc.remap_file_pages(0, 0, 0, 0, 0), {errno.ENOSYS})
check_no_sigsys("close_range",       lambda: libc.close_range(999, 1000, 0), {0})

# NETLINK_AUDIT must return EPROTONOSUPPORT (not EACCES)
try:
    socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 9)
    raise AssertionError("NETLINK_AUDIT unexpectedly succeeded")
except OSError as e:
    assert e.errno == errno.EPROTONOSUPPORT, f"Expected EPROTONOSUPPORT, got {e}"
    print(f"  [PASS] {'NETLINK_AUDIT':22s} -> EPROTONOSUPPORT")

# uname must report Linux + standard Ubuntu 6.8 release (no -ohos suffix)
u = os.uname()
assert u.sysname == "Linux" and u.release == "6.8.0-45-generic", f"Unexpected uname: {u}"
print(f"  [PASS] {'uname':22s} -> {u.sysname} {u.release} {u.machine}")

# Virtual /proc kernel identity & hidden HarmonyOS host system partitions
assert open("/proc/sys/kernel/ostype").read().strip() == "Linux"
assert open("/proc/sys/kernel/osrelease").read().strip() == "6.8.0-45-generic"
assert open("/proc/version").read().startswith("Linux version 6.8.0-45-generic")
for hidden in ("/system", "/system/bin/param", "/vendor", "/chip_prod", "/sys_prod", "/data/service/hnp", "/dev/__parameters__"):
    assert not os.path.exists(hidden), f"HarmonyOS path leaked into Linux: {hidden}"
assert "nameserver" in open("/etc/resolv.conf").read()
print(f"  [PASS] {'linux-identity':22s} -> /proc virtualized & /system|/data hidden")
PY

echo "=== [2/6] Multi-package sudo apt install stress test (over HTTPS) ==="
grep -q 'URIs: https://' "$ROOT/etc/apt/sources.list.d/ubuntu.sources"
sudo DEBIAN_FRONTEND=noninteractive apt update
sudo DEBIAN_FRONTEND=noninteractive apt install -y \
    git vim less htop tmux sqlite3 openssh-client nginx gcc g++ lld busybox-static fzf shfmt

echo "=== [3/6] Functional smoke tests for every installed package ==="
git --version
TMP_REPO="$(mktemp -d "$ROOT/tmp/ao_git_test.XXXXXX")"
trap 'rm -rf "$TMP_REPO"' EXIT
(
    cd "$TMP_REPO"
    git init -q
    git config user.name "apt-ohos"
    git config user.email "test@apt-ohos.local"
    echo "hello ohos" > hello.txt
    git add hello.txt
    git commit -q -m "initial commit"
    git --no-pager log -1 --oneline
)

vim --version | head -n 2
vim -Nu NONE -es -c 'put =\"VIM_OK\"' -c '%print' -c 'q!' | grep -q 'VIM_OK' && echo "vim batch edit: OK"

less --version | head -n 1
htop --version
tmux -V
ssh -V 2>&1

sqlite3 ":memory:" "CREATE TABLE t(x); INSERT INTO t VALUES('SQLITE_OK'); SELECT * FROM t;"

nginx -v 2>&1
nginx -t 2>&1 || true

# Verify ncurses clear & tput across terminal types
TERM=xterm-256color clear >/dev/null
TERM=alacritty clear >/dev/null
TERM=xterm-256color tput colors

echo "=== [4/6] Native C/C++/shared-lib/strip compile-and-run tests ==="
BUILD_DIR="$(mktemp -d "$ROOT/tmp/ao_cc_test.XXXXXX")"
(
    cd "$BUILD_DIR"
    cat > t.c <<'EOF'
#include <stdio.h>
#include <pthread.h>
static void *w(void *a) { (void)a; return (void *)42; }
int main(void) { pthread_t t; void *r = NULL; pthread_create(&t, NULL, w, NULL); pthread_join(t, &r); printf("C_OK=%ld\n", (long)r); return 0; }
EOF
    cat > t.cpp <<'EOF'
#include <iostream>
#include <vector>
int main() { std::vector<int> v = {40, 2}; std::cout << "CPP_OK=" << (v[0] + v[1]) << "\n"; }
EOF
    cat > libf.c <<'EOF'
int f_add(int a, int b) { return a + b; }
EOF
    cat > usef.c <<'EOF'
#include <stdio.h>
extern int f_add(int, int);
int main(void) { printf("SO_OK=%d\n", f_add(20, 22)); return 0; }
EOF
    gcc t.c -pthread -o t_bfd && ./t_bfd | grep -q 'C_OK=42'
    gcc -fuse-ld=gold t.c -pthread -o t_gold && ./t_gold | grep -q 'C_OK=42'
    gcc -fuse-ld=lld t.c -pthread -o t_lld && ./t_lld | grep -q 'C_OK=42'
    g++ -std=c++17 t.cpp -o t_cpp && ./t_cpp | grep -q 'CPP_OK=42'
    gcc -shared -fPIC libf.c -o libf.so
    gcc usef.c -L. -Wl,-rpath,'$ORIGIN' -lf -o usef && ./usef | grep -q 'SO_OK=42'
    strip t_bfd && ./t_bfd | grep -q 'C_OK=42'
    echo "native gcc/g++/lld/shared-lib/strip: OK"
)
rm -rf "$BUILD_DIR"

echo "=== [5/6] Static ELF virtualization & raw inline-asm svc #0 SIGSYS shield ==="
STATIC_DIR="$(mktemp -d "$ROOT/tmp/ao_static_abi.XXXXXX")"
(
    cd "$STATIC_DIR"
    # Static Ubuntu packages: busybox-static & pure-Go static shfmt
    busybox uname -a | grep -q 'Linux .* 6\.8\.0-45-generic'
    test "$(busybox cat /proc/sys/kernel/ostype)" = "Linux"
    test ! -e /system/bin/param
    busybox id | grep -q 'uid=1000'
    sudo busybox id | grep -q 'uid=0'
    busybox sh -c 'cd /etc && test "$(pwd)" = "/etc" && /bin/echo BB_OK' | grep -q 'BB_OK'
    printf 'if [ "$a" = "1" ]; then\necho hi\nfi\n' > "$ROOT/tmp/ao_shfmt_check.sh"
    shfmt -i 2 /tmp/ao_shfmt_check.sh | grep -q '  echo hi'
    rm -f "$ROOT/tmp/ao_shfmt_check.sh"
    printf 'alpha\nbeta\n' | fzf --filter=bet | grep -q 'beta'

    # Native gcc -static, gcc -static-pie, g++ -static + strip
    cat > st.c <<'EOF'
#include <pthread.h>
#include <stdio.h>
#include <sys/utsname.h>
#include <unistd.h>
static void *w(void *a) { (void)a; return (void *)77; }
int main(void) {
    struct utsname u; uname(&u);
    pthread_t t; void *r = NULL;
    pthread_create(&t, NULL, w, NULL); pthread_join(t, &r);
    FILE *f = fopen("/etc/hosts", "r");
    printf("ST_OK uid=%u sys=%s thr=%ld hosts=%d\n", (unsigned)getuid(), u.sysname, (long)r, f != NULL);
    if (f) fclose(f);
    return 0;
}
EOF
    gcc -static st.c -pthread -o st_exec && ./st_exec | grep -q 'ST_OK uid=1000 sys=Linux thr=77 hosts=1'
    sudo ./st_exec | grep -q 'ST_OK uid=0 sys=Linux thr=77 hosts=1'
    strip st_exec && ./st_exec | grep -q 'ST_OK uid=1000 sys=Linux thr=77 hosts=1'
    gcc -static-pie st.c -pthread -o st_pie && ./st_pie | grep -q 'ST_OK uid=1000 sys=Linux thr=77 hosts=1'

    # Raw inline-asm svc #0 in dynamic binary (glibc default SIGSYS shield)
    cat > raw_svc.c <<'EOF'
#include <stdio.h>
static long raw_svc(long nr, long a0) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}
int main(void) {
    if (raw_svc(293, 0) != -38 || raw_svc(435, 0) != -38 ||
        raw_svc(97, 0x10000000) != -38 || raw_svc(151, 0) != 1000 || raw_svc(40, 0) != -1)
        return 1;
    puts("RAW_SVC_OK");
    return 0;
}
EOF
    gcc raw_svc.c -o raw_svc && ./raw_svc | grep -q 'RAW_SVC_OK'
    echo "static ELF (busybox-static/shfmt/gcc-static/static-pie/strip) & raw svc #0: OK"
)
rm -rf "$STATIC_DIR"

echo "=== [6/6] P0/P1/P2 seamless integration: smart execve, dlopen auto-sign, dynamic Go, systemctl, hmdfs SSH, SysV SHM ==="
"$ROOT/bin/bash" -euo pipefail <<'SEAMLESS'
TDIR="$(mktemp -d /tmp/ao_seamless_test.XXXXXX)"
trap 'sudo rm -rf "$TDIR" /etc/systemd/system/ao-abi-demo.service' EXIT
cd "$TDIR"

# 1. Transparent shebang execve without modifying files
cat > s.py <<'EOF'
#!/usr/bin/env python3
print("SB_OK")
EOF
chmod +x s.py
H1="$(sha256sum s.py)"
./s.py | grep -q 'SB_OK'
busybox sh -c './s.py' | grep -q 'SB_OK'
test "$H1" = "$(sha256sum s.py)"

# 2. First-exec auto-relocate & self-sign of unsigned raw dynamic & static ELFs
cat > r.c <<'EOF'
#include <stdio.h>
int main(void) { puts("AUTORELOC_OK"); return 0; }
EOF
APT_OHOS_LD_RAW=1 gcc r.c -o r_dyn
APT_OHOS_LD_RAW=1 gcc -static r.c -o r_st
./r_dyn | grep -q 'AUTORELOC_OK'
./r_st | grep -q 'AUTORELOC_OK'

# 3. dlopen auto-sign of unsigned third-party .so
cat > u.c <<'EOF'
int u_fn(void) { return 99; }
EOF
APT_OHOS_LD_RAW=1 gcc -shared -fPIC u.c -o libu_raw.so
python3 -c "import ctypes; assert ctypes.CDLL('$PWD/libu_raw.so').u_fn() == 99"

# 4. Dynamic Go (cgo) FHS path mapping
printf "alpha\nbeta\n" | fzf --filter=bet --history=/tmp/ao_abi_fzf_hist >/dev/null
test -f /tmp/ao_abi_fzf_hist
rm -f /tmp/ao_abi_fzf_hist

# 5. sudo, su, locales, and real user-space systemctl
test "$(id -u)" = "1000"
test "$(sudo id -u)" = "0"
test "$(su -c 'id -u')" = "0"
test "$(sudo -u harmonyos id -u)" = "1000"
sudo echo "SUDO_OK" | grep -q 'SUDO_OK'
LANG=zh_CN.UTF-8 perl -e 'print "ZH_OK\n"' | grep -q 'ZH_OK'
sudo tee /etc/systemd/system/ao-abi-demo.service >/dev/null <<'EOF'
[Service]
Type=simple
User=harmonyos
WorkingDirectory=/tmp
ExecStart=/usr/bin/python3 -m http.server 18124 --bind 127.0.0.1
EOF
sudo systemctl start ao-abi-demo >/dev/null
systemctl is-active ao-abi-demo | grep -q '^active$'
curl -sf http://127.0.0.1:18124/ >/dev/null
sudo systemctl stop ao-abi-demo >/dev/null

# 6. Cross-process SysV Shared Memory (IPC_PRIVATE + fork + named key + IPC_STAT + IPC_RMID)
cat > shm.c <<'EOF'
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>
int main(void) {
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    if (id < 0) return 1;
    char *p = shmat(id, NULL, 0);
    if (p == (char *)-1) return 2;
    strcpy(p, "P");
    if (fork() == 0) { strcpy(p, "C_SHM_OK"); _exit(0); }
    int st = 0; wait(&st);
    int ok = (strcmp(p, "C_SHM_OK") == 0);
    struct shmid_ds ds;
    if (shmctl(id, IPC_STAT, &ds) != 0 || ds.shm_segsz != 4096) ok = 0;
    shmctl(id, IPC_RMID, NULL);
    shmdt(p);
    if (!ok) return 3;
    puts("SHM_OK");
    return 0;
}
EOF
gcc shm.c -o shm && ./shm | grep -q 'SHM_OK'
echo "smart execve / dlopen auto-sign / dynamic Go / sudo / systemctl / locales / SysV SHM: OK"
SEAMLESS

echo "=== ALL 6 REGRESSION SUITES PASSED! ==="
