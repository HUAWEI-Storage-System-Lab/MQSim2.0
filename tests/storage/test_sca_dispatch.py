#!/usr/bin/env python3
"""M1.3 Stage B: ONFI 6.0 SCA dispatch/event integration, end to end.

WHAT THIS FILE IS THE END-TO-END COUNTERPART TO.  The pure timing-formula
values (ReadCANDTime/ProgramCANDTime/EraseCANDTime/WriteDataInSetupTime/
SuspendCANDTime, all hand-derived from ONFI 6.0 Table 5-9) are pinned
independently in tests/unit/test_onfi_timing_profiles.cpp's caseSCADurations,
exactly like test_onfi_public_config.py is the end-to-end counterpart of that
file's Conventional cases. This file does NOT re-derive those nanosecond
values; it drives the real dispatch engine (NVMPHYONFINVDDR2's SCA path,
SCAChannelArbiter, the TSU) through the actual built binary and checks the
DETERMINISTIC, PROTOCOL-LEVEL CONSEQUENCES of correct resource arbitration:
every request serviced, the right command-type counters incremented, no
forbidden error signature, and no hang -- "do not infer correctness merely
from successful completion" is honoured by cross-checking the *kind* of
command issued (single/multiplane/one-shot/suspend/copyback), not just rc==0.

SCOPE NOTE ON "PAUSE" (corrected by the M1.4 audit -- see that report's Task 4).
SCAChannelArbiter's PauseDQBurst/IsDQBurstPaused/GetPausedRemainingTime
(Stage A, unit-tested standalone in test_sca_channel_arbiter.cpp) are NOT
called anywhere in Stage B's dispatch integration. The M1.3 deliverable
originally claimed this queue-and-resume behaviour was "externally
indistinguishable from the spec's SCP-then-SCE sequence" -- THAT CLAIM WAS
WRONG and is retracted. ONFI 6.0 Sec 5.9.2 lets a controller pause a data
burst at a boundary IT CHOOSES, including mid-page, freeing the DQ bus for
another LUN immediately and resuming the remainder later; this
implementation never interrupts a burst once dispatched (every SimEvent in
MQSim's execution core, Conventional's own combined command+data event
included, is atomic once started) -- a blocked LUN's worst-case wait is the
FULL remaining duration of whichever burst currently holds the DQ bus, not
the smaller interval real SCP/SCE pausing could achieve. This is command-
granularity DQ-bus sharing, not hardware burst preemption, and must not be
described as equivalent to it. Sections E/F/G below exercise the
queue-and-resume path itself (every deferred command still completes, i.e.
no stranding) -- that correctness property, not pause/resume equivalence, is
what they demonstrate.

GEOMETRY.  One channel, 2 chips, 2 dies per chip (4 LUNs sharing one CA bus
and one DQ bus -- the minimum geometry that can exhibit cross-LUN contention
at all), 2 planes per die (for multiplane), small block/page counts to keep
every cell fast. ONFI_Timing_Mode 21 (3200 MT/s) unless a case states
otherwise.
"""
from __future__ import annotations

import argparse
import re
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
BASE_WL = REPO / "tests" / "nvme" / "common" / "base_workload.xml"
GC_CFG = HERE / "fixtures" / "gc_pressure.ssdconfig.xml"
GC_WL = HERE / "fixtures" / "gc_pressure.workload.xml"

GEOMETRY = {
    "Flash_Channel_Count": 1,
    "Chip_No_Per_Channel": 2,
    "Die_No_Per_Chip": 2,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 64,
    "Page_No_Per_Block": 64,
}
SCA_LINES = ("\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
             "\t\t\t<ONFI_Protocol_Mode>SCA</ONFI_Protocol_Mode>\n"
             "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n")

# Busy-die / busy-CA-bus guard text from NVMPHYONFINVDDR2's SCA dispatch
# (sendCommandToChipSCA), plus the same cross-cutting guards N-48 and others
# already watch for. None of these should ever fire under correct resource
# arbitration, whatever the contention level.
FORBIDDEN = (
    ("command was issued to a die that is already busy",
     "the same-LUN dependency gate was bypassed -- a second command reached a busy die"),
    ("starting communication on a busy CA bus",
     "a command was dispatched while a different LUN still owned the CA bus"),
    ("active-die count is already zero",
     "the chip's active-die count underflowed -- suspend and resume did not balance"),
    ("whose command has already finished",
     "a stale suspension reached the chip after its command had retired"),
    ("Segmentation fault", "the run crashed"),
    ("Inconsistency in the global mapping table",
     "a page that was never programmed reached the mapping table"),
)


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        if not ok:
            print(f"  FAIL  {what}\n          {detail}")
        else:
            print(f"  PASS  {what}")
        return ok


