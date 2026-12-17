#!/usr/bin/env python3
"""The DPU stripe unit, `DPU_Parameter_Set/Stripe_Unit_Sectors`, on a running simulator.

WHAT IT IS FOR.  JBOF and SplitFTLSimple stripe the aggregate namespace across
the backend SSDs one logical page at a time, so a 16.5 MiB MoE expert (33,792
sectors) is spread over every SSD and "one expert per SSD" -- the placement the
DPU study needs -- cannot be expressed.  `Stripe_Unit_Sectors = S` widens the
round-robin unit to S sectors (a whole number of pages): sector h lands on SSD
(h // S) mod N.  0, the default, is the per-page stripe, unchanged.

The arithmetic is proved exhaustively in tests/unit/test_dpu_stripe_unit_mapping.cpp.
This file checks what only a running simulator can show:

  A. DEFAULT UNCHANGED.  No element and `0` produce byte-identical result
     documents and the same builder line; a one-page unit is identical too once
     the configuration digest (which must differ: it is a different
     configuration) is set aside.  The result document gains no attribute.
  B. EXPERT PER SSD.  Whole 33,792-sector writes of units 0, 1, 2 and 4 on four
     SSDs program 2, 1, 1 and 0 units' worth of pages on SSDs 0..3; the default
     stripe spreads the same four writes evenly.  Both external modes.
  C. EVERY SECTOR OF A UNIT.  Single-sector writes at the first, second, last
     and interior sectors and pages of units 5 and 10 reach SSDs 1 and 2 and
     nothing else.
  D. BOUNDARY-SPANNING COMMANDS.  A command crossing a unit boundary is cut
     there, each side reaches its own SSD, and the host still sees exactly one
     completion.
  E. INVALID VALUES REJECTED by name: not a whole number of pages, not a whole
     number at all, larger than a backend, wider than 32 bits.
  F. THE DIGEST.  Absent and 0 digest the same; a nonzero unit is a different
     physical configuration and digests differently.
  G. PRECONDITIONING still populates exactly its target over the striped
     namespace.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
BASE_CFG = REPO / "tests" / "nvme" / "common" / "base_ssdconfig.xml"

GEOMETRY = {
    "Flash_Channel_Count": 4,
    "Chip_No_Per_Channel": 1,
    "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 128,
    "Page_No_Per_Block": 512,
}
PAGE_BYTES = 16384
SECTOR = 512
K = PAGE_BYTES // SECTOR          # 32 sectors per page
EXPERT = 33792                    # one DeepSeek-V2-Lite expert, 16.5 MiB
P = EXPERT // K                   # 1056 pages per stripe unit
W, R = 0, 1
MODES = ("JBOF", "SplitFTLSimple")
ABSENT = None                     # no <Stripe_Unit_Sectors> element at all


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def workload_xml(occupancy: int = 0) -> str:
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_Trace_Based>
			<Priority_Class>HIGH</Priority_Class>
			<Stream_Details>
				<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
				<Channel_IDs>0,1,2,3</Channel_IDs><Chip_IDs>0</Chip_IDs>
				<Die_IDs>0</Die_IDs><Plane_IDs>0,1</Plane_IDs>
				<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>
				<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
				<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
				<Host_Request_Submission_Delay>1000</Host_Request_Submission_Delay>
			</Stream_Details>
			<File_Path>t.trace</File_Path>
			<Percentage_To_Be_Executed>100</Percentage_To_Be_Executed>
			<Relay_Count>1</Relay_Count>
			<Time_Unit>MICROSECOND</Time_Unit>
			<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
			<FDPPlacementHandle>0</FDPPlacementHandle>
		</IO_Flow_Parameter_Set_Trace_Based>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def run(binary: Path, root: Path, name: str, ops, *, stripe, mode: str = "JBOF",
        devices: int = 4, occupancy: int = 0, timeout: int = 900) -> dict:
    """`stripe` is the literal element text, or ABSENT for no element."""
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{mode}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    extra = f"\t<JBOF_Logical_Page_Size>{PAGE_BYTES}</JBOF_Logical_Page_Size>\n"
    if stripe is not ABSENT:
        extra += f"\t\t\t<Stripe_Unit_Sectors>{stripe}</Stripe_Unit_Sectors>\n"
    cfg = cfg.replace("</DPU_Parameter_Set>", extra + "\t\t</DPU_Parameter_Set>", 1)
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 f"<Enabled_Preconditioning>{'true' if occupancy > 0 else 'false'}</Enabled_Preconditioning>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)

    rows, t = [], 0
    for lba, size, op in ops:
        t += 200
        rows.append(f"{t} 0 {lba} {size} {op}")
    (d / "t.trace").write_text("\n".join(rows) + "\n")
    (d / "workload.xml").write_text(workload_xml(occupancy))

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d,
                            timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": "", "engine": None, "devices": []}

    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    engine = None
    m = re.search(r"<DPU\.RequestEngine\b([^>]*)>", xml)
    if m:
        engine = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))
    per_device = []
    for section in re.finditer(r"<(SSDDevice_\d+)\.FTL\b([^>]*)>", xml):
        a = dict(re.findall(r'(\w+)="([^"]*)"', section.group(2)))
        per_device.append((int(a.get("Issued_UserIO_Flash_Read_Transaction", 0)),
                           int(a.get("Issued_UserIO_Flash_Program_Transaction", 0))))
    digest = re.search(r'<Physical_Configuration_Provenance\b[^>]*\bDigest="([^"]*)"', xml)
    n = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    builder = re.search(r"^(JBOF|SplitFTLSimple): \d+ backend SSDs.*$", out, flags=re.M)
    return {"rc": rc, "out": out, "xml": xml, "engine": engine, "devices": per_device,
            "programs": [d[1] for d in per_device],
            "touched": [d[0] + d[1] for d in per_device],
            "digest": digest.group(1) if digest else None,
            "builder": builder.group(0) if builder else None,
            "generated": int(n.group(1)) if n else None,
            "served": int(n.group(2)) if n else None}


def without_digest(xml: str) -> str:
    return re.sub(r"^\s*<Physical_Configuration_Provenance\b[^\n]*\n", "", xml, flags=re.M)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-dpu-stripe-"))
    try:
        N = 4

        # ---- A. the default is unchanged ---------------------------------------
        # Multi-page, unaligned, both directions: enough traffic that any change
        # in routing, timing or counters would show in the document.
        mixed = [(0, 6 * K, W), (3, 5 * K, W), (K // 2, 3 * K, R), (17 * K + 5, 9, W),
                 (EXPERT - K, 2 * K, W), (EXPERT - 3, 6, R)]
        for mode in MODES:
            absent = run(binary, root, f"a_absent_{mode}", mixed, stripe=ABSENT, mode=mode, devices=N)
            zero = run(binary, root, f"a_zero_{mode}", mixed, stripe="0", mode=mode, devices=N)
            page = run(binary, root, f"a_page_{mode}", mixed, stripe=str(K), mode=mode, devices=N)
            if not r.check(all(x["rc"] == 0 and x["xml"] for x in (absent, zero, page)),
                           f"A {mode}: absent, 0 and one-page stripe units all run",
                           f"rc={absent['rc']},{zero['rc']},{page['rc']}"):
                continue
            r.check(absent["xml"] == zero["xml"],
                    f"A {mode}: <Stripe_Unit_Sectors>0 gives a result document byte-identical to "
                    f"no element at all, digest included")
            r.check(absent["builder"] == zero["builder"] and absent["builder"] is not None
                    and "stripe unit" not in absent["builder"],
                    f"A {mode}: and the same builder line, with no stripe clause",
                    f"{absent['builder']!r} vs {zero['builder']!r}")
            r.check("Stripe_Unit_Sectors" not in absent["xml"],
                    f"A {mode}: the default result document carries no Stripe_Unit_Sectors attribute")
            r.check(without_digest(page["xml"]) == without_digest(absent["xml"]),
                    f"A {mode}: a one-page unit ({K} sectors) routes, times and counts exactly as the "
                    f"default -- identical document apart from the configuration digest")

        # ---- B. one expert per SSD ---------------------------------------------
        experts = [0, 1, 2, 4]
        ops = [(u * EXPERT, EXPERT, W) for u in experts]
        for mode in MODES:
            striped = run(binary, root, f"b_striped_{mode}", ops, stripe=str(EXPERT), mode=mode, devices=N)
            default = run(binary, root, f"b_default_{mode}", ops, stripe=ABSENT, mode=mode, devices=N)
            if not r.check(striped["rc"] == 0 and default["rc"] == 0 and striped["engine"] is not None,
                           f"B {mode}: four whole-expert writes run under both stripes",
                           f"rc={striped['rc']},{default['rc']}"):
                continue
            want = [0] * N
            for u in experts:
                want[u % N] += P
            r.check(striped["programs"] == want,
                    f"B {mode}: with Stripe_Unit_Sectors={EXPERT}, units 0,1,2,4 program "
                    f"{want} pages on SSDs 0..3 -- unit u on SSD u mod {N}, whole",
                    f"observed {striped['programs']}")
            even = [len(experts) * P // N] * N
            r.check(default["programs"] == even,
                    f"B {mode}: the default per-page stripe spreads the same writes evenly, {even}",
                    f"observed {default['programs']}")
            e = striped["engine"]
            r.check(e.get("Stripe_Unit_Sectors") == str(EXPERT)
                    and e.get("Blocks_Per_Page") == str(K)
                    and e.get("Fragments") == str(len(experts) * P)
                    and e.get("Host_Requests") == e.get("Parent_Completions") == str(len(experts)),
                    f"B {mode}: the engine reports the stripe unit, still cuts per page "
                    f"({len(experts) * P} fragments) and completes each host write exactly once", f"{e}")
            r.check(striped["generated"] == striped["served"] == len(experts),
                    f"B {mode}: the host saw every write complete",
                    f"generated {striped['generated']} serviced {striped['served']}")
            r.check(striped["builder"] is not None
                    and f"stripe unit {EXPERT} sectors ({P} pages)" in striped["builder"],
                    f"B {mode}: the builder line names the stripe unit", f"{striped['builder']!r}")

        # ---- C. every sector of a unit -----------------------------------------
        offsets = [0, 1, K - 1, K, K + 1, EXPERT // 2, EXPERT - K, EXPERT - K - 1, EXPERT - 1]
        ops = [(u * EXPERT + o, 1, W) for u in (5, 10) for o in offsets]
        res = run(binary, root, "c_sectors", ops, stripe=str(EXPERT), devices=N)
        if r.check(res["rc"] == 0, "C: single-sector writes inside units 5 and 10 run", f"rc={res['rc']}"):
            touched = [i for i, x in enumerate(res["touched"]) if x > 0]
            r.check(touched == [1, 2],
                    "C: first, second, page-edge, middle and last sectors of unit 5 reach SSD 1 and of "
                    "unit 10 reach SSD 2 -- and no other SSD sees any flash transaction",
                    f"per-SSD reads+programs {res['touched']}")
            r.check(res["generated"] == res["served"] == len(ops),
                    "C: every single-sector write completed", f"{res['generated']}/{res['served']}")

        # ---- D. commands that cross a stripe boundary --------------------------
        cases = [
            ("aligned, two pages either side of the 4/5 boundary", 5 * EXPERT - 2 * K, 4 * K, 4, [2, 2, 0, 0]),
            ("unaligned, three sectors either side of 4/5", 5 * EXPERT - 3, 6, 2, [1, 1, 0, 0]),
            ("the fold: unit 7 (SSD 3) into unit 8 (SSD 0)", 8 * EXPERT - K, 2 * K, 2, [1, 0, 0, 1]),
        ]
        for label, start, length, frags, want in cases:
            res = run(binary, root, f"d_{start}_{length}", [(start, length, W)], stripe=str(EXPERT), devices=N)
            if not r.check(res["rc"] == 0 and res["engine"] is not None, f"D {label}: runs",
                           f"rc={res['rc']}"):
                continue
            e = res["engine"]
            r.check(e.get("Fragments") == str(frags) and res["programs"] == want,
                    f"D {label}: {frags} page fragment(s), programming {want} pages on SSDs 0..3",
                    f"fragments {e.get('Fragments')}, programs {res['programs']}")
            r.check(e.get("Host_Requests") == e.get("Parent_Completions") == "1"
                    and res["generated"] == res["served"] == 1,
                    f"D {label}: one host command in, exactly one completion out",
                    f"{e}, generated {res['generated']} serviced {res['served']}")

        # ---- E. invalid values are rejected by name ----------------------------
        bad = [
            (str(K + 1), "not a whole number of 32-sector"),
            ("100", "not a whole number of 32-sector"),
            (str(EXPERT + 16), "not a whole number of 32-sector"),
            ("-1", "not a whole number of 512-byte sectors"),
            ("1.5", "not a whole number of 512-byte sectors"),
            ("33792s", "not a whole number of 512-byte sectors"),
            ("abc", "not a whole number of 512-byte sectors"),
            ("", "not a whole number of 512-byte sectors"),
            ("99999999999", "does not fit in 32 bits"),
            (str(K * 100000000), "not even one stripe unit fits"),
        ]
        for mode in MODES:
            for i, (value, needle) in enumerate(bad):
                res = run(binary, root, f"e_{mode}_{i}", [(0, K, W)], stripe=value,
                          mode=mode, devices=N)
                r.check(res["rc"] not in (0, "TIMEOUT") and needle in res["out"]
                        and "Stripe_Unit_Sectors" in res["out"],
                        f"E {mode}: Stripe_Unit_Sectors={value!r} is refused, naming the parameter "
                        f"and why ({needle!r})",
                        f"rc={res['rc']} tail={res['out'][-240:]!r}")

        # ---- F. the configuration digest ---------------------------------------
        da = run(binary, root, "f_absent", [(0, K, W)], stripe=ABSENT, devices=N)
        dz = run(binary, root, "f_zero", [(0, K, W)], stripe="0", devices=N)
        ds = run(binary, root, "f_stripe", [(0, K, W)], stripe=str(EXPERT), devices=N)
        r.check(da["digest"] is not None and da["digest"] == dz["digest"] != ds["digest"],
                "F: absent and 0 have the same physical-configuration digest; a 33792-sector unit "
                "has a different one", f"{da['digest']} {dz['digest']} {ds['digest']}")

        # ---- G. preconditioning over the striped namespace ---------------------
        for mode in MODES:
            res = run(binary, root, f"g_{mode}", [(0, K, R)], stripe=str(EXPERT), mode=mode,
                      devices=2, occupancy=40)
            m = re.search(r"Preconditioned enclosure stream \d+: requested 40% of (\d+) aggregate "
                          r"logical pages, target (\d+), populated (\d+)", res["out"])
            r.check(res["rc"] == 0 and m is not None and m.group(2) == m.group(3),
                    f"G {mode}: 40% preconditioning with a {EXPERT}-sector unit populates exactly its "
                    f"target over whole stripe rows",
                    m.group(0) if m else res["out"][-240:])

        # ---- one SSD: a stripe unit is a no-op on the mapping ------------------
        one = run(binary, root, "n1", [(3 * EXPERT - K, 2 * K, W)], stripe=str(EXPERT), devices=1)
        r.check(one["rc"] == 0 and one["programs"] == [2] and one["generated"] == one["served"] == 1,
                "N=1: a striped one-backend enclosure is a pass-through -- the boundary-crossing write "
                "lands on the only SSD", f"rc={one['rc']} programs={one['programs']}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 78)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    print("=" * 78)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
