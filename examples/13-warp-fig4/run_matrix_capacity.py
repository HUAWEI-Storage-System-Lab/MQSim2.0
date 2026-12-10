#!/usr/bin/env python3
"""PRIMARY study: WARP Figure 4(b-d) capacity-proportion campaign.

Runs the real multi-producer FDP mechanism -- two producers (SEQ, RND)
sharing one physical MQSim stream, disjoint LBA ranges -- across three
LOGICAL-CAPACITY proportions (90:10, 50:50, 10:90 sequential:random
region-size share, matching the paper's own Figure 4(b-d) caption, which
names this quantity "capacity proportion"), two placement conditions
(FDP: separated RUHs; NoFDP: both producers unhinted, resolved to the
device's internal default RUH), six cumulative-write checkpoints, and two
independent seed pairs -- 72 simulator runs total. The host-written-byte
split between SEQ and RND is held at a constant, controlled 50:50 at
every capacity proportion (capacity_write_quota in warp4_lib.py) -- this
study's own deliberate control, not a documented paper property. Writes
results.csv and ruh_attribution.csv. See README.md for the full
methodology and what distinguishes this from the separate, preserved
write-volume-mix study (run_matrix_writemix.py).

Every gate below is an executable check, not a prose claim:
  Gate A (logical correctness):   generated == serviced for every producer,
                                   for every run; no run is silently excluded.
  Gate B (physical placement):    FDP's GC copies must land under at least
                                   the two producers' own handles and under
                                   no third handle; NoFDP's GC copies must
                                   land ENTIRELY under the device's single
                                   default handle (10) -- never split.
  Gate C (non-vacuous GC):        at least one GC execution and at least one
                                   attributed GC page copy must occur in
                                   every run -- a zero-GC run would prove
                                   nothing about physical co-location.
  Gate D (controlled comparison):  Issued_UserIO_Flash_Program_Transaction
                                   must equal the exact requested total at
                                   every run (the same accounting check
                                   that caught the original write-mix
                                   study's zero-slack defect during its own
                                   development -- re-verified here at an
                                   even smaller, 41-page worst-case region
                                   via a pilot before this campaign ran;
                                   see README.md's "Accounting safeguards"
                                   section).
A run that fails any gate aborts the whole script -- nothing partial is
ever written to results.csv.
"""
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from warp4_lib import (workload_xml_capacity, ssdconfig_xml, ftl_attrs, gc_copies_per_ruh,
                        generated_identity, total_pages, capacity_region_pages,
                        capacity_write_quota, PAGE_SECTORS, BLOCKS)

HERE = Path(__file__).parent

TOTALS = [1024, 2048, 4096, 6144, 8192, 12288]   # cumulative-write checkpoints; same
                                                   # range as the write-mix study -- see
                                                   # README.md for the resulting rHMW values
CAPACITY_SPLITS = [0.9, 0.5, 0.1]                 # SEQ's share of the combined 408-page
                                                   # footprint -- panels (b),(c),(d)
PLACEMENTS = {"FDP": (1, 2), "NoFDP": ("NONE", "NONE")}
SEED_PAIRS = [(111, 222, 333, 444), (777, 888, 999, 123)]
DEVICE_BYTES = total_pages(BLOCKS) * PAGE_SECTORS * 512


