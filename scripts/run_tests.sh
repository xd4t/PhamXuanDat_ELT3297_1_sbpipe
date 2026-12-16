#!/usr/bin/env bash
set -u
set -o pipefail

# =============================================================================
# sbpipe (ELT3297) Unified Automated Test Runner (TC-01 .. TC-16)
# =============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
DRIVER_DIR="${ROOT_DIR}/driver"
TESTS_DIR="${ROOT_DIR}/tests"
DRIVER_KO="${DRIVER_DIR}/sbpipe.ko"
TEST_BIN="${TESTS_DIR}/test_sbpipe"

FAULT_TEST=0
STRESS_DURATION=60
STRESS_WRITERS=4
STRESS_READERS=4
RUN_ID="$(date +%Y%m%d_%H%M%S)"
LOG_DIR="${ROOT_DIR}/logs/run_${RUN_ID}"

usage() {
    cat <<EOF
Usage: sudo $0 [options]

Options:
  --fault-test       Build driver with -DSBPIPE_BUG_NOLOCK and verify at least 1 test FAILS
  --duration N       TC-15 stress test duration in seconds (default: 60)
  --writers W        TC-15 writer threads (default: 4)
  --readers R        TC-15 reader threads (default: 4)
  --log-dir DIR      Directory to save full test log and dmesg log (default: logs/run_<ts>)
  -h, --help         Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --fault-test)
            FAULT_TEST=1
            shift
            ;;
        --duration)
            STRESS_DURATION="${2:?Missing value for --duration}"
            shift 2
            ;;
        --writers)
            STRESS_WRITERS="${2:?Missing value for --writers}"
            shift 2
            ;;
        --readers)
            STRESS_READERS="${2:?Missing value for --readers}"
            shift 2
            ;;
        --log-dir)
            LOG_DIR="${2:?Missing value for --log-dir}"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [[ "$(id -u)" -ne 0 ]]; then
    echo "ERROR: This script must be run as root (use sudo)." >&2
    exit 1
fi

NPROC="$(nproc)"
if [[ "${NPROC}" -lt 2 ]]; then
    echo "ERROR: Spec requires multi-CPU testing (nproc >= 2), found nproc=${NPROC}." >&2
    exit 1
fi

mkdir -p "${LOG_DIR}"
TEST_LOG="${LOG_DIR}/test_run.log"
DMESG_LOG="${LOG_DIR}/dmesg.log"

# Tee all stdout/stderr to the full unmodified test log
exec > >(tee -a "${TEST_LOG}") 2>&1

declare -a TC_ORDER=(
    TC-01 TC-02 TC-03 TC-04 TC-05 TC-06 TC-07 TC-08
    TC-09 TC-10 TC-11 TC-12 TC-13 TC-14 TC-15 TC-16
)
declare -A TC_STATUS=()
PASS_COUNT=0
FAIL_COUNT=0

record_result() {
    local tc="$1"
    local status="$2"
    TC_STATUS["${tc}"]="${status}"
    if [[ "${status}" == "PASS" ]]; then
        PASS_COUNT=$((PASS_COUNT + 1))
    else
        FAIL_COUNT=$((FAIL_COUNT + 1))
    fi
}

wait_for_devices() {
    local tries=40
    while [[ ${tries} -gt 0 ]]; do
        if [[ -c /dev/sbpipe0 && -c /dev/sbpipe1 ]]; then
            return 0
        fi
        sleep 0.05
        tries=$((tries - 1))
    done
    return 1
}

unload_module() {
    if lsmod | grep -qw "^sbpipe"; then
        rmmod sbpipe
    fi
}

load_module() {
    local params="${1:-}"
    unload_module || return 1
    if [[ -n "${params}" ]]; then
        # shellcheck disable=SC2086
        insmod "${DRIVER_KO}" ${params} || return 1
    else
        insmod "${DRIVER_KO}" || return 1
    fi
    wait_for_devices
}

cleanup_on_exit() {
    # Ensure fd 3 is closed if left open by an interrupted TC-14
    exec 3<&- 2>/dev/null || true
    if [[ "${FAULT_TEST}" -eq 1 ]]; then
        # Never leave a fault-injected module loaded
        unload_module 2>/dev/null || true
    fi
}
trap cleanup_on_exit EXIT

echo "============================================================================="
echo "sbpipe Automated Test Suite"
echo "Date       : $(date -Iseconds)"
echo "Kernel     : $(uname -a)"
echo "CPUs       : ${NPROC}"
echo "Mode       : $([[ ${FAULT_TEST} -eq 1 ]] && echo 'FAULT-INJECTION (-DSBPIPE_BUG_NOLOCK)' || echo 'NORMAL')"
echo "Stress cfg : duration=${STRESS_DURATION}s writers=${STRESS_WRITERS} readers=${STRESS_READERS}"
echo "Log dir    : ${LOG_DIR}"
echo "============================================================================="

# -----------------------------------------------------------------------------
# Step 1: Build driver and test binary
# -----------------------------------------------------------------------------
echo "[BUILD] Building driver in ${DRIVER_DIR}..."
if [[ ! -d "${DRIVER_DIR}" ]]; then
    echo "ERROR: Driver directory not found: ${DRIVER_DIR}" >&2
    exit 1
