#!/usr/bin/env bash
# Quick WARP Figure 5 demonstration -- see README.md. Runs the real
# multi-producer FDP mechanism at the smallest already-qualified geometry
# (128 blocks/plane) for all three placement conditions at two already-
# qualified overwrite multiples (M=1, M=6), and writes results.csv +
# ruh_attribution.csv. All simulator invocations happen in a scratch
# directory; nothing outside this example's own directory is touched.
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ ! -x "$BIN" ]; then
	echo "error: '$BIN' is not an executable MQSim binary" >&2
	exit 2
fi

python3 "$HERE/run_matrix.py" "$BIN"
