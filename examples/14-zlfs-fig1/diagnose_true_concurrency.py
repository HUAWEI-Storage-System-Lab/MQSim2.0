#!/usr/bin/env python3
"""Diagnostic matrix: genuine concurrent zone access, via independent
flows (gen_workload_concurrent.py), each confined to its
own zone, with a FIXED aggregate host queue depth (32) split evenly
across however many zones are concurrently active -- distinct from
gen_workload.py's single-flow sequential-zone-traversal mechanism, which
this script does not replace (see README.md for why both are kept,
clearly labeled).

Writes concurrent_zone_diagnostic.csv. Never touches results.csv or
throughput_vs_zone_count.png (the main sweep's own committed outputs)."""
import re
import subprocess
import sys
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
    # Running from a scratch copy of this directory (e.g. the test
    # harness's own isolated-copy convention) rather than the real
    # checkout -- there is no .git here to read a commit from. The binary
    # hash already recorded per row is the one unambiguous provenance
    # fact that still holds in that case.
    COMMIT = "unknown (not run from a git checkout)"

sys.path.insert(0, str(HERE))
import gen_workload_concurrent as gwc  # noqa: E402


def field(text, name):
    m = re.search(rf'{name}="([^"]*)"', text)
    if not m:
        sys.exit(f"FATAL: mandatory field {name} missing from result document")
    return m.group(1)


def elem_all(text, name):
    return re.findall(rf"<{name}>([^<]*)</{name}>", text)


def active_channels_and_chips(result: str):
    """FlashChip::ReportResultsInXML (src/nvm_chip/FlashMemory/FlashChip.cpp)
    emits one <...FlashChips ID="@<ChannelID>@<ChipID>"
    Fraction_of_Time_in_Execution="..." .../> element PER CHIP, not per
    channel -- a channel with N chips on it contributes N separate
    elements, one per chip, every one carrying that SAME channel's ID as
    the first @-number. Counting every nonzero-fraction element
    (as an earlier version of this script did) therefore counts active
    CHIPS, not distinct CHANNELS, and over-reports channel engagement by
    exactly the chips-per-channel factor whenever more than one chip sits
    on a channel (confirmed directly: topology B, 8 chips/channel x 1
    die/chip, previously reported 32 "channels engaged" against its own
    16 physical channels).

    Returns (active_channel_ids: set[int], active_chip_count: int) --
    the true distinct-channel count (derived from the explicit ChannelID
    in each element's own ID attribute, not inferred from execution-time
    alone) and the active-chip count, reported separately since they are
    different quantities and conflating them is exactly the defect being
    fixed here."""
    active_channel_ids = set()
    active_chip_count = 0
    for tag_attrs in re.findall(r"<[\w.]*FlashChips\s+([^>]*?)/>", result):
        id_match = re.search(r'ID="@(\d+)@(\d+)"', tag_attrs)
        frac_match = re.search(r'Fraction_of_Time_in_Execution="([^"]*)"', tag_attrs)
        if id_match is None or frac_match is None:
            sys.exit(f"FATAL: malformed .FlashChips element (missing ID or Fraction_of_Time_in_Execution): {tag_attrs!r}")
        if float(frac_match.group(1)) > 0.0:
            active_channel_ids.add(int(id_match.group(1)))
            active_chip_count += 1
    return active_channel_ids, active_chip_count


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
    stdout = proc.stdout
    return result, stdout


def main():
    import shutil
    import tempfile
    rows = []
    tmp = tempfile.mkdtemp(prefix="mqsim-ex14-trueconc-")
    try:
        root = Path(tmp)
        points = [
            ("write_4k", "a", HERE / "ssdconfig.xml", [1, 4, 8, 16, 32]),
            ("read_4k", "a", HERE / "ssdconfig_read.xml", [1, 4, 8, 16, 32]),
            ("write_4k", "b", HERE / "ssdconfig_topology_b.xml", [16, 32]),
        ]
        for workload, topology, cfg, zone_counts in points:
            for n in zone_counts:
                xml = gwc.build(workload, n, topology=topology)
                d = root / f"{workload}_{topology}_n{n}"
                result, stdout = run(cfg, xml, d)

                seq_viol = field(result, "Sequential_Write_Violations")
                bnd_viol = field(result, "Zone_Boundary_Violations")
                if seq_viol != "0" or bnd_viol != "0":
                    sys.exit(f"FATAL: ZNS violation(s) for {workload}/{topology} n={n}")

                gens = [int(x) for x in re.findall(r"total requests generated: (\d+)", stdout)]
                servs = [int(x) for x in re.findall(r"serviced:(\d+)", stdout)]
                if len(gens) != n or len(servs) != n:
                    sys.exit(f"FATAL: expected {n} flows' completion lines, found generated={len(gens)} serviced={len(servs)} for {workload}/{topology} n={n}")
                if any(g != s for g, s in zip(gens, servs)):
                    sys.exit(f"FATAL: a flow's generated != serviced for {workload}/{topology} n={n}")
                total_completed = sum(servs)

                max_concurrent = field(result, "Max_Concurrent_Active_Zones_Observed")
                if int(max_concurrent) != n:
                    sys.exit(f"FATAL: Max_Concurrent_Active_Zones_Observed={max_concurrent} != configured n_zones={n} for {workload}/{topology} -- concurrency not actually achieved as designed")

                bws = [float(x) for x in elem_all(result, "Bandwidth")]
                if len(bws) != n:
                    sys.exit(f"FATAL: expected {n} per-flow Bandwidth elements, found {len(bws)}")
                total_bw = sum(bws)

                active_channel_ids, active_chip_count = active_channels_and_chips(result)
                channels_engaged = len(active_channel_ids)

                lifetimes = [float(x) for x in elem_all(result, "Lifetime_Seconds")]
                run_lifetime = max(lifetimes)

                per_flow_qd = gwc.AGGREGATE_QD // n
                rows.append((workload, topology, n, per_flow_qd, total_completed, total_bw, run_lifetime,
                             channels_engaged, active_chip_count, max_concurrent))
                print(f"  {workload} topology={topology} n_zones={n}: total_completed={total_completed} "
                      f"total_bandwidth_bps={total_bw:.0f} lifetime_s={run_lifetime} "
                      f"channels_engaged={channels_engaged} active_flash_chips={active_chip_count} "
                      f"max_concurrent_active_zones={max_concurrent}")
    except BaseException:
        print(f"FAILED -- diagnostic logs preserved at: {tmp}", file=sys.stderr)
        raise
    shutil.rmtree(tmp, ignore_errors=True)

    regen_dir = HERE / "_regenerated"
    regen_dir.mkdir(exist_ok=True)
    out = regen_dir / "concurrent_zone_diagnostic.csv"
    with open(out, "w") as f:
        f.write("workload,topology,n_zones,per_flow_queue_depth,total_requests_completed,total_bandwidth_bps,lifetime_seconds,channels_engaged,active_flash_chips,max_concurrent_active_zones_observed,source_commit,binary_sha256\n")
        for workload, topology, n, qd, completed, bw, lifetime, chans, chips, maxc in rows:
            f.write(f"{workload},{topology},{n},{qd},{completed},{bw:.6f},{lifetime},{chans},{chips},{maxc},{COMMIT},{BIN_SHA256}\n")
    print(f"wrote {out} (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)")


if __name__ == "__main__":
    main()
