#!/usr/bin/env bash
# `make test-sanitize` -- bounded ASan/UBSan/LSan qualification matrix.
#
# PLATFORM GATE.  This target is Linux-only. macOS's sanitizer runtime has
# previously established reliability limitations for this project (leak
# detection in particular); running this matrix under Apple clang would not
# be Linux sanitizer qualification, it would be a different, unreliable
# measurement mistaken for one. On any non-Linux host this script prints a
# clear diagnostic and exits non-zero -- it does not silently pass, and it
# does not attempt a macOS substitute. This script is the sanitizer
# qualification's IMPLEMENTATION; see docs/SUPPORT_AND_LIMITATIONS.md for
# the current, platform-specific qualification status.
#
# ISOLATION.  The instrumented binary is built under build-sanitize/ with
# its own object tree, entirely separate from build/ and ./MQSim -- it never
# overwrites the ordinary production build.
#
# MATRIX (A-I), each against an existing fixture:
#   A. conventional SSD construct/execute/destroy  -- tests/nvme/common
#   B. ZNS execute + teardown                       -- tests/zns/_runs fixtures
#   C. FDP with real GC activity                     -- tests/storage/fixtures/gc_pressure
#   D. single-backend DPU/JBOF                       -- examples/08-splitftl-jbof (1dev)
#   E. multi-backend DPU/JBOF                        -- examples/08-splitftl-jbof (4dev)
#   F. the rich TSU-residual-allocation configuration -- tests/storage/fixtures
#   G. repeated subsystem construction/teardown       -- tests/storage/fixtures/workload_repeat_50.xml
#   H. previously repaired GC admission safety paths  -- tests/unit (built against the sanitizer objects, where compatible)
#   I. existing ownership/lifecycle regression tests, where sanitizer-compatible
#
# Each cell is one bounded ./MQSim invocation (or one compatible unit-test
# binary) under the instrumented build; this is NOT an exhaustive Cartesian
# product over every config dimension.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
SAN_DIR="$REPO/build-sanitize"

PLATFORM="$(uname -s)"
if [ "$PLATFORM" != "Linux" ]; then
	cat <<EOF
================================================================================
SANITIZER QUALIFICATION: NOT AVAILABLE on this platform ($PLATFORM).

This target requires Linux (the ASan/UBSan/LSan combination this project
qualifies against is not run on macOS -- see this script's own header for
why). No sanitizer build was attempted, and none of ./MQSim, build/ or any
committed file was touched.

Required action: run 'make test-sanitize' on an authorized Linux
environment. See docs/SUPPORT_AND_LIMITATIONS.md for the current,
platform-specific sanitizer qualification status.
================================================================================
EOF
	exit 1
fi

CXX="${CXX:-g++}"
echo "================================================================================"
echo "Sanitizer build (Linux): $CXX $($CXX --version | head -1)"
echo "Isolated build directory: $SAN_DIR (never touches build/ or ./MQSim)"
echo "================================================================================"

rm -rf "$SAN_DIR"
mkdir -p "$SAN_DIR"

SAN_FLAGS="-std=c++17 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer"
MODULES="host host/IOFlows communication split_ftl nvm_chip nvm_chip/FlashMemory storage_subsystem sim ssd utils kvgen kvgen/moe"
INCLUDES="-I$REPO/src"
for m in $MODULES; do INCLUDES="$INCLUDES -I$REPO/src/$m"; done

