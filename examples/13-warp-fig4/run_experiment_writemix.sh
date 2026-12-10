#!/usr/bin/env bash
# SUPPLEMENTARY study -- write-volume-mix campaign (this example's
# original campaign, preserved) -- see README.md. Runs the real
# multi-producer FDP mechanism across three sequential:random
# WRITE-VOLUME-MIX proportions at FIXED, EQUAL logical regions, two
# placement conditions, six cumulative-write checkpoints, and two seed
# pairs (72 runs total); writes results_writemix.csv +
# ruh_attribution_writemix.csv. For the primary capacity-proportion
# study, see run_experiment.sh instead. All simulator invocations happen
# in a scratch directory; nothing outside this example's own directory is
# touched.
set -euo pipefail

BIN="${1:?usage: run_experiment_writemix.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ ! -x "$BIN" ]; then
	echo "error: '$BIN' is not an executable MQSim binary" >&2
	exit 2
fi

python3 "$HERE/run_matrix_writemix.py" "$BIN"