def base_configs(requests: int, occupancy: int = 0) -> tuple[str, str]:
    cfg = BASE_CFG.read_text()
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    cfg = re.sub(r"<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>",
                 "<Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>\n" + SCA_LINES, cfg)
    cfg = re.sub(r"\s*<Channel_Transfer_Rate>\d+</Channel_Transfer_Rate>\n", "\n", cfg)
    wl = BASE_WL.read_text()
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", wl)
    wl = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>", wl)
    wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0</Channel_IDs>", wl)
    # TURNED_OFF, not the base fixture's WRITE_CACHE: this file's write
    # sections check flash-level command counters (Issued_*_Program_CMD),
    # which a dirty write-back cache would otherwise absorb indefinitely at
    # these small request counts (the cache is sized for a much larger,
    # throughput-oriented fixture) -- a fixture property, not something SCA
    # dispatch has any say over.
    wl = re.sub(r"<Device_Level_Data_Caching_Mode>\w+</Device_Level_Data_Caching_Mode>",
                "<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>", wl)
    return cfg, wl


def with_ids(wl: str, *, chips: str, dies: str, planes: str) -> str:
    wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", f"<Chip_IDs>{chips}</Chip_IDs>", wl)
    wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", f"<Die_IDs>{dies}</Die_IDs>", wl)
    wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", f"<Plane_IDs>{planes}</Plane_IDs>", wl)
    return wl


def with_field(xml: str, tag: str, value: str) -> str:
    return re.sub(rf"<{tag}>[^<]*</{tag}>", f"<{tag}>{value}</{tag}>", xml)


def run(binary: Path, root: Path, name: str, cfg: str, wl: str, timeout: int = 300) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(cfg)
    (d / "workload.xml").write_text(wl)
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "doc": "", "generated": -1, "serviced": -1}
    out = p.stdout + p.stderr
    doc_path = d / "workload_scenario_1.xml"
    doc = doc_path.read_text() if doc_path.exists() else ""
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)

    def stat(field: str) -> int:
        mm = re.search(rf'{field}="(\d+)"', doc)
        return int(mm.group(1)) if mm else 0

    return {"rc": p.returncode, "out": out, "doc": doc,
            "generated": int(m.group(1)) if m else -1,
            "serviced": int(m.group(2)) if m else -1,
            "stat": stat}