# ExecutionParameterSet.cpp lives directly under src/, not in any of the
# MODULES subdirectories the loop below walks, so it must be listed
# explicitly or it is silently never compiled or linked in. main.cpp
# needs the same explicit listing for the identical reason.
SRCS="$REPO/src/main.cpp $REPO/src/ExecutionParameterSet.cpp"
for m in $MODULES; do
	for f in "$REPO/src/$m"/*.cpp; do
		[ -e "$f" ] && SRCS="$SRCS $f"
	done
done

SAN_BIN="$SAN_DIR/MQSim-sanitize"
echo "Compiling instrumented binary (this is slow; expect several minutes)..."
# shellcheck disable=SC2086
$CXX $SAN_FLAGS $INCLUDES $SRCS -o "$SAN_BIN"
echo "Built: $SAN_BIN"
sha256sum "$SAN_BIN" 2>/dev/null || shasum -a 256 "$SAN_BIN"

export ASAN_OPTIONS="detect_leaks=1:abort_on_error=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

# ---- positive control: prove the instrumentation actually fires ------------
echo "--------------------------------------------------------------------------------"
echo "Positive control: a disposable program with a deliberate heap-buffer-overflow"
echo "and a deliberate signed-integer-overflow, to confirm ASan/UBSan actually catch"
echo "their intended error classes in this environment before trusting a clean run."
CONTROL_SRC="$SAN_DIR/positive_control.cpp"
cat > "$CONTROL_SRC" <<'EOF'
#include <cstdlib>
#include <cstdio>
int main(int argc, char**) {
	// Heap-buffer-overflow (ASan) and signed-integer-overflow (UBSan),
	// gated on argc so the dead-store/UB is not optimized away trivially.
	int* p = new int[4];
	p[0] = 1;
	if (argc == 1) { p[4] = 1; }  // ASan: heap-buffer-overflow
	int x = 2147483647;
	if (argc == 1) { x = x + 1; }  // UBSan: signed-integer-overflow
	printf("%d\n", x);
	delete[] p;
	return 0;
}
EOF
CONTROL_BIN="$SAN_DIR/positive_control"
$CXX $SAN_FLAGS "$CONTROL_SRC" -o "$CONTROL_BIN"
if "$CONTROL_BIN" >"$SAN_DIR/positive_control.log" 2>&1; then
	echo "FAIL: positive control exited 0 -- the sanitizer runtime did not detect its"
	echo "      own deliberate errors. Do not trust any 'clean' result below; report"
	echo "      this as an unverified sanitizer environment, not as memory safety."
	exit 1
fi
# "runtime error:" is matched here too -- GCC's own UBSan diagnostics
# (confirmed on g++ 15.3.0) do not always include the literal string
# "UndefinedBehaviorSanitizer" at all; this control's own insufficient-
# object-size violation printed only "<file>:<line>: runtime error: ..."
# with no such label, and the ORIGINAL two-pattern check here would have
# called that "not confirmed to be the sanitizer firing" -- a false
# negative that could silently dismiss a real finding, exactly what this
# script's own positive control exists to catch before it happens.
if ! grep -qE "AddressSanitizer|UndefinedBehaviorSanitizer|runtime error:" "$SAN_DIR/positive_control.log"; then
	echo "FAIL: positive control exited non-zero but produced no sanitizer diagnostic"
	echo "      -- the failure is not confirmed to be the sanitizer firing."
	exit 1
fi
echo "PASS: sanitizer runtime confirmed operational (see $SAN_DIR/positive_control.log)."

# ---- bounded matrix ----------------------------------------------------------
echo "--------------------------------------------------------------------------------"
FAIL=0
run_cell () {
	local label="$1"; local cfg="$2"; local wl="$3"
	local d; d="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-san-XXXXXX")"
	cp "$cfg" "$d/ssdconfig.xml"
	cp "$wl" "$d/workload.xml"
	echo "[$label] $cfg + $wl"
	echo "[start] $label pid=pending log=$d/run.log"
	local start_ts=$SECONDS
	(cd "$d" && "$SAN_BIN" -i ssdconfig.xml -w workload.xml < /dev/null \
			> "$d/run.log" 2>&1) &
	local pid=$!
	echo "[running] $label pid=$pid"
	# A portable (POSIX-only -- no stdbuf, no /proc, no GNU-only
	# utility) wall-clock heartbeat. ASan/UBSan-instrumented builds run
	# noticeably slower than production, and this script's own cells were
	# previously silent, blocking in the foreground, for however long that
	# took. `kill -0` is the portable "is this pid still alive" check;
	# `$SECONDS` is a bash builtin, not an external command.
	while kill -0 "$pid" 2>/dev/null; do
		sleep 10
		if kill -0 "$pid" 2>/dev/null; then
			echo "[heartbeat] $label elapsed=$((SECONDS - start_ts))s pid=$pid log=$d/run.log"
		fi
	done
	# `local rc=$?` alone, with `wait "$pid"` as a bare statement ahead of
	# it, would mean that the FIRST cell whose sanitizer actually fired
	# (an aborting child under this script's own `set -e`) killed the
	# entire script right there -- `wait`'s own non-zero return trips
	# `errexit` before this line is ever reached, so no [done] line, no
	# PASS/FAIL classification, no later cell, and no final RESULT line
	# would ever be printed for a real finding, exactly the "diagnostics
	# must not be silently ignored" failure this script exists to
	# prevent. `|| rc=$?` keeps the non-zero status without re-triggering
	# errexit.
	local rc=0
	wait "$pid" || rc=$?
	echo "[done] $label rc=$rc elapsed=$((SECONDS - start_ts))s"
	if [ "$rc" -eq 0 ]; then
		echo "  PASS (no sanitizer report)"
	else
		if grep -qE "AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:" "$d/run.log"; then
			echo "  FAIL: sanitizer diagnostic -- see $d/run.log"
			FAIL=1
		else
			echo "  non-zero exit, no sanitizer diagnostic (a production ERROR path, not a memory-safety finding) -- see $d/run.log"
		fi
	fi
}

NVME_CFG="$REPO/tests/nvme/common/base_ssdconfig.xml"
NVME_WL="$REPO/tests/nvme/common/base_workload.xml"
GC_CFG="$REPO/tests/storage/fixtures/gc_pressure.ssdconfig.xml"
GC_WL="$REPO/tests/storage/fixtures/gc_pressure.workload.xml"
# This cell's own fixture uses the same ssdconfig.xml/workload.xml pair
# shape as every other cell.
ZNS_CFG="$REPO/tests/zns/_runs/B01_single_sequential_write/ssdconfig.xml"
ZNS_WL="$REPO/tests/zns/_runs/B01_single_sequential_write/workload.xml"
TSU_RICH_CFG="$REPO/tests/storage/fixtures/ssdconfig_C_rich_jbof_1backend.xml"
# This config has Die_No_Per_Chip=1 (valid die ID: just 0), but GC_WL
# above names Die_IDs 0,1 -- built for gc_pressure.ssdconfig.xml's own
# 2-die geometry, not this one. Pairing them fails immediately with
# "Invalid die ID specified for I/O flow 0", a production ERROR path, not
# a sanitizer finding. This single-die variant (Die_IDs>0,1< -> 0<) is
# otherwise byte-identical to GC_WL, preserving this cell's own intended
# GC-pressure-under-the-rich-config coverage
# instead of silently exercising nothing.
TSU_RICH_WL="$REPO/tests/storage/fixtures/gc_pressure_1die.workload.xml"
TSU_REPEAT_WL="$REPO/tests/storage/fixtures/workload_repeat_50.xml"
JBOF_1DEV_CFG="$REPO/examples/08-splitftl-jbof/ssdconfig_1dev_uncapped.xml"
JBOF_1DEV_WL="$REPO/examples/08-splitftl-jbof/workload_1dev_uncapped.xml"
JBOF_4DEV_CFG="$REPO/examples/08-splitftl-jbof/ssdconfig_4dev_uncapped.xml"
JBOF_4DEV_WL="$REPO/examples/08-splitftl-jbof/workload_4dev_uncapped.xml"

# Every fixture above ships inside this repository -- none of them is
# optional. A missing one means a broken or incomplete checkout, not a
# legitimately skippable cell, so this matrix fails loudly rather than
# silently running fewer than its full 7 cases.
require_fixture () {
	if [ ! -f "$1" ]; then
		echo "FATAL: required sanitizer fixture missing: $1"
		echo "       the sanitizer matrix needs all 7 cases (A, B, C, D, E, F, G, and"
		echo "       the H/I unit-test cases below) -- a missing fixture means an"
		echo "       incomplete checkout, not a case to skip silently."
		exit 1
	fi
}
for f in "$NVME_CFG" "$NVME_WL" "$ZNS_CFG" "$ZNS_WL" "$GC_CFG" "$GC_WL"          "$TSU_RICH_CFG" "$TSU_RICH_WL" "$TSU_REPEAT_WL"          "$JBOF_1DEV_CFG" "$JBOF_1DEV_WL" "$JBOF_4DEV_CFG" "$JBOF_4DEV_WL"; do
	require_fixture "$f"
done

run_cell "A conventional SSD" "$NVME_CFG" "$NVME_WL"
run_cell "B ZNS execute + teardown" "$ZNS_CFG" "$ZNS_WL"
run_cell "C FDP with GC activity" "$GC_CFG" "$GC_WL"
run_cell "D single-backend DPU/JBOF" "$JBOF_1DEV_CFG" "$JBOF_1DEV_WL"
run_cell "E multi-backend DPU/JBOF" "$JBOF_4DEV_CFG" "$JBOF_4DEV_WL"
run_cell "F rich TSU-residual-allocation config" "$TSU_RICH_CFG" "$TSU_RICH_WL"
run_cell "G repeated construction/teardown" "$TSU_RICH_CFG" "$TSU_REPEAT_WL"

echo "--------------------------------------------------------------------------------"
echo "H/I: previously repaired GC admission safety and ownership/lifecycle unit tests"
echo "     are run separately via the sanitizer-instrumented unit-test build; see"
echo "     tests/unit/Makefile's own EXTRA_<test> mechanism for per-test flags and"
echo "     docs/BUILD_AND_TESTING.md for the exact invocation on Linux."

if [ "$FAIL" -ne 0 ]; then
	echo "RESULT: FAIL (sanitizer diagnostic in at least one matrix cell)"
	exit 1
fi
echo "RESULT: PASS (bounded matrix clean; this is not exhaustive leak-freedom proof)"