fi

make -C "${DRIVER_DIR}" clean
if [[ "${FAULT_TEST}" -eq 1 ]]; then
    echo "[BUILD] Compiling fault-injected driver (-DSBPIPE_BUG_NOLOCK)..."
    make -C "${DRIVER_DIR}" EXTRA_CFLAGS="-DSBPIPE_BUG_NOLOCK" KCPPFLAGS="-DSBPIPE_BUG_NOLOCK"
else
    make -C "${DRIVER_DIR}"
fi
if [[ ! -f "${DRIVER_KO}" ]]; then
    echo "ERROR: Driver build failed (${DRIVER_KO} not found)." >&2
    exit 1
fi

echo "[BUILD] Building C test suite in ${TESTS_DIR}..."
make -C "${TESTS_DIR}" clean
make -C "${TESTS_DIR}"
if [[ ! -x "${TEST_BIN}" ]]; then
    echo "ERROR: Test binary build failed (${TEST_BIN} not found)." >&2
    exit 1
fi

# -----------------------------------------------------------------------------
# Step 2: Mark dmesg baseline before loading module and running tests
# -----------------------------------------------------------------------------
DMESG_MARKER="SBPIPE_TEST_START_${RUN_ID}"
DMESG_BASE_LINES="$(dmesg | wc -l)"
USE_KMSG_MARKER=0
if echo "${DMESG_MARKER}" > /dev/kmsg 2>/dev/null; then
    USE_KMSG_MARKER=1
fi

# Load default module (capacity=4096)
echo "[SETUP] Loading ${DRIVER_KO} (default capacity=4096)..."
if ! load_module; then
    echo "ERROR: Failed to load ${DRIVER_KO} or /dev/sbpipe{0,1} did not appear." >&2
    exit 1
fi

run_c_tc() {
    local tc="$1"
    local tmo="$2"
    shift 2
    if timeout --signal=TERM --kill-after=5 "${tmo}" "${TEST_BIN}" --test "${tc}" "$@"; then
        record_result "${tc}" "PASS"
    else
        local rc=$?
        if [[ ${rc} -eq 124 || ${rc} -eq 137 ]]; then
            echo "[FAIL] ${tc}: timed out after ${tmo}s (possible deadlock/hang)"
        fi
        record_result "${tc}" "FAIL"
    fi
}

# -----------------------------------------------------------------------------
# Step 3: Execute TC-01 .. TC-15
# -----------------------------------------------------------------------------

# TC-01: Auto-create /dev/sbpipe0, /dev/sbpipe1 & independence
run_c_tc "TC-01" 30 --capacity 4096

# TC-02: Module parameter capacity (default 4096 and custom capacity=256)
tc02_ok=1
if ! timeout --signal=TERM --kill-after=5 30 "${TEST_BIN}" --test TC-02 --capacity 4096; then
    tc02_ok=0
fi
echo "[INFO] TC-02: Reloading sbpipe.ko with capacity=256..."
if load_module "capacity=256"; then
    if [[ -r /sys/module/sbpipe/parameters/capacity ]]; then
        sys_cap="$(cat /sys/module/sbpipe/parameters/capacity)"
        echo "[INFO] TC-02: /sys/module/sbpipe/parameters/capacity = ${sys_cap}"
        if [[ "${sys_cap}" != "256" ]]; then
            echo "[FAIL] TC-02: sysfs capacity parameter mismatch (${sys_cap} != 256)"
            tc02_ok=0
        fi
    fi
    if ! timeout --signal=TERM --kill-after=5 30 "${TEST_BIN}" --test TC-02 --capacity 256; then
        tc02_ok=0
    fi
else
    echo "[FAIL] TC-02: Failed to load module with capacity=256"
    tc02_ok=0
fi
# Restore default capacity=4096 for subsequent tests
echo "[INFO] TC-02: Restoring sbpipe.ko with default capacity=4096..."
if ! load_module; then
    echo "[FAIL] TC-02: Failed to restore default module"
    tc02_ok=0
fi
if [[ ${tc02_ok} -eq 1 ]]; then
    record_result "TC-02" "PASS"
else
    record_result "TC-02" "FAIL"
fi

# TC-03 .. TC-13
run_c_tc "TC-03" 30 --capacity 4096
run_c_tc "TC-04" 30 --capacity 4096
run_c_tc "TC-05" 30 --capacity 4096
run_c_tc "TC-06" 30 --capacity 4096
run_c_tc "TC-07" 30 --capacity 4096
run_c_tc "TC-08" 30 --capacity 4096
run_c_tc "TC-09" 60 --capacity 4096
run_c_tc "TC-10" 30 --capacity 4096
run_c_tc "TC-11" 30 --capacity 4096
run_c_tc "TC-12" 30 --capacity 4096
run_c_tc "TC-13" 30 --capacity 4096

