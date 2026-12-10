"""Locate a crashing SQLLogicTest statement on the Windows CI runner."""

import subprocess
import sys
from pathlib import Path


unittest = Path(sys.argv[1]).resolve()
if sys.platform == "win32":
    unittest = unittest.with_suffix(".exe")
cte_test = Path("test/sql/cte.test")


def run(test_filter, label):
    print(f"\n--- {label} ---", flush=True)
    result = subprocess.run([str(unittest), test_filter], capture_output=True, timeout=90)
    code = result.returncode
    print(f"Exit status: {code} (0x{code & 0xFFFFFFFF:08X})", flush=True)
    for stream in (result.stdout, result.stderr):
        print(stream.decode("utf-8", errors="replace")[-2400:], flush=True)
    return code


def main():
    between = run("test/sql/between.test", "BETWEEN on its own")
    cte = run(cte_test.as_posix(), "CTE on its own")
    test_filter = cte_test.as_posix()
    if cte == 0:
        test_filter = f"test/sql/between.test,{test_filter}"
        if run(test_filter, "BETWEEN and CTE in one process") == 0:
            return int(between != 0)

    original = cte_test.read_bytes()
    lines = original.splitlines(keepends=True)
    loop = next((i for i, line in enumerate(lines) if line.startswith(b"loop ")), len(lines))
    starts = [i for i, line in enumerate(lines[:loop]) if line.startswith((b"query ", b"statement "))]
    ends = starts[1:] + [loop]
    lo, hi = 0, len(ends) - 1
    try:
        cte_test.write_bytes(b"".join(lines[:ends[hi]]))
        if run(test_filter, "All statements before the first loop") == 0:
            print("The first failure is at or after the final loop.", flush=True)
            return 1
        while lo < hi:
            mid = (lo + hi) // 2
            cte_test.write_bytes(b"".join(lines[:ends[mid]]))
            if run(test_filter, f"Prefix through line {ends[mid]}") == 0:
                lo = mid + 1
            else:
                hi = mid
        print(f"First failing statement starts at line {starts[lo] + 1}:", flush=True)
        print(b"".join(lines[starts[lo]:ends[lo]]).decode("utf-8", errors="replace"), flush=True)
        cte_test.write_bytes(b"".join(lines[:ends[lo]]))
        run(test_filter, "Confirm the first failing prefix")
    finally:
        cte_test.write_bytes(original)
    return 1


raise SystemExit(main())