def run_one(binary: Path, d: Path, total, split, placement, seed_pair):
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(ssdconfig_xml(BLOCKS))
    (d / "workload.xml").write_text(workload_xml_capacity(total, split, placement, seed_pair, BLOCKS))
    p = subprocess.run([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                        cwd=d, stdin=subprocess.DEVNULL, capture_output=True,
                        text=True, timeout=180)
    (d / "stdout.log").write_text(p.stdout)
    (d / "stderr.log").write_text(p.stderr)
    label = f"total={total} split={split} placement={placement} seed={seed_pair}"
    if p.returncode != 0:
        sys.exit(f"FATAL: MQSim exited {p.returncode} for {label}\nstderr:\n{p.stderr}")
    if p.stderr.strip():
        sys.exit(f"FATAL: unexpected stderr for {label}:\n{p.stderr}")
    xmlf = d / "workload_scenario_1.xml"
    if not xmlf.exists():
        sys.exit(f"FATAL: no result document for {label}")
    return xmlf.read_text(), label


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: run_matrix_capacity.py /path/to/MQSim")
    binary = Path(sys.argv[1]).resolve()
    if not binary.is_file():
        sys.exit(f"error: '{binary}' is not an executable MQSim binary")

    rows = []
    ruh_rows = []
    t_start = time.time()

    tmp = tempfile.mkdtemp(prefix="mqsim-ex13-capacity-")
    try:
        root = Path(tmp)
        for split in CAPACITY_SPLITS:
            seq_pages, rnd_pages = capacity_region_pages(split)
            for cond_name, placement in PLACEMENTS.items():
                for total in TOTALS:
                    seq_req, rnd_req = capacity_write_quota(total)
                    for seed_idx, seed_pair in enumerate(SEED_PAIRS):
                        d = root / f"c{split}" / cond_name / f"t{total}" / f"s{seed_idx}"
                        print(f"running split={split} (seq={seq_pages}p rnd={rnd_pages}p) "
                              f"{cond_name} total={total} seed_idx={seed_idx} ...", file=sys.stderr)
                        xml, label = run_one(binary, d, total, split, placement, seed_pair)

                        producers = generated_identity(xml)
                        if set(producers) != {"SEQ", "RND"}:
                            sys.exit(f"FATAL: expected producers SEQ and RND, got {set(producers)} for {label}")
                        for pid, counts in producers.items():
                            if counts["generated"] != counts["serviced"]:
                                sys.exit(f"FATAL: Gate A failed -- {pid} generated="
                                          f"{counts['generated']} != serviced={counts['serviced']} for {label}")
                        if producers["SEQ"]["generated"] != seq_req or producers["RND"]["generated"] != rnd_req:
                            sys.exit(f"FATAL: Gate A failed -- expected SEQ={seq_req} RND={rnd_req} "
                                     f"but got {producers} for {label}")
                        total_gen = sum(c["generated"] for c in producers.values())
                        total_serv = sum(c["serviced"] for c in producers.values())
                        if total_gen != total or total_serv != total:
                            sys.exit(f"FATAL: Gate A failed -- requested total={total} but "
                                     f"generated={total_gen} serviced={total_serv} for {label}")

                        ftl = ftl_attrs(xml)
                        du = int(ftl.get("Issued_UserIO_Flash_Program_Transaction", -1))
                        dg = int(ftl.get("Issued_GC_Flash_Program_Transaction", -1))
                        dm = int(ftl.get("Issued_Mapping_Flash_Program_Transaction", -1))
                        if du != total:
                            sys.exit(f"FATAL: Gate D failed -- Issued_UserIO_Flash_Program_Transaction="
                                     f"{du} != requested total={total} for {label} (host-level completion "
                                     f"did not reach matching physical write volume)")
                        waf = (du + dg + dm) / du

                        gc_exec = int(ftl.get("Total_GC_Executions", -1))
                        ruh = gc_copies_per_ruh(xml)
                        no_ruh = int(ftl.get("GC_Copies_No_RUH", 0))
                        total_ruh_copies = sum(ruh.values()) + no_ruh
                        if gc_exec <= 0 or total_ruh_copies <= 0:
                            sys.exit(f"FATAL: Gate C failed -- non-vacuous GC required but "
                                     f"Total_GC_Executions={gc_exec}, total attributed copies="
                                     f"{total_ruh_copies} for {label}")

                        seq_h, rnd_h = placement
                        if cond_name == "FDP":
                            allowed = {h for h in (seq_h, rnd_h) if isinstance(h, int)}
                            if not set(ruh.keys()) <= allowed:
                                sys.exit(f"FATAL: Gate B failed -- FDP run attributed GC copies to "
                                         f"handle(s) {set(ruh.keys()) - allowed}, outside its own "
                                         f"{allowed} for {label}: {ruh}")
                        else:  # NoFDP
                            if set(ruh.keys()) - {10}:
                                sys.exit(f"FATAL: Gate B failed -- NoFDP run attributed GC copies to "
                                         f"non-default handle(s) {set(ruh.keys()) - {10}} for {label}: "
                                         f"{ruh} -- shared placement was not actually shared")

                        rhmw = du * PAGE_SECTORS * 512 / DEVICE_BYTES
                        print(f"  OK  rHMW={rhmw:.3f}  WAF={waf:.6f}  GC_Copies_per_RUH={ruh}  "
                              f"GC_Copies_No_RUH={no_ruh}", file=sys.stderr)

                        rows.append({
                            "capacity_split_seq": split, "seq_pages": seq_pages, "rnd_pages": rnd_pages,
                            "condition": cond_name, "total_requests": total,
                            "seq_requests": seq_req, "rnd_requests": rnd_req,
                            "seed_idx": seed_idx, "rhmw": rhmw, "waf": waf,
                            "total_generated": total_gen, "total_serviced": total_serv,
                            "total_gc_executions": gc_exec,
                            "total_wl_executions": int(ftl.get("Total_WL_Executions", -1)),
                            "gc_copies_no_ruh": no_ruh,
                        })
                        for handle, count in sorted(ruh.items()):
                            ruh_rows.append({"capacity_split_seq": split, "condition": cond_name,
                                              "total_requests": total, "seed_idx": seed_idx,
                                              "ruh_handle": handle, "gc_page_copies": count})
    except BaseException:
        print(f"FAILED -- diagnostic logs preserved at: {tmp}", file=sys.stderr)
        raise
    shutil.rmtree(tmp, ignore_errors=True)

    # _regenerated/ -- never the committed path directly; see
    # docs/EXAMPLE_VERIFICATION.md.
    regen_dir = HERE / "_regenerated"
    regen_dir.mkdir(exist_ok=True)

    with open(regen_dir / "results.csv", "w") as f:
        f.write("# binary_sha256=" + __import__("hashlib").sha256(binary.read_bytes()).hexdigest() + "\n")
        f.write("capacity_split_seq,seq_pages,rnd_pages,condition,total_requests,seq_requests,"
                "rnd_requests,seed_idx,rhmw,waf,total_generated,total_serviced,"
                "total_gc_executions,total_wl_executions,gc_copies_no_ruh\n")
        for r in rows:
            f.write(f"{r['capacity_split_seq']},{r['seq_pages']},{r['rnd_pages']},{r['condition']},"
                    f"{r['total_requests']},{r['seq_requests']},{r['rnd_requests']},{r['seed_idx']},"
                    f"{r['rhmw']},{r['waf']},{r['total_generated']},{r['total_serviced']},"
                    f"{r['total_gc_executions']},{r['total_wl_executions']},{r['gc_copies_no_ruh']}\n")

    with open(regen_dir / "ruh_attribution.csv", "w") as f:
        f.write("capacity_split_seq,condition,total_requests,seed_idx,ruh_handle,gc_page_copies\n")
        for r in ruh_rows:
            f.write(f"{r['capacity_split_seq']},{r['condition']},{r['total_requests']},{r['seed_idx']},"
                    f"{r['ruh_handle']},{r['gc_page_copies']}\n")

    print(f"\nwrote {regen_dir / 'results.csv'} ({len(rows)} rows) (NOT the committed reference)", file=sys.stderr)
    print(f"wrote {regen_dir / 'ruh_attribution.csv'} ({len(ruh_rows)} rows)", file=sys.stderr)
    print(f"total wall time: {time.time() - t_start:.1f}s", file=sys.stderr)


if __name__ == "__main__":
    main()