def check_common(r: Result, label: str, res: dict, requests: int):
    """The three properties every section needs: completes, every request is
    serviced (conservation, O), and none of the forbidden arbitration-bypass
    signatures fired (same-LUN blocking and CA/DQ exclusivity, D)."""
    if not r.check(res["rc"] == 0, f"{label}: the run completes (no deadlock or stranded request, P)",
                   f"rc={res['rc']}"):
        return False
    r.check(res["generated"] == requests and res["serviced"] == requests,
            f"{label}: every one of the {requests} requests is generated and serviced (O: conservation)",
            f"generated={res['generated']} serviced={res['serviced']}")
    for needle, why in FORBIDDEN:
        r.check(needle not in res["out"], f"{label}: {why}")
    return True


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    a = ap.parse_args()
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-sca-dispatch-"))

    # ---- A. Single-LUN read ------------------------------------------------
    cfg, wl = base_configs(400)
    wl_a = with_field(with_ids(wl, chips="0", dies="0", planes="0"), "Read_Percentage", "100")
    res = run(binary, root, "A_single_lun_read", cfg, wl_a)
    if check_common(r, "A: single-LUN read", res, 400):
        r.check(res["stat"]("Issued_Single_Flash_Read_CMD") > 0,
                "A: single-plane read commands were actually issued")
        r.check(res["stat"]("Issued_Flash_Multiplane_Read_CMD") == 0,
                "A: no multiplane read merged in (plane fixed to one id)")

    # ---- B. Single-LUN write ------------------------------------------------
    wl_b = with_field(with_ids(wl, chips="0", dies="0", planes="0"), "Read_Percentage", "0")
    res = run(binary, root, "B_single_lun_write", cfg, wl_b)
    if check_common(r, "B: single-LUN write", res, 400):
        r.check(res["stat"]("Issued_Single_Flash_Program_CMD") > 0,
                "B: single-plane program commands were actually issued")
        r.check(res["stat"]("Issued_Flash_Multiplane_Program_CMD") == 0,
                "B: no multiplane program merged in (plane fixed to one id)")

    # ---- C. CA/DQ overlap across eligible LUNs (functional) ----------------
    # 4 LUNs (2 chips x 2 dies) sharing the one CA bus and one DQ bus, mixed
    # read/write: this is the scenario the whole arbiter exists for -- a
    # second LUN's CA packet dispatches while a first LUN's DQ burst is still
    # running. The functional proof at this level is completion without any
    # exclusivity violation (D's FORBIDDEN checks) under real cross-LUN
    # contention; the nanosecond-level proof that CA/DQ truly overlap (rather
    # than serializing) is SCAChannelArbiter's own Stage A unit tests, which
    # observe GetCABusStatus()/GetDQBusStatus() directly mid-dispatch.
    cfg_c, wl_c0 = base_configs(1600)
    wl_c = with_field(with_ids(wl_c0, chips="0,1", dies="0,1", planes="0"), "Read_Percentage", "50")
    res = run(binary, root, "C_ca_dq_overlap", cfg_c, wl_c)
    if check_common(r, "C: CA/DQ overlap across 4 LUNs, mixed read/write", res, 1600):
        r.check(res["stat"]("Issued_Single_Flash_Read_CMD") > 0
                and res["stat"]("Issued_Single_Flash_Program_CMD") > 0,
                "C: both reads and writes were actually dispatched across the 4 LUNs")

    # ---- D. Same-LUN dependency blocking ------------------------------------
    # Forced back to ONE LUN (chip 0 / die 0) but with a queue deep enough
    # that multiple requests are pending against it simultaneously; if the
    # dieBKE->Free gate (shared with Conventional) or the CA-bus-ownership
    # check in sendCommandToChipSCA ever let a second command reach a busy
    # die, FORBIDDEN's first two entries fire. Tested here under SCA
    # specifically, not just inherited from Conventional's own coverage.
    cfg_d, wl_d0 = base_configs(800)
    wl_d = with_field(with_ids(wl_d0, chips="0", dies="0", planes="0,1"), "Average_No_of_Reqs_in_Queue", "32")
    wl_d = with_field(wl_d, "Intensity", "65536")
    res = run(binary, root, "D_same_lun_blocking", cfg_d, wl_d)
    check_common(r, "D: same-LUN dependency blocking under a deep queue", res, 800)

    # ---- E. Multiple contending CA commands ---------------------------------
    # Read-only (no DQ-phase data-in contention to speak of -- COPYBACK
    # excepted) across all 4 LUNs with a deep queue: stresses CA-bus
    # dispatch-eligibility/ownership specifically.
    cfg_e, wl_e0 = base_configs(1600)
    wl_e = with_field(with_ids(wl_e0, chips="0,1", dies="0,1", planes="0,1"), "Read_Percentage", "100")
    wl_e = with_field(wl_e, "Average_No_of_Reqs_in_Queue", "32")
    res = run(binary, root, "E_contending_ca", cfg_e, wl_e)
    check_common(r, "E: multiple contending CA commands across 4 LUNs, read-only", res, 1600)

    # ---- F. Multiple contending DQ transfers --------------------------------
    # Write-heavy across all 4 LUNs: every program's data-in burst contends
    # for the single shared DQ bus, exercising WaitingDataInSCA's
    # queue-and-resume path (see the pause/resume scope note above) under
    # real pressure from multiple LUNs at once.
    cfg_f, wl_f0 = base_configs(1600)
    wl_f = with_field(with_ids(wl_f0, chips="0,1", dies="0,1", planes="0,1"), "Read_Percentage", "0")
    wl_f = with_field(wl_f, "Average_No_of_Reqs_in_Queue", "32")
    res = run(binary, root, "F_contending_dq", cfg_f, wl_f)
    if check_common(r, "F: multiple contending DQ transfers across 4 LUNs, write-heavy", res, 1600):
        r.check(res["stat"]("Issued_Single_Flash_Program_CMD") > 0,
                "F: program commands actually contended for the DQ bus")

    # ---- G. "Pause"/resume at this simulator's event granularity ----------
    # Same contention shape as F, read the dq-queue-and-resume evidence: every
    # one of REQUESTS writes still completes (no stranded DQ-phase command),
    # which is what a deferred-then-resumed DQ phase looks like externally at
    # this granularity (see this file's docstring for why no literal SCP/SCE
    # mid-burst pause is modelled or needed here).
    r.check(res["generated"] == res["serviced"] == 1600,
            "G: no DQ-phase command deferred by StartOrResumeDQBurst's queue path was ever "
            "left stranded -- every deferred write still completed")

    # ---- H. Multiplane program and read -------------------------------------
    cfg_h, wl_h0 = base_configs(400)
    wl_h = with_field(with_ids(wl_h0, chips="0", dies="0", planes="0,1"), "Read_Percentage", "0")
    wl_h = with_field(wl_h, "Average_Request_Size", "16")  # 2 pages' worth -> spans both planes
    res = run(binary, root, "H_multiplane_write", cfg_h, wl_h)
    if check_common(r, "H: multiplane program", res, 400):
        r.check(res["stat"]("Issued_Flash_Multiplane_Program_CMD") > 0,
                "H: multiplane program commands were actually issued")
        # Phase-ordering, not just "nonzero": SCATimingProfile.cpp's
        # ProgramCANDTime formula shape assumes a multiplane command's ONE
        # CA phase (and the DQ phase it leads to, in startDataInBurstSCA)
        # carries ALL of that command's bundled transactions together, not
        # one at a time. Checked structurally here, independent of timing:
        # transactions = singles*1 + multiplanes*2 (this fixture never
        # bundles more than 2 planes) -- if a multiplane command's shared
        # CA/DQ phase ever dropped or double-counted a bundled transaction,
        # this exact accounting identity would fail.
        singles = res["stat"]("Issued_Single_Flash_Program_CMD")
        multis = res["stat"]("Issued_Flash_Multiplane_Program_CMD")
        txns = res["stat"]("Issued_UserIO_Flash_Program_Transaction")
        r.check(txns == singles + 2 * multis,
                "H: every multiplane program command's single CA/DQ phase carries "
                "exactly 2 bundled transactions, no more and no fewer",
                f"singles={singles} multis={multis} txns={txns}")

    wl_h_r = with_field(wl_h, "Read_Percentage", "100")
    res = run(binary, root, "H_multiplane_read", cfg_h, wl_h_r)
    if check_common(r, "H: multiplane read", res, 400):
        r.check(res["stat"]("Issued_Flash_Multiplane_Read_CMD") > 0,
                "H: multiplane read commands were actually issued")
        singles = res["stat"]("Issued_Single_Flash_Read_CMD")
        multis = res["stat"]("Issued_Flash_Multiplane_Read_CMD")
        txns = res["stat"]("Issued_UserIO_Flash_Read_Transaction")
        r.check(txns == singles + 2 * multis,
                "H: every multiplane read command's single CA/DQ phase carries "
                "exactly 2 bundled transactions, no more and no fewer",
                f"singles={singles} multis={multis} txns={txns}")

    # Shared base for I and J: the gc_pressure fixture (QLC, Die_No_Per_Chip=2,
    # Plane_No_Per_Die=4), switched from NVDDR2 to NVLPDDR4+SCA -- the same
    # substitution this file's other sections apply to the simpler nvme base
    # fixture. One-shot programming (I) needs QLC's multi-page-per-wordline
    # geometry to ever bundle anything: SLC (this file's other sections) has
    # exactly one logical page per physical wordline, so a one-shot bundle
    # covering "multiple pages sharing a wordline" can never arise there
    # regardless of One_Shot_Programming_Enabled -- confirmed against
    # test_q12_one_shot_program_commands.py's own fixture choice, which is
    # this same file for exactly this reason.
    def build_gc_sca_config():
        gc_cfg = GC_CFG.read_text()
        for tag, value in {"Flash_Channel_Count": 1, "Chip_No_Per_Channel": 1,
                            "Die_No_Per_Chip": 2, "Plane_No_Per_Die": 4}.items():
            gc_cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", gc_cfg)
        gc_cfg = re.sub(r"<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>",
                        "<Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>\n" + SCA_LINES, gc_cfg)
        gc_cfg = re.sub(r"\s*<Channel_Transfer_Rate>\d+</Channel_Transfer_Rate>\n", "\n", gc_cfg)
        return gc_cfg

    def build_gc_sca_workload(requests: int, dies: int, planes: int):
        gc_wl = GC_WL.read_text()
        gc_wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                       f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", gc_wl)
        for tag, n in (("Channel_IDs", 1), ("Chip_IDs", 1), ("Die_IDs", dies), ("Plane_IDs", planes)):
            gc_wl = re.sub(rf"<{tag}>[^<]*</{tag}>",
                           f"<{tag}>" + ",".join(str(i) for i in range(n)) + f"</{tag}>", gc_wl)
        return gc_wl

    # ---- I. One-shot program -------------------------------------------------
    # Exactly Q-12's own proven recipe (gc_pressure fixture, One_Shot already
    # true by default, no preconditioning override, 4000 requests is enough),
    # under SCA instead of Conventional.
    cfg_i = build_gc_sca_config()
    wl_i = build_gc_sca_workload(4000, dies=2, planes=4)
    res = run(binary, root, "I_one_shot", cfg_i, wl_i)
    if check_common(r, "I: one-shot program", res, 4000):
        total_oneshot = (res["stat"]("Issued_Single_Plane_One_Shot_Program_CMD")
                         + res["stat"]("Issued_Multiplane_One_Shot_Program_CMD"))
        r.check(total_oneshot > 0, "I: one-shot program commands were actually issued",
                f"single={res['stat']('Issued_Single_Plane_One_Shot_Program_CMD')} "
                f"multi={res['stat']('Issued_Multiplane_One_Shot_Program_CMD')}")

    # ---- J. Command suspend/resume interactions -----------------------------
    # Reuses the same gc_pressure/SCA base, N-48's own proven suspension setup
    # on top (10% occupancy, preconditioned, PROGRAM_ERASE suspension).
    gc_cfg = build_gc_sca_config()
    gc_cfg = re.sub(r"<CMD_Suspension_Support>[A-Z_]*</CMD_Suspension_Support>",
                    "<CMD_Suspension_Support>PROGRAM_ERASE</CMD_Suspension_Support>", gc_cfg)
    gc_cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                    "<Enabled_Preconditioning>true</Enabled_Preconditioning>", gc_cfg)
    gc_wl = build_gc_sca_workload(8000, dies=2, planes=4)
    gc_wl = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                   "<Initial_Occupancy_Percentage>10</Initial_Occupancy_Percentage>", gc_wl)
    res = run(binary, root, "J_suspend_resume", gc_cfg, gc_wl, timeout=1800)
    if check_common(r, "J: command suspend/resume under GC pressure", res, 8000):
        total_susp = res["stat"]("Issued_Flash_Suspend_Erase_CMD") + res["stat"]("Issued_Flash_Suspend_Program_CMD")
        r.check(total_susp > 0, "J: at least one command suspension actually occurred under SCA",
                f"erase_susp={res['stat']('Issued_Flash_Suspend_Erase_CMD')} "
                f"program_susp={res['stat']('Issued_Flash_Suspend_Program_CMD')}")

    # ---- K. Mixed read/write scheduling -------------------------------------
    cfg_k, wl_k0 = base_configs(1200)
    wl_k = with_field(with_ids(wl_k0, chips="0,1", dies="0,1", planes="0,1"), "Read_Percentage", "70")
    res = run(binary, root, "K_mixed_rw", cfg_k, wl_k)
    if check_common(r, "K: mixed read/write scheduling across 4 LUNs", res, 1200):
        r.check(res["stat"]("Issued_Single_Flash_Read_CMD") + res["stat"]("Issued_Flash_Multiplane_Read_CMD") > 0
                and res["stat"]("Issued_Single_Flash_Program_CMD") + res["stat"]("Issued_Flash_Multiplane_Program_CMD") > 0,
                "K: both reads and writes were issued under a 70/30 mix")

    # ---- L. Invalid configuration rejection ---------------------------------
    # The exhaustive rejection matrix (sca_requires_onfi6, sca_override_rejected,
    # and the shared NVLPDDR4 rejection cases) lives in
    # test_onfi_public_config.py's section E; this is a direct, self-contained
    # cross-check that this file's own fixture reaches the same two refusals.
    cfg_l_rev = re.sub(r"<ONFI_Revision>ONFI_6_0</ONFI_Revision>", "<ONFI_Revision>ONFI_5_0</ONFI_Revision>", cfg)
    cfg_l_rev = re.sub(r"<ONFI_Timing_Mode>21</ONFI_Timing_Mode>", "<ONFI_Timing_Mode>19</ONFI_Timing_Mode>", cfg_l_rev)
    res = run(binary, root, "L_sca_onfi5_rejected", cfg_l_rev, wl_a)
    r.check(res["rc"] != 0, "L: SCA + ONFI_5_0 is refused (SCA is an ONFI 6.0 addition)", f"rc={res['rc']}")
    r.check("requires ONFI_Revision=ONFI_6_0" in res["out"], "L: the refusal names the specific problem")

    cfg_l_ovr = re.sub(r"<ONFI_Timing_Mode>21</ONFI_Timing_Mode>",
                        "<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n\t\t\t<ONFI_Override_t_ADL>400</ONFI_Override_t_ADL>", cfg)
    res = run(binary, root, "L_sca_override_rejected", cfg_l_ovr, wl_a)
    r.check(res["rc"] != 0, "L: SCA + an ONFI_Override_* parameter is refused", f"rc={res['rc']}")
    r.check("ONFI_Override_* parameter was specified under" in res["out"],
            "L: the refusal names the specific problem")

    # ---- M. Timing-mode and rate sensitivity --------------------------------
    cfg_m26, wl_m0 = base_configs(400)
    cfg_m26 = re.sub(r"<ONFI_Timing_Mode>21</ONFI_Timing_Mode>", "<ONFI_Timing_Mode>26</ONFI_Timing_Mode>", cfg_m26)
    wl_m = with_field(with_ids(wl_m0, chips="0", dies="0", planes="0"), "Read_Percentage", "100")
    res21 = run(binary, root, "M_mode21", cfg, wl_m)
    res26 = run(binary, root, "M_mode26", cfg_m26, wl_m)
    check_common(r, "M: mode 21 (3200 MT/s)", res21, 400)
    check_common(r, "M: mode 26 (4800 MT/s)", res26, 400)
    m21 = re.search(r'ONFI_Resolved_Rate_MTps="(\d+)"', res21["doc"])
    m26 = re.search(r'ONFI_Resolved_Rate_MTps="(\d+)"', res26["doc"])
    r.check(m21 is not None and m26 is not None and m21.group(1) == "3200" and m26.group(1) == "4800",
            "M: the two modes resolve to their documented, distinct rates",
            f"mode21={m21.group(1) if m21 else None} mode26={m26.group(1) if m26 else None}")

    # ---- N. Equal-timestamp event ordering / determinism -------------------
    # Under real cross-LUN contention (section C's config), two independent
    # runs of the identical configuration must produce a byte-identical
    # result document: if event ordering at equal simulated timestamps ever
    # depended on anything nondeterministic (container iteration order,
    # pointer-identity tie-breaks in the arbiter's ownership checks, ...), two
    # runs would diverge even though the request stream is fixed and seeded.
    res_n1 = run(binary, root, "N_determinism_1", cfg_c, wl_c)
    res_n2 = run(binary, root, "N_determinism_2", cfg_c, wl_c)
    r.check(res_n1["rc"] == 0 and res_n2["rc"] == 0 and res_n1["doc"] == res_n2["doc"],
            "N: two runs of an identical 4-LUN contended SCA configuration produce a "
            "byte-identical result document -- equal-timestamp event ordering is deterministic",
            f"doc lengths {len(res_n1['doc'])} vs {len(res_n2['doc'])}")

    print("=" * 78)
    total = len(r.passed) + len(r.failed)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT:", "PASS" if not r.failed else "FAIL")
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
