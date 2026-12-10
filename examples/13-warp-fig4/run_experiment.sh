#!/usr/bin/env bash
# PRIMARY study -- WARP Figure 4(b-d) capacity-proportion campaign -- see
# README.md. Runs the real multi-producer FDP mechanism across three
# sequential:random LOGICAL-CAPACITY proportions (90:10, 50:50, 10:90,
# matching the paper's own "capacity proportion" caption), two placement
# conditions, six cumulative-write checkpoints, and two seed pairs (72
# runs total), at a fixed, controlled 50:50 write-volume split; writes
# results.csv + ruh_attribution.csv. For the separate, preserved
# write-volume-mix study, see run_experiment_writemix.sh instead. All
# simulator invocations happen in a scratch directory; nothing outside
# this example's own directory is touched.
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ ! -x "$BIN" ]; then
	echo "error: '$BIN' is not an executable MQSim binary" >&2
	exit 2
fi

python3 "$HERE/run_matrix_capacity.py" "$BIN"
