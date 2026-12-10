#!/usr/bin/env python3
"""Diagnostic: distinguishes "configured active zones" from actual
concurrent CHIP (die-array) execution activity, and compares two device
topologies with the same total die count. Writes
channel_utilization_diagnostic.csv and topology_comparison.csv. Never
touches results.csv (the main sweep's own committed reference dataset) or
throughput_vs_zone_count.png.

IMPORTANT, corrected labeling: FlashChip::ReportResultsInXML
(src/nvm_chip/FlashMemory/FlashChip.cpp) reports
Fraction_of_Time_in_Execution PER CHIP (aggregated across that chip's own
dies) -- this is die-array EXECUTION time (NAND program/erase/read
activity inside the chip), not channel BUS busy time (ONFIChannelBase's
own, separate, shared-bus resource). A chip can be mid-execution while
its channel's data bus is completely idle, and vice versa -- these are
two different simulated resources. An earlier version of this script's
own column name and this docstring called this quantity "channel
utilization," which this file's own main sweep geometry (1 chip/channel)
made look superficially plausible but does not make true: even at 1
chip/channel, a high Fraction_of_Time_in_Execution shows the CHIP was
busy executing, not that the CHANNEL's bus was saturated. Do not infer
channel-bus saturation from this metric; see
channel_utilization_diagnostic.csv's own (renamed)
`fraction_of_time_in_execution_per_chip` column.

Why this metric is still useful, correctly described: if N zones were
processed with ZERO cross-zone/cross-chip overlap (each zone's own chip
busy only while the host is on that zone, one at a time), total run
lifetime would be N x (one zone's own completion time), and each engaged
chip's own fraction of busy time over that longer lifetime would be 1/N.
If N zones were processed with FULL overlap (as parallel as the hardware
allows), lifetime stays close to one zone's own completion time, and each
engaged chip's fraction of busy time stays close to 1 (not 1/N).
Measuring this fraction at increasing N distinguishes the two cases
directly from the simulator's own per-chip statistics, without needing a
new workload-generation mechanism -- as a signal about CHIP-level
execution overlap specifically, not channel-bus activity."""
import subprocess
import sys
import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent
BIN = Path(sys.argv[1]) if len(sys.argv) > 1 else REPO / "MQSim"

if not BIN.is_file():
    sys.exit(f"error: MQSim binary not found at {BIN}")

BIN_SHA256 = subprocess.run(["shasum", "-a", "256", str(BIN)], capture_output=True, text=True, check=True).stdout.split()[0]
try:
    COMMIT = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True, text=True, check=True).stdout.strip()
except (subprocess.CalledProcessError, FileNotFoundError):
    COMMIT = "unknown (not run from a git checkout)"


def run(ssdconfig: Path, workload_xml: str, scratch: Path) -> str:
    scratch.mkdir(parents=True, exist_ok=True)
    (scratch / "ssdconfig.xml").write_text(ssdconfig.read_text())
    (scratch / "workload.xml").write_text(workload_xml)
    proc = subprocess.run(
        [str(BIN), "-i", "ssdconfig.xml", "-w", "workload.xml"],
        cwd=scratch, stdin=subprocess.DEVNULL, capture_output=True, text=True,
    )
    if proc.returncode != 0:
        sys.exit(f"FATAL: MQSim exited {proc.returncode} in {scratch} -- stderr:\n{proc.stderr}")
    if proc.stderr.strip():
        sys.exit(f"FATAL: unexpected stderr in {scratch}:\n{proc.stderr}")
    result = (scratch / "workload_scenario_1.xml").read_text()
    return result


def field(text: str, name: str) -> str:
    m = re.search(rf'{name}="([^"]*)"', text)
    if not m:
        sys.exit(f"FATAL: mandatory field {name} missing from result document")
    return m.group(1)


def elem(text: str, name: str) -> str:
    m = re.search(rf"<{name}>([^<]*)</{name}>", text)
    if not m:
        sys.exit(f"FATAL: mandatory element <{name}> missing from result document")
    return m.group(1)


def chip_fractions(text: str):
    return [float(v) for v in re.findall(r'Fraction_of_Time_in_Execution="([^"]*)"', text)]


def diagnostic_matrix(scratch_root: Path):
    sys.path.insert(0, str(HERE))
    import gen_workload  # noqa: E402

    rows = []
    for wname, cfg in [("write_4k", HERE / "ssdconfig.xml"), ("read_4k", HERE / "ssdconfig_read.xml")]:
        for n in (1, 4, 16, 32):
            xml = gen_workload.build(wname, n)
            d = scratch_root / f"diag_{wname}_n{n}"
            result = run(cfg, xml, d)
            seq_viol = field(result, "Sequential_Write_Violations")
            bnd_viol = field(result, "Zone_Boundary_Violations")
            if seq_viol != "0" or bnd_viol != "0":
                sys.exit(f"FATAL: ZNS violation(s) for {wname} n={n}")
            fracs = chip_fractions(result)
            engaged_fracs = [f for f in fracs if f > 0.0]
            if not engaged_fracs or max(engaged_fracs) - min(engaged_fracs) > 0.01:
                sys.exit(f"FATAL: engaged chips' Fraction_of_Time_in_Execution not approximately uniform for {wname} n={n}: {fracs}")
            avg_frac = sum(engaged_fracs) / len(engaged_fracs)
            rows.append((wname, n, avg_frac, elem(result, "Lifetime_Seconds"), elem(result, "Bandwidth")))
            print(f"  {wname} n={n}: frac_busy_per_engaged_chip~={avg_frac:.6f} lifetime_s={elem(result, 'Lifetime_Seconds')}")

    regen_dir = HERE / "_regenerated"
    regen_dir.mkdir(exist_ok=True)
    out = regen_dir / "channel_utilization_diagnostic.csv"
    with open(out, "w") as f:
        # Column renamed from an earlier, incorrect
        # "fraction_of_time_in_execution_per_channel" -- this is a per-CHIP
        # (die-array execution) measurement, not a channel-bus measurement;
        # see this module's own docstring for why they are not the same
        # resource, even in this file's own 1-chip/channel geometry.
        f.write("workload,n_zones,fraction_of_time_in_execution_per_chip,lifetime_seconds,bandwidth_bps,source_commit,binary_sha256\n")
        for wname, n, frac, lifetime, bw in rows:
            f.write(f"{wname},{n},{frac:.6f},{lifetime},{bw},{COMMIT},{BIN_SHA256}\n")
    print(f"wrote {out} (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)")


