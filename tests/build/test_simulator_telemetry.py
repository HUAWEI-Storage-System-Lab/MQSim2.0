#!/usr/bin/env python3
"""Verifies the optional, env-var-gated simulator telemetry in
src/sim/SimulatorTelemetry.h / src/sim/Engine.cpp.

Uses the already-built repository binary (./MQSim) against small, existing
fixtures (the repo's own tests/nvme/common case and tests/storage/fixtures
GC-pressure case) -- never the 80-minute KV suite. Not part of the
permanent regression battery; a one-off verification script.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
BINARY = REPO / "MQSim"

failures = 0


def check(ok: bool, what: str, detail: str = "") -> bool:
    global failures
    print(f"  {'PASS' if ok else 'FAIL'}  {what}")
    if not ok:
        failures += 1
        if detail:
            print(f"          {detail}")
    return ok


def run(cfg_text, wl_text, env_extra=None, timeout=60):
    d = Path(tempfile.mkdtemp(prefix="q1b-telemetry-"))
    (d / "ssdconfig.xml").write_text(cfg_text)
    (d / "workload.xml").write_text(wl_text)
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    p = subprocess.run([str(BINARY), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                        cwd=d, stdin=subprocess.DEVNULL, capture_output=True,
                        text=True, timeout=timeout, env=env)
    result = d / "workload_scenario_1.xml"
    xml = result.read_text() if result.is_file() else None
    return p.returncode, xml, d


def parse_telemetry(path: Path) -> dict:
    text = path.read_text()
    fields = {}
    for tok in text.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            fields[k] = v
    return fields


NVME_CFG = (REPO / "tests/nvme/common/base_ssdconfig.xml").read_text()
NVME_WL = (REPO / "tests/nvme/common/base_workload.xml").read_text()
GC_CFG = (REPO / "tests/storage/fixtures/gc_pressure.ssdconfig.xml").read_text()
GC_WL = (REPO / "tests/storage/fixtures/gc_pressure.workload.xml").read_text()


def main() -> int:
    if not BINARY.is_file():
        print(f"ERROR: {BINARY} not built -- run make first", file=sys.stderr)
        return 2
    print("MQSIM-UNIT-TRIGGER build simulator_telemetry_q1b")
    tmp_dirs = []

    # A. Disabled by default -- no MQSIM_TELEMETRY_FILE at all.
    rc_a, xml_a, d_a = run(NVME_CFG, NVME_WL)
    tmp_dirs.append(d_a)
    check(rc_a == 0, "A: the conventional-NVMe fixture runs cleanly with no telemetry env set")
    check(xml_a is not None, "A: and produces its result document as always")

    # B. Explicitly enabled, with permissive test-only sampling overrides
    # (see SimulatorTelemetry.h's own comment on why these exist): a small
    # fixture like this one does not reach the production default sample
    # period (20000 events) or always clear the 1s write-interval throttle.
    tel_path = Path(tempfile.mktemp(prefix="q1b-telemetry-file-"))
    rc_b, xml_b, d_b = run(NVME_CFG, NVME_WL, env_extra={
        "MQSIM_TELEMETRY_FILE": str(tel_path),
        "MQSIM_TELEMETRY_SAMPLE_EVENTS": "1",
        "MQSIM_TELEMETRY_MIN_INTERVAL_MS": "0",
    })
    tmp_dirs.append(d_b)
    check(rc_b == 0, "B: the same fixture runs cleanly with telemetry explicitly enabled")
    check(tel_path.is_file(), "B: and a telemetry snapshot file is actually produced")
    fields_b = parse_telemetry(tel_path) if tel_path.is_file() else {}
    check(fields_b.get("schema") == "mqsim.telemetry/1", "B: the snapshot carries its own schema tag",
          str(fields_b))
    events_b = int(fields_b.get("processed_events", 0))
    check(events_b > 0, "B: processed_events is a real, positive count", str(fields_b))

    # C. Reported counters are consistent with actual activity: a materially
    # bigger workload (GC pressure fixture) must report materially more
    # processed events than the small NVMe case above, not a constant or a
    # fabricated number.
    # A much larger sample period than case B's: the GC-pressure fixture
    # processes many more events than the tiny NVMe case, and sampling
    # every single one (as B does safely, because it has so few) turns
    # into pathological per-event file I/O here -- caught empirically
    # while writing this test (see the overhead discussion in the report).
    tel_path_c = Path(tempfile.mktemp(prefix="q1b-telemetry-file-"))
    rc_c, xml_c, d_c = run(GC_CFG, GC_WL, env_extra={
        "MQSIM_TELEMETRY_FILE": str(tel_path_c),
        "MQSIM_TELEMETRY_SAMPLE_EVENTS": "500",
        "MQSIM_TELEMETRY_MIN_INTERVAL_MS": "0",
    })
    tmp_dirs.append(d_c)
    fields_c = parse_telemetry(tel_path_c) if tel_path_c.is_file() else {}
    events_c = int(fields_c.get("processed_events", 0))
    check(rc_c == 0 and tel_path_c.is_file(), "C: the larger GC-pressure fixture also produces a snapshot")
    check(events_c > events_b,
          "C: a materially larger workload reports a materially larger processed-event count",
          f"small={events_b} large={events_c}")

    # D. No fabricated completion percentage anywhere in the snapshot --
    # Engine has no total-event denominator, and none is invented.
    check("%" not in tel_path.read_text() and "percent" not in tel_path.read_text().lower(),
          "D: the snapshot never reports a completion percentage (no denominator is available)")

    # E. Byte-identical numerical output: telemetry on vs off, same inputs.
    check(xml_a == xml_b, "E: NVMe fixture output is byte-identical with telemetry on vs off")

    tel_path_d = Path(tempfile.mktemp(prefix="q1b-telemetry-file-"))
    rc_d, xml_d, d_d = run(GC_CFG, GC_WL, env_extra={
        "MQSIM_TELEMETRY_FILE": str(tel_path_d),
        "MQSIM_TELEMETRY_SAMPLE_EVENTS": "500",
        "MQSIM_TELEMETRY_MIN_INTERVAL_MS": "0",
    })
    tmp_dirs.append(d_d)
    rc_e, xml_e, d_e = run(GC_CFG, GC_WL)
    tmp_dirs.append(d_e)
    check(xml_d == xml_e, "E: GC-pressure fixture output is also byte-identical with telemetry on vs off")
    check(rc_d == 0 and rc_e == 0, "E: both of those runs exited cleanly")

    # F. Host I/O submitted/completed counters. The
    # NVMe fixture above (case B) has exactly one IOFlow and no
    # preconditioning; its own final "total requests generated/serviced"
    # line is the independent ground truth these counters are checked
    # against (sec 11.B's own instruction: never validate a new counter
    # solely against itself).
    d_f = Path(tempfile.mkdtemp(prefix="q1b2-telemetry-f-"))
    (d_f / "ssdconfig.xml").write_text(NVME_CFG)
    (d_f / "workload.xml").write_text(NVME_WL)
    tmp_dirs.append(d_f)
    import subprocess as _sp
    proc_f = _sp.run([str(BINARY), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                      cwd=d_f, stdin=_sp.DEVNULL, capture_output=True, text=True, timeout=60)
    m = __import__("re").search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)",
                                 proc_f.stdout)
    check(m is not None, "F: the fixture's own independent generated/serviced line is present",
          proc_f.stdout[-300:])
    generated_f, serviced_f = (int(m.group(1)), int(m.group(2))) if m else (0, 0)

    tel_path_f = Path(tempfile.mktemp(prefix="q1b2-telemetry-file-"))
    rc_f2, xml_f2, d_f2 = run(NVME_CFG, NVME_WL, env_extra={
        "MQSIM_TELEMETRY_FILE": str(tel_path_f),
        "MQSIM_TELEMETRY_SAMPLE_EVENTS": "1",
        "MQSIM_TELEMETRY_MIN_INTERVAL_MS": "0",
    })
    tmp_dirs.append(d_f2)
    fields_f = parse_telemetry(tel_path_f) if tel_path_f.is_file() else {}
    submitted_f = fields_f.get("host_requests_submitted")
    completed_f = fields_f.get("host_requests_completed")
    check(submitted_f is not None and submitted_f != "unavailable",
          "F: host_requests_submitted is reported (not 'unavailable') for a normal single-flow run",
          str(fields_f))
    check(completed_f is not None and completed_f != "unavailable",
          "F: host_requests_completed is reported likewise", str(fields_f))
    if submitted_f not in (None, "unavailable") and completed_f not in (None, "unavailable"):
        submitted_n, completed_n = int(submitted_f), int(completed_f)
        check(0 < submitted_n <= generated_f,
              "F: submitted is positive and never exceeds the flow's own final generated count "
              "(the last sampled snapshot can only be at or before completion)",
              f"submitted={submitted_n} generated={generated_f}")
        check(0 <= completed_n <= serviced_f,
              "F: completed never exceeds the flow's own final serviced count",
              f"completed={completed_n} serviced={serviced_f}")
        check(completed_n <= submitted_n,
              "F: completed never exceeds submitted (a request cannot complete before it is counted as submitted)",
              f"submitted={submitted_n} completed={completed_n}")

    # G. Preconditioning exclusion: reuse test_p5's own already-proven small
    # KVGen preconditioning fixture (sec 4.2: preconditioning must not be
    # counted as host workload completion). Initial_Occupancy_Percentage=30
    # on this fixture's reduced geometry preconditions far more pages than
    # the workload's own request count -- if preconditioning leaked into
    # these counters, submitted would badly exceed the workload's own
    # request count below.
    import importlib.util as _ilu
    _spec = _ilu.spec_from_file_location("test_p5", REPO / "tests" / "storage" / "test_p5_preconditioning_correctness.py")
    _p5 = _ilu.module_from_spec(_spec)
    _spec.loader.exec_module(_p5)
    cfg_g = _p5.small_kvgen_config(enable_preconditioning=True)
    wl_g = _p5.small_kvgen_workload(occupancy=30, limit=6)
    d_g = Path(tempfile.mkdtemp(prefix="q1b2-telemetry-g-"))
    (d_g / "ssdconfig.xml").write_text(cfg_g)
    (d_g / "workload.xml").write_text(wl_g)
    tmp_dirs.append(d_g)
    tel_path_g = Path(tempfile.mktemp(prefix="q1b2-telemetry-file-"))
    env_g = os.environ.copy()
    env_g.update({
        "MQSIM_TELEMETRY_FILE": str(tel_path_g),
        "MQSIM_TELEMETRY_SAMPLE_EVENTS": "500",
        "MQSIM_TELEMETRY_MIN_INTERVAL_MS": "0",
    })
    proc_g = _sp.run([str(BINARY), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                      cwd=d_g, stdin=_sp.DEVNULL, capture_output=True, text=True, timeout=120, env=env_g)
    m_g = __import__("re").search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)",
                                   proc_g.stdout)
    check(m_g is not None, "G: the preconditioning-enabled KVGen fixture's own generated/serviced line is present",
          proc_g.stdout[-300:])
    generated_g = int(m_g.group(1)) if m_g else 0
    fields_g = parse_telemetry(tel_path_g) if tel_path_g.is_file() else {}
    submitted_g = fields_g.get("host_requests_submitted")
    check(proc_g.returncode == 0, "G: the preconditioning-enabled KVGen fixture runs cleanly", str(fields_g))
    check(submitted_g is not None and submitted_g != "unavailable",
          "G: host_requests_submitted is still reported with preconditioning enabled", str(fields_g))
    if submitted_g not in (None, "unavailable"):
        check(int(submitted_g) <= generated_g,
              "G: submitted stays bounded to the WORKLOAD's own (trace-driven KvGen) request count -- "
              "the much larger volume of 30%-occupancy preconditioning writes on this fixture's "
              "geometry is not folded into it",
              f"submitted={submitted_g} workload_generated={generated_g}")

    for d in tmp_dirs:
        shutil.rmtree(d, ignore_errors=True)
    for p in (tel_path, tel_path_c, tel_path_d, tel_path_f, tel_path_g):
        Path(str(p) + ".tmp").unlink(missing_ok=True)
        p.unlink(missing_ok=True)

    print("RESULT:", "FAIL" if failures else "PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