# TC-14: rmmod refused while open; succeeds after close & cleans up /dev/sbpipe*
echo "[RUN ] TC-14: rmmod refused when file open; clean removal after close"
tc14_ok=1
if exec 3</dev/sbpipe0; then
    if rmmod sbpipe 2>/dev/null; then
        echo "  FAIL: rmmod succeeded while /dev/sbpipe0 was still open!"
        tc14_ok=0
    else
        echo "  OK: rmmod correctly refused while /dev/sbpipe0 is open"
    fi
    if ! lsmod | grep -qw "^sbpipe"; then
        echo "  FAIL: sbpipe disappeared from lsmod while open"
        tc14_ok=0
    fi
    exec 3<&-

    if ! rmmod sbpipe; then
        echo "  FAIL: rmmod failed after closing all fds"
        tc14_ok=0
    fi
    sleep 0.2
    if lsmod | grep -qw "^sbpipe"; then
        echo "  FAIL: sbpipe still present in lsmod after rmmod"
        tc14_ok=0
    fi
    if [[ -e /dev/sbpipe0 || -e /dev/sbpipe1 ]]; then
        echo "  FAIL: /dev/sbpipe* device nodes still exist after rmmod"
        tc14_ok=0
    fi
else
    echo "  FAIL: could not open /dev/sbpipe0 for TC-14"
    tc14_ok=0
fi

# Reload module for TC-15
if ! load_module; then
    echo "  FAIL: failed to reload sbpipe.ko after TC-14"
    tc14_ok=0
fi
if [[ ${tc14_ok} -eq 1 ]]; then
    echo "[PASS] TC-14 (rmmod refused when busy, clean unload & /dev/sbpipe* removed)"
    record_result "TC-14" "PASS"
else
    echo "[FAIL] TC-14"
    record_result "TC-14" "FAIL"
fi

# TC-15: Multi-threaded stress test (default 4W + 4R, >= 60s, CRC32 + bitmap)
STRESS_TIMEOUT=$((STRESS_DURATION + 45))
run_c_tc "TC-15" "${STRESS_TIMEOUT}" \
    --capacity 4096 \
    --duration "${STRESS_DURATION}" \
    --writers "${STRESS_WRITERS}" \
    --readers "${STRESS_READERS}"

# Unload module cleanly before checking final dmesg
echo "[CLEANUP] Unloading sbpipe.ko..."
unload_module || echo "[WARN] Could not unload sbpipe.ko during final cleanup"

# -----------------------------------------------------------------------------
# Step 4: TC-16: dmesg kernel health check
# -----------------------------------------------------------------------------
echo "[RUN ] TC-16: Inspecting dmesg for Oops, BUG, WARNING, Call Trace, sleeping-in-atomic"
if [[ "${USE_KMSG_MARKER}" -eq 1 ]]; then
    dmesg | awk -v m="${DMESG_MARKER}" 'found { print } index($0, m) { found = 1; print }' > "${DMESG_LOG}"
else
    dmesg | tail -n "+$((DMESG_BASE_LINES + 1))" > "${DMESG_LOG}"
fi

DMESG_ERR_PATTERN='(Oops|BUG:|BUG at|WARNING:|Call Trace:|sleeping function called|general protection fault|kernel panic|KASAN|UBSAN|lockdep|possible deadlock|inconsistent lock state)'
if grep -En "${DMESG_ERR_PATTERN}" "${DMESG_LOG}"; then
    echo "[FAIL] TC-16: Kernel error/warning detected in dmesg (see ${DMESG_LOG})"
    record_result "TC-16" "FAIL"
else
    echo "[PASS] TC-16 (dmesg clean; saved to ${DMESG_LOG})"
    record_result "TC-16" "PASS"
fi

# -----------------------------------------------------------------------------
# Step 5: Summary & Exit Code
# -----------------------------------------------------------------------------
echo ""
echo "============================================================================="
echo "TEST SUMMARY"
echo "============================================================================="
for tc in "${TC_ORDER[@]}"; do
    printf "  %-6s : %s\n" "${tc}" "${TC_STATUS[${tc}]:-NOT_RUN}"
done
echo "-----------------------------------------------------------------------------"
echo "Total: ${PASS_COUNT} passed, ${FAIL_COUNT} failed (out of ${#TC_ORDER[@]})"
echo "Logs : ${TEST_LOG}"
echo "Dmesg: ${DMESG_LOG}"
echo "============================================================================="

if [[ "${FAULT_TEST}" -eq 1 ]]; then
    if [[ "${FAIL_COUNT}" -gt 0 ]]; then
        echo "[FAULT-TEST OK] Detected real fault in -DSBPIPE_BUG_NOLOCK (${FAIL_COUNT} test(s) failed as expected)."
        exit 0
    else
        echo "[FAULT-TEST ERROR] Expected at least 1 test to FAIL under -DSBPIPE_BUG_NOLOCK, but all passed!"
        exit 1
    fi
else
    if [[ "${FAIL_COUNT}" -eq 0 && "${PASS_COUNT}" -eq "${#TC_ORDER[@]}" ]]; then
        echo "[ALL PASSED] All ${PASS_COUNT} test cases passed."
        exit 0
    else
        echo "[SUITE FAILED] ${FAIL_COUNT} test case(s) failed."
        exit 1
    fi
fi
