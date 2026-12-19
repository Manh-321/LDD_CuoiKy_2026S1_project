#!/usr/bin/env bash
set -u

STRESS_SEC=60
BUGGY_MODE=0

for arg in "$@"; do
    case "$arg" in
        --quick) STRESS_SEC=5 ;;
        --buggy) BUGGY_MODE=1; STRESS_SEC=5 ;;
        *) echo "Usage: sudo $0 [--quick | --buggy]"; exit 2 ;;
    esac
done

if [[ $EUID -ne 0 ]]; then
    echo "Vui long chay bang quyen root (sudo $0)"
    exit 1
fi

CPUS=$(nproc)
echo "=== Platform Info ==="
echo "Kernel : $(uname -r)"
echo "Arch   : $(uname -m)"
echo "CPUs   : $CPUS"
if [[ "$CPUS" -lt 2 ]]; then
    echo "[WARN] Khong nen kiem thu tren may ao 1 CPU (yeu cau >= 2 CPU)."
fi

rmmod sbpipe 2>/dev/null || true

echo "=== Building ==="
if [[ "$BUGGY_MODE" -eq 1 ]]; then
    echo "[MODE] Bien dich ban bo lock (SBPIPE_BUG_NOLOCK)..."
    make clean >/dev/null && make buggy && make test || exit 1
else
    make clean >/dev/null && make && make test || exit 1
fi

DMESG_BEFORE=$(dmesg | wc -l)

echo "=== Loading sbpipe.ko (default capacity=4096) ==="
insmod ./sbpipe.ko || exit 1
sleep 0.2

OVERALL_RC=0

if [[ "$BUGGY_MODE" -eq 1 ]]; then
    echo "=== Running Stress Test on BUGGY driver ==="
    if timeout "$((STRESS_SEC + 15))" ./tests/test_sbpipe -c 4096 -d "$STRESS_SEC" -s; then
        echo "[UNEXPECTED] Ban loi khong fail trong ${STRESS_SEC}s — hay tang thoi gian!"
        OVERALL_RC=1
    else
        RC=$?
        echo "[EXPECTED] Bo test da phat hien loi dong thoi (rc=$RC)!"
        OVERALL_RC=0
    fi
    rmmod sbpipe || true
    exit "$OVERALL_RC"
fi

# Chay TC01-TC13 & TC15 voi capacity=4096
./tests/test_sbpipe -c 4096 -d "$STRESS_SEC" || OVERALL_RC=1

# TC14: rmmod khi dang mo file phai bi tu choi; dong het thi go sach
echo "[RUN ] TC14: rmmod refused while open, clean unload after close"
exec 3<>/dev/sbpipe0
if rmmod sbpipe 2>/dev/null; then
    exec 3>&-
    echo "[FAIL] TC14: rmmod thanh cong du van con fd dang mo!"
    OVERALL_RC=1
else
    exec 3>&-
    if rmmod sbpipe; then
        if [[ -e /dev/sbpipe0 || -e /dev/sbpipe1 ]]; then
            echo "[FAIL] TC14: node /dev/sbpipe* van ton tai sau rmmod!"
            OVERALL_RC=1
        else
            echo "[PASS] TC14"
        fi
    else
        echo "[FAIL] TC14: khong the rmmod sau khi dong het fd!"
        OVERALL_RC=1
    fi
fi

# TC02b: tham so module capacity=512
echo "[RUN ] TC02b: Module parameter capacity=512"
TC02B_RC=0
if insmod ./sbpipe.ko capacity=512; then
    sleep 0.2
    ./tests/test_sbpipe -c 512 -d 3 || TC02B_RC=1
    rmmod sbpipe || TC02B_RC=1
else
    TC02B_RC=1
fi
if [[ "$TC02B_RC" -eq 0 ]]; then
    echo "[PASS] TC02b"
else
    echo "[FAIL] TC02b"
    OVERALL_RC=1
fi

# TC16: kiem tra dmesg khong co Oops / BUG / WARNING
echo "[RUN ] TC16: Check dmesg for Oops / BUG / WARNING"
DMESG_NEW=$(dmesg | tail -n +"$((DMESG_BEFORE + 1))")
echo "--- dmesg delta ---"
echo "$DMESG_NEW"
echo "-------------------"

if echo "$DMESG_NEW" | grep -Eqi "Oops|BUG:|WARNING:|Call Trace|KCSAN|sleeping function called from invalid context"; then
    echo "[FAIL] TC16: Phat hien canh bao/loi kernel trong dmesg!"
    OVERALL_RC=1
else
    echo "[PASS] TC16"
fi

if [[ "$OVERALL_RC" -eq 0 ]]; then
    echo "=== ALL TESTS PASSED (exit 0) ==="
else
    echo "=== SOME TESTS FAILED (exit 1) ==="
fi
exit "$OVERALL_RC"
