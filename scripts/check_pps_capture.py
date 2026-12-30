# SPDX-License-Identifier: MIT
"""Check linked PPS sampler placement and direct dependencies on RP2350."""
import re
import subprocess
import sys


def check(elf):
    def run(tool, *args):
        return subprocess.check_output(["arm-none-eabi-" + tool, *args, elf], text=True)

    symbols = run("nm", "-SC")
    matches = re.findall(r"^([0-9a-f]+) ([0-9a-f]+) [tT] wsprrypico::time::"
                         r"\(anonymous namespace\)::capture_pps_sample\(", symbols, re.M)
    if len(matches) != 1:
        raise ValueError("expected one PPS sampler")
    start, size = (int(x, 16) for x in matches[0])
    end = start + size
    section = re.search(r"^\s*\d+ \.data\s+([0-9a-f]+)\s+([0-9a-f]+)",
                        run("objdump", "-h"), re.M)
    if not section:
        raise ValueError("missing initialized data")
    length, base = (int(x, 16) for x in section.groups())
    if not 0x20000000 <= base <= start < end <= base + length <= 0x20080000:
        raise ValueError("PPS sampler outside initialized SRAM")
    code = run("objdump", "-d", "--no-show-raw-insn", f"--start-address={start}",
               f"--stop-address={end}")
    lines = re.findall(r"^\s*[a-f0-9]+:\s+(\S+)\s*([^\n]*)", code, re.M)
    if not lines:
        raise ValueError("missing PPS disassembly")
    for op, args in lines:
        if op in {"bl", "blx", "tbb", "tbh"} or (op == "bx" and args.strip() != "lr"):
            raise ValueError(f"unexpected PPS control transfer {op} {args}")
        if "[pc" in args or (op.startswith(("b", "cb")) and "<" in args):
            target = re.search(r"\b([0-9a-f]+) <", args)
            if not target or not start <= int(target[1], 16) < end:
                raise ValueError(f"external PPS reference {op} {args}")
        if op == ".word" and args.startswith("0x1"):
            raise ValueError(f"possible XIP literal in PPS sampler {args}")
    print(f"PPS sampler in SRAM at {start:#x}, {size} bytes")


if __name__ == "__main__":
    check(sys.argv[1])
