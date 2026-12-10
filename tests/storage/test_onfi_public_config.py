#!/usr/bin/env python3
"""The public ONFI 5.0/6.0 configuration contract (M1.2c).

M1.2b introduced ONFI 5.0/6.0 NV-LPDDR4 Conventional timing but left
Flash_Comm_Protocol=NVDDR2 as the only accepted value and added a SEPARATE
ONFI_Revision field to select legacy vs. a modern profile underneath it -- which
is exactly the mistake M1.2c corrects: NVDDR2 must not double as the public
identifier for NV-LPDDR4. Flash_Comm_Protocol is now the single, explicit
interface-family selector:

    <Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>              legacy, as always
    <Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>            ONFI 5.0/6.0 NV-LPDDR4
    <ONFI_Revision>ONFI_6_0</ONFI_Revision>
    <ONFI_Protocol_Mode>CONVENTIONAL</ONFI_Protocol_Mode>
    <ONFI_Timing_Mode>21</ONFI_Timing_Mode>

ONFI_Timing_Mode is authoritative for NVLPDDR4: its nominal rate is resolved
from the ONFI timing-mode table, not from Channel_Transfer_Rate. An explicitly
stated Channel_Transfer_Rate is not silently ignored or silently allowed to
win -- it must exactly agree with the resolved mode's rate or the run is
refused, by name, before simulation starts.

This file is the end-to-end counterpart to tests/unit/test_onfi_timing_profiles.cpp
(which exercises the pure timing-table functions in isolation): every case here
drives the real DeviceParameterSet parser, ValidateAndAbortOnError and the
Physical_Configuration_Provenance element through the actual built binary,
because ValidateAndAbortOnError's rejection path is std::exit(1), not a
catchable exception, so it cannot be driven in-process from a C++ unit test.
"""
from __future__ import annotations

import argparse
import hashlib
import os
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

# A small, fast geometry -- these cases check configuration contract and
# provenance, not scale. Most rejection cases never reach the simulation loop
# at all (ValidateAndAbortOnError runs first), but the positive cases do run
# to completion, so this keeps every case here fast regardless.
GEOMETRY = {
    "Flash_Channel_Count": 2,
    "Chip_No_Per_Channel": 1,
    "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 64,
    "Page_No_Per_Block": 64,
}
REQUESTS = 200


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def base_configs() -> tuple[str, str]:
    cfg = BASE_CFG.read_text()
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    wl = BASE_WL.read_text()
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{REQUESTS}</Total_Requests_To_Generate>", wl)
    wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0,1</Channel_IDs>", wl)
    wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>", wl)
    wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", "<Die_IDs>0</Die_IDs>", wl)
    wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>", wl)
    return cfg, wl


def with_protocol(cfg: str, *, lines_after_protocol: str = "", keep_transfer_rate: bool = False) -> str:
    """Replaces the NVDDR2 line with Flash_Comm_Protocol=NVLPDDR4 plus whatever
    ONFI_* elements the caller appends immediately after it.

    The base fixture always states Channel_Transfer_Rate (it is meaningful for
    legacy NVDDR2); for NVLPDDR4 that element is NOT read, and ONFI_Timing_Mode
    is authoritative, so an explicitly-stated rate must exactly match the
    resolved mode or be refused (see ValidateAndAbortOnError) -- stripping it
    here is what "not stated" looks like for the common case; pass
    keep_transfer_rate=True for the cases that deliberately exercise that rule
    with the rate still present."""
    out = re.sub(
        r"<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>",
        "<Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>\n" + lines_after_protocol,
        cfg,
    )
    if not keep_transfer_rate:
        out = re.sub(r"\s*<Channel_Transfer_Rate>\d+</Channel_Transfer_Rate>\n", "\n", out)
    return out


def run(binary: Path, root: Path, name: str, cfg: str, wl: str) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(cfg)
    (d / "workload.xml").write_text(wl)
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=300, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out_path = d / "workload_scenario_1.xml"
        doc = out_path.read_text() if out_path.exists() else ""
        return {"rc": p.returncode, "out": p.stdout + p.stderr, "doc": doc, "dir": d}
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "doc": "", "dir": d}