def chip_no_per_channel(ssdconfig_path: Path) -> int:
    """Reads <Chip_No_Per_Channel> directly from the config file, rather
    than assuming it -- topology A and topology B have genuinely
    different values here (1 and 8 respectively; see their own ssdconfig
    files), and a previous version of topology_matrix() below hardcoded
    "8" for both, which is correct only for topology B. Topology A's
    chip-level parallelism resource is actually dies-per-chip (8), a
    DIFFERENT axis from chips-per-channel (1) -- conflating the two was
    the defect."""
    text = ssdconfig_path.read_text()
    m = re.search(r"<Chip_No_Per_Channel>(\d+)</Chip_No_Per_Channel>", text)
    if not m:
        sys.exit(f"FATAL: <Chip_No_Per_Channel> not found in {ssdconfig_path}")
    return int(m.group(1))


def topology_matrix(scratch_root: Path):
    sys.path.insert(0, str(HERE))
    import gen_workload_topology  # noqa: E402

    rows = []
    for topo, cfg in [("a", HERE / "ssdconfig.xml"), ("b", HERE / "ssdconfig_topology_b.xml")]:
        chips_per_channel = chip_no_per_channel(cfg)
        for n in (32, 64):
            xml = gen_workload_topology.build(topo, n)
            d = scratch_root / f"topo_{topo}_n{n}"
            result = run(cfg, xml, d)
            seq_viol = field(result, "Sequential_Write_Violations")
            bnd_viol = field(result, "Zone_Boundary_Violations")
            if seq_viol != "0" or bnd_viol != "0":
                sys.exit(f"FATAL: ZNS violation(s) for topology {topo} n={n}")
            fracs = chip_fractions(result)
            # SSDDevice.FlashChips is reported per (channel,chip) pair, not
            # per die -- so the TOTAL number of such entries is
            # channels x chips_per_channel, which DIFFERS between the two
            # topologies: topology a (1 chip/channel) reports 16 x 1 = 16
            # entries total (each already an aggregate across that chip's
            # own 8 dies); topology b (8 chips/channel) reports 16 x 8 = 128
            # (each a true per-die figure, since topology b has 1 die/chip).
            # An earlier version of this comment incorrectly claimed both
            # topologies report 128 entries and hardcoded "8" as the
            # per-channel chip-slot denominator for both -- wrong for
            # topology a, whose actual chips-per-channel is 1 (its "8" is
            # dies-per-chip, a different resource entirely). The correct
            # denominator is this topology's own <Chip_No_Per_Channel>,
            # read directly from its own ssdconfig.xml (chips_per_channel,
            # computed once per topology above), not assumed.
            engaged = sum(1 for f in fracs if f > 0.0)
            if engaged % 16 != 0:
                sys.exit(f"FATAL: engaged chip-slot count not an exact multiple of 16 channels for topology {topo} n={n}: {engaged}")
            engaged_per_channel = engaged // 16
            if engaged_per_channel > chips_per_channel:
                sys.exit(f"FATAL: engaged_per_channel={engaged_per_channel} exceeds this topology's own "
                         f"Chip_No_Per_Channel={chips_per_channel} for topology {topo} n={n} -- "
                         f"impossible, the computation above is wrong")
            rows.append((topo, n, elem(result, "Bandwidth"), elem(result, "Lifetime_Seconds"),
                         engaged_per_channel, chips_per_channel))
            print(f"  topology={topo} n={n}: bandwidth_bps={elem(result, 'Bandwidth')} "
                  f"chip_slots_engaged_per_channel={engaged_per_channel}/{chips_per_channel}")

    regen_dir = HERE / "_regenerated"
    regen_dir.mkdir(exist_ok=True)
    out = regen_dir / "topology_comparison.csv"
    with open(out, "w") as f:
        f.write("topology,n_zones,bandwidth_bps,lifetime_seconds,chip_slots_engaged_per_channel,chip_slots_available_per_channel,source_commit,binary_sha256\n")
        for topo, n, bw, lifetime, engaged, available in rows:
            f.write(f"{topo},{n},{bw},{lifetime},{engaged},{available},{COMMIT},{BIN_SHA256}\n")
    print(f"wrote {out} (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)")


if __name__ == "__main__":
    import shutil
    import tempfile
    tmp = tempfile.mkdtemp(prefix="mqsim-ex14-diag-")
    try:
        root = Path(tmp)
        print("Channel-utilization diagnostic (1, 4, 16, 32 zones; write_4k, read_4k):")
        diagnostic_matrix(root)
        print()
        print("Topology A vs B comparison (32, 64 zones; write_4k):")
        topology_matrix(root)
    except BaseException:
        print(f"FAILED -- diagnostic logs preserved at: {tmp}", file=sys.stderr)
        raise
    shutil.rmtree(tmp, ignore_errors=True)
