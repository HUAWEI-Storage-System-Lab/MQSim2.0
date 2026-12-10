#!/usr/bin/env python3
"""Regression tests for the SplitFTL validation workload matrix.

The throughput family exists to sweep queue depth. It only does that if each
point actually bounds the number of outstanding requests at its declared depth.
It used to be generated in BANDWIDTH mode, which is open loop: the flow emits
one request per exponentially spaced arrival and never reads the queue depth, so
all five depths of a pattern offered identical load and the sweep measured
nothing. These tests fail if that collapse returns.

Run: python3 tests/validation/test_workload_matrix.py
Nothing is written inside the repository; the matrix is rendered to a temporary
directory.
"""
from __future__ import annotations

import importlib.util
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
GENERATOR = REPO / "tests" / "validation" / "generate_workloads.py"

FAILURES: list[str] = []


def check(condition: bool, what: str) -> None:
    if not condition:
        print(f"  FAIL  {what}")
        FAILURES.append(what)


def load_generator(workloads_dir: Path):
    """Import the generator with its output directory pointed outside the repo."""
    spec = importlib.util.spec_from_file_location("generate_workloads", GENERATOR)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.WORKLOADS = workloads_dir
    # The generator prints each path relative to its own root, which a directory
    # outside the repository is not; only the printing cares, so redirect it.
    module.ROOT = workloads_dir
    return module


def field(path: Path, tag: str) -> str:
    node = next(ET.parse(path).getroot().iter(tag))
    return (node.text or "").strip()


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="mqsim-workload-matrix-") as scratch:
        out = Path(scratch)
        generator = load_generator(out)
        generator.main()

        depths = (1, 4, 8, 16, 32)
        patterns = ("rand_read_4k", "seq_read_128k", "rand_write_4k", "seq_write_128k")

        # Every throughput point must exist.
        emitted = [out / f"iops_{p}_qd{d}.xml" for p in patterns for d in depths]
        missing = [p.name for p in emitted if not p.is_file()]
        check(not missing, f"all 20 throughput workloads are emitted (missing: {missing})")

        for path in emitted:
            if not path.is_file():
                continue
            # Closed loop, or the declared depth means nothing.
            check(field(path, "Synthetic_Generator_Type") == "QUEUE_DEPTH",
                  f"{path.name} bounds outstanding requests (QUEUE_DEPTH)")
            # An open-loop arrival rate must not be what drives the point.
            check(field(path, "Stop_Time") == "0",
                  f"{path.name} is bounded by request count, not by a stop time")
            check(ET.parse(path).getroot().find(".//Bandwidth") is None,
                  f"{path.name} declares no open-loop offered bandwidth")

        # The declared depth must differ across the five points of a pattern, and
        # the offered load must differ with it. If both collapse to one value the
        # sweep is inert, which is the defect this test exists to catch.
        for pattern in patterns:
            paths = [out / f"iops_{pattern}_qd{d}.xml" for d in depths]
            if not all(p.is_file() for p in paths):
                continue
            declared = [field(p, "Average_No_of_Reqs_in_Queue") for p in paths]
            check(declared == [str(d) for d in depths],
                  f"{pattern}: each point declares its own queue depth, got {declared}")
            offered = [field(p, "Total_Requests_To_Generate") for p in paths]
            check(len(set(offered)) == len(depths),
                  f"{pattern}: the five depths do not collapse to one offered load, got {offered}")

        # Request size and access pattern must stay exactly as declared.
        expected = {"rand_read_4k": ("8", "RANDOM_UNIFORM", "100"),
                    "seq_read_128k": ("256", "STREAMING", "100"),
                    "rand_write_4k": ("8", "RANDOM_UNIFORM", "0"),
                    "seq_write_128k": ("256", "STREAMING", "0")}
        for pattern, (size, dist, read_pct) in expected.items():
            for depth in depths:
                path = out / f"iops_{pattern}_qd{depth}.xml"
                if not path.is_file():
                    continue
                check(field(path, "Average_Request_Size") == size,
                      f"{path.name} keeps its declared request size {size} sectors")
                check(field(path, "Address_Distribution") == dist,
                      f"{path.name} keeps its declared access pattern {dist}")
                check(field(path, "Read_Percentage") == read_pct,
                      f"{path.name} keeps its declared read percentage {read_pct}")

        # The latency family is untouched by this change.
        for depth in (1, 32):
            for read_pct in (10, 30, 50, 70, 90, 100):
                path = out / f"latency_qd{depth}_read{read_pct}.xml"
                check(path.is_file(), f"{path.name} is still emitted")
                if path.is_file():
                    check(field(path, "Synthetic_Generator_Type") == "QUEUE_DEPTH",
                          f"{path.name} is still closed loop")

    if FAILURES:
        print(f"RESULT: FAIL ({len(FAILURES)} assertion failures)")
        return 1
    print("  20 throughput workloads, 12 latency workloads, all closed loop")
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