# The exact self-closing shape test_t3_physical_config_digest.py and others pin:
# a legacy run's Physical_Configuration_Provenance element must carry EXACTLY
# these four attributes, in this order, with nothing appended after Scope.
LEGACY_PROVENANCE = re.compile(
    r'<Physical_Configuration_Provenance\s+Digest="([0-9a-f]{16})"'
    r'\s+Digest_Algorithm="([^"]*)"\s+Schema_Version="([^"]*)"\s+Scope="([^"]*)"\s*/>')

ONFI_PROVENANCE = re.compile(
    r'<Physical_Configuration_Provenance\s+Digest="[0-9a-f]{16}"'
    r'\s+Digest_Algorithm="[^"]*"\s+Schema_Version="[^"]*"\s+Scope="[^"]*"'
    r'\s+ONFI_Revision="([^"]*)"'
    r'\s+ONFI_Interface_Family="([^"]*)"'
    r'\s+ONFI_Protocol_Mode="([^"]*)"'
    r'\s+ONFI_Timing_Mode="(\d+)"'
    r'\s+ONFI_Resolved_Rate_MTps="(\d+)"'
    # M1.4d: resolved (reference-default vs. user-override) address-cycle
    # source, inserted between the mode-resolution attributes above and the
    # effective-parameters/sourcing attributes below.
    r'\s+ONFI_Address_Cycles_Source="([^"]*)"'
    r'\s+ONFI_Effective_Timing_Parameters="([^"]*)"'
    r'\s+ONFI_Parameter_Sourcing="([^"]*)"\s*/>')


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-onfi-public-config-"))
    cfg, wl = base_configs()

    # ---- A. Legacy NVDDR2 XML preservation --------------------------------
    legacy = run(binary, root, "legacy", cfg, wl)
    if r.check(legacy["rc"] == 0, "A: legacy NVDDR2 config runs", f"rc={legacy['rc']} {legacy['out'][-300:]}"):
        m = LEGACY_PROVENANCE.search(legacy["doc"])
        r.check(m is not None,
                "A: a legacy run's provenance element self-closes immediately after Scope -- "
                "no ONFI_* attribute is appended, matching the pre-existing contract several "
                "other tests pin",
                legacy["doc"][:400])
        r.check("ONFI_Revision" not in legacy["doc"] and "ONFI_Interface_Family" not in legacy["doc"],
                "A: no ONFI_* attribute appears anywhere in a legacy result document")

    # ---- B. ONFI 5.0 Conventional configuration ---------------------------
    onfi5_cfg = with_protocol(cfg,
        lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_5_0</ONFI_Revision>\n"
                              "\t\t\t<ONFI_Protocol_Mode>CONVENTIONAL</ONFI_Protocol_Mode>\n"
                              "\t\t\t<ONFI_Timing_Mode>19</ONFI_Timing_Mode>\n")
    onfi5 = run(binary, root, "onfi5", onfi5_cfg, wl)
    if r.check(onfi5["rc"] == 0, "B: ONFI 5.0 NV-LPDDR4 Conventional config runs",
               f"rc={onfi5['rc']} {onfi5['out'][-300:]}"):
        m = ONFI_PROVENANCE.search(onfi5["doc"])
        if r.check(m is not None, "B: provenance carries the full ONFI attribute set", onfi5["doc"][:600]):
            r.check(m.group(1) == "ONFI_5_0", "B: ONFI_Revision=ONFI_5_0", m.group(1))
            r.check(m.group(2) == "NV_LPDDR4", "B: ONFI_Interface_Family=NV_LPDDR4", m.group(2))
            r.check(m.group(3) == "CONVENTIONAL", "B: ONFI_Protocol_Mode=CONVENTIONAL", m.group(3))
            r.check(m.group(4) == "19", "B: ONFI_Timing_Mode=19", m.group(4))
            r.check(m.group(5) == "2400", "B: mode 19 resolves to its documented 2400 MT/s ceiling", m.group(5))
            r.check(m.group(6) == "column=REFERENCE_DEFAULT,row=REFERENCE_DEFAULT",
                    "B: neither address-cycle field was stated, so both resolve to the reference default",
                    m.group(6))
            r.check("t_ADL=400" in m.group(7), "B: effective t_ADL is 400ns (ONFI 5.0 Table 4-77)", m.group(7))
            r.check("ReadProgramPacketCount=7" in m.group(7),
                    "B: the reference-default (2 column + 3 row) resolves to 7 Read/Program packets (M1.4d)",
                    m.group(7))

    # ---- C. ONFI 6.0 Conventional configuration ---------------------------
    onfi6_cfg = with_protocol(cfg,
        lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                              "\t\t\t<ONFI_Protocol_Mode>CONVENTIONAL</ONFI_Protocol_Mode>\n"
                              "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n")
    onfi6 = run(binary, root, "onfi6", onfi6_cfg, wl)
    if r.check(onfi6["rc"] == 0, "C: ONFI 6.0 NV-LPDDR4 Conventional config runs",
               f"rc={onfi6['rc']} {onfi6['out'][-300:]}"):
        m = ONFI_PROVENANCE.search(onfi6["doc"])
        if r.check(m is not None, "C: provenance carries the full ONFI attribute set", onfi6["doc"][:600]):
            r.check(m.group(1) == "ONFI_6_0", "C: ONFI_Revision=ONFI_6_0", m.group(1))
            r.check(m.group(4) == "21", "C: ONFI_Timing_Mode=21", m.group(4))
            r.check(m.group(5) == "3200", "C: mode 21 resolves to 3200 MT/s", m.group(5))
            r.check("t_ADL=412" in m.group(7), "C: effective t_ADL is 412ns (ONFI 6.0 Table 4-34)", m.group(7))
            r.check("t_CCS=" in m.group(8) and "VENDOR_DEFINED" in m.group(8),
                    "C: tCCS is disclosed as VENDOR_DEFINED -- no ONFI table gives it a value",
                    m.group(8))
            r.check(m.group(6) == "column=REFERENCE_DEFAULT,row=REFERENCE_DEFAULT",
                    "C: neither address-cycle field was stated, so both resolve to the reference default",
                    m.group(6))
            r.check("ONFI_Column_Address_Cycles=ONFI6.0:Sec6.7.1.19-reference-default(2)" in m.group(8),
                    "C: sourcing discloses the resolved column address-cycle count (M1.4d)", m.group(8))
            r.check("ONFI_Row_Address_Cycles=ONFI6.0:Sec6.7.1.19-reference-default(3)" in m.group(8),
                    "C: sourcing discloses the resolved row address-cycle count (M1.4d)", m.group(8))

    # ---- C2. ONFI 6.0 SCA configuration (M1.3) -----------------------------
    # sca_not_implemented pinned unconditional rejection before M1.3 implemented
    # SCA; now that it is implemented, SCA+ONFI_6_0 is the supported
    # combination and belongs here as a positive case, not under E.
    sca_cfg = with_protocol(cfg,
        lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                              "\t\t\t<ONFI_Protocol_Mode>SCA</ONFI_Protocol_Mode>\n"
                              "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n")
    sca = run(binary, root, "sca", sca_cfg, wl)
    if r.check(sca["rc"] == 0, "C2: ONFI 6.0 SCA config runs",
               f"rc={sca['rc']} {sca['out'][-300:]}"):
        m = ONFI_PROVENANCE.search(sca["doc"])
        if r.check(m is not None, "C2: provenance carries the full ONFI attribute set", sca["doc"][:600]):
            r.check(m.group(1) == "ONFI_6_0", "C2: ONFI_Revision=ONFI_6_0", m.group(1))
            r.check(m.group(3) == "SCA", "C2: ONFI_Protocol_Mode=SCA", m.group(3))
            r.check(m.group(5) == "3200", "C2: mode 21 resolves to 3200 MT/s", m.group(5))
            r.check("CAPacketTime=12" in m.group(7), "C2: derived CAPacketTime is 12ns (3*tCACI, Table 5-9)", m.group(7))
            r.check("t_DBSY=" in m.group(7), "C2: effective params disclose t_DBSY", m.group(7))
            r.check("DERIVED(Table5-3+Table5-9)" in m.group(8),
                    "C2: sourcing discloses CAPacketTime is derived, not tabulated", m.group(8))
            r.check("t_DBSY=VENDOR_DEFINED" in m.group(8),
                    "C2: sourcing discloses t_DBSY is vendor-defined, same as Conventional", m.group(8))
            r.check("ReadProgramPacketCount=7" in m.group(7) and "ColumnChangeResolvedPacketCount=7" in m.group(7),
                    "C2: the reference-default resolves to 7 Read/Program and Change-Read-Column-Enhanced "
                    "CA packets (M1.4d)", m.group(7))

    # ---- D. Timing-mode-to-rate resolution (beyond the two cases above) ---
    for mode, expected_rate in (("10", "800"), ("26", "4800")):
        probe_cfg = with_protocol(cfg,
            lines_after_protocol=f"\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                                  f"\t\t\t<ONFI_Protocol_Mode>CONVENTIONAL</ONFI_Protocol_Mode>\n"
                                  f"\t\t\t<ONFI_Timing_Mode>{mode}</ONFI_Timing_Mode>\n")
        res = run(binary, root, f"rate_mode{mode}", probe_cfg, wl)
        if r.check(res["rc"] == 0, f"D: mode {mode} runs", f"rc={res['rc']}"):
            m = ONFI_PROVENANCE.search(res["doc"])
            r.check(m is not None and m.group(5) == expected_rate,
                    f"D: mode {mode} resolves to {expected_rate} MT/s",
                    m.group(5) if m else "no match")

    # ---- E. Invalid combination rejection ---------------------------------
    def reject(name, built_cfg, expected_substring):
        res = run(binary, root, name, built_cfg, wl)
        r.check(res["rc"] != 0, f"E: {name}: refused (rc != 0)", f"rc={res['rc']}")
        r.check(expected_substring in res["out"], f"E: {name}: names the specific problem",
                res["out"][-400:])

    reject("nvlpddr4_no_revision",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"),
           "requires ONFI_Revision")

    reject("mode_unsupported_by_revision",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_5_0</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"),
           "is not a timing mode ONFI_5_0 NV-LPDDR4 defines")

    # SCA is an NV-LPDDR4 ONFI 6.0 addition (M1.3); ONFI 5.0 never defined it.
    reject("sca_requires_onfi6",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_5_0</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Protocol_Mode>SCA</ONFI_Protocol_Mode>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>19</ONFI_Timing_Mode>\n"),
           "ONFI_Protocol_Mode=SCA requires ONFI_Revision=ONFI_6_0")

    # SCA's own Table 5-9 constants are not the parameters the Conventional
    # ONFI_Override_* symbols name; no SCA-specific override is implemented.
    reject("sca_override_rejected",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Protocol_Mode>SCA</ONFI_Protocol_Mode>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
                                                    "\t\t\t<ONFI_Override_t_ADL>400</ONFI_Override_t_ADL>\n"),
           "an ONFI_Override_* parameter was specified under ONFI_Protocol_Mode=SCA")

    reject("contradictory_nvddr2_with_revision",
           cfg.replace("<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>",
                       "<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>\n"
                       "\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>"),
           "is contradictory with ONFI_Revision")

    reject("contradictory_nvlpddr4_legacy_revision",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>LEGACY</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"),
           "requires ONFI_Revision to be ONFI_5_0 or ONFI_6_0")

    reject("conflicting_rate_and_mode",
           with_protocol(cfg, keep_transfer_rate=True,
               lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                                     "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"),
           "conflicts with ONFI_Timing_Mode=21's nominal rate")

    reject("invalid_override_negative",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
                                                    "\t\t\t<ONFI_Override_t_ADL>-5</ONFI_Override_t_ADL>\n"),
           "timing parameters must be non-negative")

    reject("missing_timing_mode",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"),
           "requires ONFI_Timing_Mode to be specified explicitly")

    # ---- M1.4d: address-cycle configuration rejection ---------------------
    # Legacy NVDDR2 has no concept of a configurable address-cycle count --
    # these fields are meaningless there, same treatment as every other
    # ONFI_* field under NVDDR2.
    reject("address_cycles_under_nvddr2",
           cfg.replace("<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>",
                       "<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>\n"
                       "\t\t\t<ONFI_Column_Address_Cycles>2</ONFI_Column_Address_Cycles>"),
           "require Flash_Comm_Protocol=NVLPDDR4")

    # Representable range is 1..15 (ONFI 6.0 Sec 6.7.1.19 packs each count
    # into 4 bits of Parameter Page Byte 101 and requires it "greater than
    # zero"), independent of geometry.
    reject("column_cycles_zero",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
                                                    "\t\t\t<ONFI_Column_Address_Cycles>0</ONFI_Column_Address_Cycles>\n"),
           "is not representable")
    reject("row_cycles_too_large",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
                                                    "\t\t\t<ONFI_Row_Address_Cycles>16</ONFI_Row_Address_Cycles>\n"),
           "is not representable")

    # Geometry sufficiency: this fixture's Page_Capacity is 16384 bytes
    # (2^14), which 1 column cycle (2^8 = 256 addressable bytes) cannot
    # reach; its row address space is Die(1)*Plane(2)*Block(64)*Page(64) =
    # 8192, which 1 row cycle (2^8 = 256) cannot reach either.
    reject("column_cycles_insufficient_for_page_capacity",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
                                                    "\t\t\t<ONFI_Column_Address_Cycles>1</ONFI_Column_Address_Cycles>\n"),
           "cannot reach every byte of the configured")
    reject("row_cycles_insufficient_for_geometry",
           with_protocol(cfg, lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                                                    "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
                                                    "\t\t\t<ONFI_Row_Address_Cycles>1</ONFI_Row_Address_Cycles>\n"),
           "cannot reach every one of the configured")

    # ---- M1.4d: an explicit, geometry-sufficient override is accepted and
    #      its provenance (USER_OVERRIDE, not REFERENCE_DEFAULT; the
    #      derived packet count) is disclosed. 2 column + 2 row cycles is
    #      sufficient for this fixture's geometry (row space 8192 <= 2^16)
    #      and resolves to 6 Read/Program packets, not the reference
    #      default's 7 -- the exact "6-vs-7" distinction M1.4d's design is
    #      about.
    override_cfg = with_protocol(cfg,
        lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                              "\t\t\t<ONFI_Protocol_Mode>CONVENTIONAL</ONFI_Protocol_Mode>\n"
                              "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
                              "\t\t\t<ONFI_Column_Address_Cycles>2</ONFI_Column_Address_Cycles>\n"
                              "\t\t\t<ONFI_Row_Address_Cycles>2</ONFI_Row_Address_Cycles>\n")
    override = run(binary, root, "address_cycles_override", override_cfg, wl)
    if r.check(override["rc"] == 0, "M1.4d: an explicit, geometry-sufficient address-cycle override runs",
               f"rc={override['rc']} {override['out'][-300:]}"):
        m = ONFI_PROVENANCE.search(override["doc"])
        if r.check(m is not None, "M1.4d: provenance carries the full ONFI attribute set", override["doc"][:600]):
            r.check(m.group(6) == "column=USER_OVERRIDE,row=USER_OVERRIDE",
                    "M1.4d: both explicitly-stated address-cycle fields are disclosed as USER_OVERRIDE",
                    m.group(6))
            r.check("ReadProgramPacketCount=6" in m.group(7),
                    "M1.4d: 2 column + 2 row cycles resolves to 6 Read/Program packets, not the "
                    "reference default's 7 -- the 6-vs-7 distinction this feature exists for",
                    m.group(7))
            r.check("EraseResolvedPacketCount=4" in m.group(7),
                    "M1.4d: 2 row cycles resolves to 4 Erase packets (erase has no column address)",
                    m.group(7))
            r.check("ONFI_Column_Address_Cycles=USER_OVERRIDE(2)" in m.group(8),
                    "M1.4d: sourcing discloses the column override and its value", m.group(8))
            r.check("ONFI_Row_Address_Cycles=USER_OVERRIDE(2)" in m.group(8),
                    "M1.4d: sourcing discloses the row override and its value", m.group(8))

    # The one combination that must NOT be rejected: an explicit rate that
    # exactly matches the resolved mode is redundant information, not an error.
    matching_rate_cfg = with_protocol(
        cfg.replace("<Channel_Transfer_Rate>1600</Channel_Transfer_Rate>",
                    "<Channel_Transfer_Rate>3200</Channel_Transfer_Rate>"),
        keep_transfer_rate=True,
        lines_after_protocol="\t\t\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
                              "\t\t\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n")
    matching = run(binary, root, "matching_rate", matching_rate_cfg, wl)
    r.check(matching["rc"] == 0,
            "E: an explicit Channel_Transfer_Rate that exactly matches the resolved mode's rate "
            "is accepted, not treated as redundant-therefore-rejected",
            f"rc={matching['rc']} {matching['out'][-300:]}")

    # ---- F. Configuration serialization, as observable through the real
    #         binary's own result document: the provenance block it writes
    #         carries exactly the ONFI configuration resolved for this run
    #         (DeviceParameterSet::SerializeToXml's own round-trip is covered
    #         at the unit level by test_device_parameter_onfi_config.cpp,
    #         since the serialized Device_Parameter_Set text itself is not
    #         part of the simulator's result document). ----------------------
    if onfi6["rc"] == 0:
        m = ONFI_PROVENANCE.search(onfi6["doc"])
        r.check(m is not None and m.group(2) == "NV_LPDDR4",
                "F: the result document's provenance records the serialized interface family",
                onfi6["doc"][:400])

    # ---- G. Physical provenance (digest actually reflects the ONFI inputs) --
    if onfi5["rc"] == 0 and onfi6["rc"] == 0:
        d5 = re.search(r'Digest="([0-9a-f]{16})"', onfi5["doc"])
        d6 = re.search(r'Digest="([0-9a-f]{16})"', onfi6["doc"])
        r.check(d5 is not None and d6 is not None and d5.group(1) != d6.group(1),
                "G: the physical-configuration digest differs between ONFI_5_0 and ONFI_6_0 -- "
                "the effective timing inputs are genuinely part of what is hashed",
                f"{d5.group(1) if d5 else None} vs {d6.group(1) if d6 else None}")
    if legacy["rc"] == 0 and onfi6["rc"] == 0:
        dl = re.search(r'Digest="([0-9a-f]{16})"', legacy["doc"])
        d6 = re.search(r'Digest="([0-9a-f]{16})"', onfi6["doc"])
        r.check(dl is not None and d6 is not None and dl.group(1) != d6.group(1),
                "G: the digest also differs between legacy NVDDR2 and NVLPDDR4",
                f"{dl.group(1) if dl else None} vs {d6.group(1) if d6 else None}")

    # ---- H. Repeated-run determinism ---------------------------------------
    again = run(binary, root, "onfi6_again", onfi6_cfg, wl)
    r.check(again["rc"] == 0 and hashlib.sha256(again["doc"].encode()).hexdigest()
            == hashlib.sha256(onfi6["doc"].encode()).hexdigest(),
            "H: running the identical ONFI 6.0 configuration twice produces a byte-identical "
            "result document",
            f"rc={again['rc']}")

    print("=" * 78)
    for what, detail in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"         {detail}")
    print("=" * 78)
    print(f"passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT:", "PASS" if not r.failed else "FAIL")
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
