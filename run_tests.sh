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
    echo "Vui long chay script bang quyen root (sudo $0)"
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

# Gỡ module cũ nếu đang nạp
rmmod sbpipe 2>/dev/null || true

echo "=== Building ==="
if [[ "$BUGGY_MODE" -eq 1 ]]; then
    echo "[MODE] Bien dich ban CO Y BO LOCK (SBPIPE_BUG_NOLOCK)..."
    make clean >/dev/null && make buggy && make test
else
    make clean >/dev/null && make && make test
fi

# Ghi lại mốc dmesg trước khi test
DMESG_BEFORE=$(dmesg | wc -l)

echo "=== Loading sbpipe.ko (default capacity=4096) ==="
insmod ./sbpipe.ko
sleep 0.2

OVERALL_RC=0

if [[ "$BUGGY_MODE" -eq 1 ]]; then
    echo "=== Running Stress Test on BUGGY driver ==="
    if ./tests/test_sbpipe -c 4096 -d "$STRESS_SEC" -s; then
        echo "[UNEXPECTED] Ban loi khong fail trong ${STRESS_SEC}s — hay tang thoi gian!"
        OVERALL_RC=1
    else
        echo "[EXPECTED] Bo test da PHAT HIEN THANH CONG loi dong thoi tren ban bo lock!"
        OVERALL_RC=0
    fi
    rmmod sbpipe
    exit "$OVERALL_RC"
fi

# Chạy TC01–TC13 & TC15 với capacity mặc định 4096
./tests/test_sbpipe -c 4096 -d "$STRESS_SEC" || OVERALL_RC=1

# Kiểm tra TC14: rmmod khi đang mở file phải bị từ chối; đóng xong gỡ sạch
echo "[RUN ] TC14: rmmod refused while open, clean unload after close"
exec 3<>/dev/sbpipe0
if rmmod sbpipe 2>/dev/null; then
    echo "[FAIL] TC14: rmmod thanh cong du van con fd dang mo!"
    OVERALL_RC=1
else
    exec 3>&-
    if rmmod sbpipe; then
        if [[ -e /dev/sbpipe0 || -e /dev/sbpipe1 ]]; then
            echo "[FAIL] TC14: node /dev/sbpipe* van con ton tai sau rmmod!"
            OVERALL_RC=1
        else
            echo "[PASS] TC14"
        fi
    else
        echo "[FAIL] TC14: khong the rmmod sau khi dong het fd!"
        OVERALL_RC=1
    fi
fi

# Kiểm tra tham số module capacity=512
echo "[RUN ] TC02b: Module parameter capacity=512"
insmod ./sbpipe.ko capacity=512
sleep 0.2
./tests/test_sbpipe -c 512 -d 3 || OVERALL_RC=1
rmmod sbpipe || OVERALL_RC=1
echo "[PASS] TC02b"

# Kiểm tra TC16: dmesg không xuất hiện Oops / BUG / WARNING / Call Trace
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
