#!/usr/bin/env python3
"""Quick WARP Figure 5 demonstration: runs the real multi-producer FDP
mechanism at the smallest reference geometry (128 blocks/plane),
at two reference overwrite multiples (M=1 and M=6 -- both points
on the full 128-block reference curve, see reference_campaign/), for all three placement
conditions. Writes results.csv and ruh_attribution.csv; fails loudly on
any simulator error or accounting mismatch. See README.md's "The full
reference campaign" section for the complete 11-point, multi-seed
campaign this quick run does not repeat and does not reproduce -- that
campaign's own raw per-run data is not included in this repository (see
reference_campaign/PROVENANCE.md).
"""
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from warp_lib import (workload_xml, ssdconfig_xml, boundary_attrs, ftl_attrs,
                       gc_copies_per_ruh, generated_identity, ws_pages_for,
                       quota_for, PAGE_SECTORS, PAGES_PER_BLOCK, BLOCKS,
                       PLACEMENT, COND_LABEL)

M_SET = [1, 6]
HERE = Path(__file__).parent


def run_one(binary: Path, d: Path, config_name: str, M: float):
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(ssdconfig_xml(BLOCKS))
    (d / "workload.xml").write_text(workload_xml(config_name, M, BLOCKS))
    p = subprocess.run([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                        cwd=d, stdin=subprocess.DEVNULL, capture_output=True,
                        text=True, timeout=300)
    (d / "stdout.log").write_text(p.stdout)
    (d / "stderr.log").write_text(p.stderr)
    if p.returncode != 0:
        sys.exit(f"FATAL: MQSim exited {p.returncode} for {config_name} M={M}\n"
                  f"stderr:\n{p.stderr}")
    if p.stderr.strip():
        sys.exit(f"FATAL: unexpected stderr for {config_name} M={M}:\n{p.stderr}")
    xmlf = d / "workload_scenario_1.xml"
    if not xmlf.exists():
        sys.exit(f"FATAL: no result document for {config_name} M={M}")
    return xmlf.read_text()


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: run_matrix.py /path/to/MQSim")
    binary = Path(sys.argv[1]).resolve()
    if not binary.is_file():
        sys.exit(f"error: '{binary}' is not an executable MQSim binary")

    ws_pages = ws_pages_for(BLOCKS)
    total_pages = BLOCKS * PAGES_PER_BLOCK
    device_bytes = total_pages * PAGE_SECTORS * 512

    rows = []
    ruh_rows = []

    tmp = tempfile.mkdtemp(prefix="mqsim-ex11-")
    try:
        root = Path(tmp)
        for cfg in PLACEMENT:
            for M in M_SET:
                overwrite_quota = quota_for(M, BLOCKS)
                d = root / cfg / f"M{M}"
                print(f"running {COND_LABEL[cfg]} M={M} ...", file=sys.stderr)
                xml = run_one(binary, d, cfg, M)

                boundaries = boundary_attrs(xml)
                if not boundaries:
                    sys.exit(f"FATAL: no PhaseBoundary reported for {cfg} M={M}")
                terms = [b for b in boundaries if b.get("Terminal") == "true"]
                bt = terms[0] if terms else boundaries[-1]

                producers = generated_identity(xml)
                all_reconciled = all(p["generated"] == p["serviced"] for p in producers.values())
                if not all_reconciled:
                    sys.exit(f"FATAL: generated != serviced for some producer at {cfg} M={M}: {producers}")
                if bt.get("Outstanding_Work_Zero") != "true":
                    sys.exit(f"FATAL: device not quiesced at end of run for {cfg} M={M}")

                du = int(bt["Issued_UserIO_Program"])
                dg = int(bt["Issued_GC_Program"])
                dm = int(bt["Issued_Mapping_Program"])
                waf = (du + dg + dm) / du if du else None

                written_bytes = du * PAGE_SECTORS * 512
                rhmw = written_bytes / device_bytes
                expected_rhmw = 0.25 * (1 + 2 * M)
                if abs(rhmw - expected_rhmw) > 1e-9:
                    sys.exit(f"FATAL: rHMW mismatch for {cfg} M={M}: got {rhmw}, expected {expected_rhmw}")

                ftl = ftl_attrs(xml)
                ruh = gc_copies_per_ruh(xml)
                no_ruh = int(ftl.get("GC_Copies_No_RUH", 0))

                print(f"  OK  rHMW={rhmw:.3f}  WAF={waf:.6f}  "
                      f"GC_Copies_per_RUH={ruh}  GC_Copies_No_RUH={no_ruh}", file=sys.stderr)

                rows.append({
                    "condition": cfg, "condition_label": COND_LABEL[cfg], "M": M,
                    "rhmw": rhmw, "waf": waf,
                    "total_generated": sum(p["generated"] for p in producers.values()),
                    "total_serviced": sum(p["serviced"] for p in producers.values()),
                    "total_gc_executions": int(ftl.get("Total_GC_Executions", -1)),
                    "gc_copies_no_ruh": no_ruh,
                })
                for handle, count in sorted(ruh.items()):
                    ruh_rows.append({"condition": cfg, "condition_label": COND_LABEL[cfg],
                                      "M": M, "ruh_handle": handle, "gc_page_copies": count})
    except BaseException:
        print(f"FAILED -- diagnostic logs preserved at: {tmp}", file=sys.stderr)
        raise
    shutil.rmtree(tmp, ignore_errors=True)

    # Written to a dedicated, untracked _regenerated/ directory -- NEVER to
    # the committed results.csv/ruh_attribution.csv directly; only
    # tests/build/update_example_reference.py --confirm may replace the
    # committed reference.
    regen_dir = HERE / "_regenerated"
    regen_dir.mkdir(exist_ok=True)

    with open(regen_dir / "results.csv", "w") as f:
        f.write("condition,condition_label,M,rhmw,waf,total_generated,total_serviced,total_gc_executions,gc_copies_no_ruh\n")
        for r in rows:
            f.write(f"{r['condition']},{r['condition_label']},{r['M']},{r['rhmw']},{r['waf']},"
                    f"{r['total_generated']},{r['total_serviced']},{r['total_gc_executions']},{r['gc_copies_no_ruh']}\n")

    with open(regen_dir / "ruh_attribution.csv", "w") as f:
        f.write("condition,condition_label,M,ruh_handle,gc_page_copies\n")
        for r in ruh_rows:
            f.write(f"{r['condition']},{r['condition_label']},{r['M']},{r['ruh_handle']},{r['gc_page_copies']}\n")

    print(f"\nwrote {regen_dir / 'results.csv'} (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)", file=sys.stderr)
    print(f"wrote {regen_dir / 'ruh_attribution.csv'}", file=sys.stderr)


if __name__ == "__main__":
    main()
