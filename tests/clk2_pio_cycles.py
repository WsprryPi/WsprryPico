# SPDX-License-Identifier: MIT
"""Sweep actual assembled PIO instructions against independent sampled edges."""
import itertools
import pathlib
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    image = pathlib.Path(tmp) / "observer.hex"
    subprocess.run([sys.argv[1], "-o", "hex", sys.argv[2], image], check=True)
    words = [int(line, 16) for line in image.read_text().splitlines()]


def run(active, duty, ppm, phase, start):
    pc = 0
    x = start
    edges = 0
    previous = None
    state = False
    expected = []
    seen = []
    for cycle in range(1400):
        clk = (cycle * (1000000 + ppm) + phase) % 13800000 < 138000 * duty
        pulse = (cycle // 101) % 2 == 1
        electrical = pulse == active
        pin = electrical if active else not electrical  # GPS GPIO INOVER
        # JMP PIN samples one instruction after the synchronised rising edge.
        sampled = ((cycle + 1) // 101) % 2 == 1
        if previous is False and clk:
            edges += 1
            if sampled != state:
                if sampled:
                    expected.append((start - edges + 1) & 0xffffffff)
                state = sampled
        previous = clk
        w = words[pc]
        pc += 1
        if w >> 13 == 0:
            cond = (w >> 5) & 7
            assert cond in (0, 2, 6)
            if cond == 0 or (cond == 2 and x) or (cond == 6 and pin):
                pc = w & 31
            if cond == 2:
                x = (x - 1) & 0xffffffff
        elif w in (0x2020, 0x20a0):
            if clk != bool(w & 128):
                pc -= 1
        elif w == 0xa0c1:
            isr = x
        elif w == 0x8000:
            seen.append(isr)
        else:
            raise AssertionError(hex(w))
    # Startup can skip an initial partial clock before WAIT LOW. All
    # differences after the first snapshot must be exact.
    def relative(values):
        return [(v - values[0]) & 0xffffffff for v in values]
    assert len(expected) == 7 and relative(seen) == relative(expected), (active, duty, ppm, phase, start, seen, expected)


for args in itertools.product((True, False), (40, 50, 60), (-100, 0, 100),
                              range(0, 13800000, 345000), (0, 6, 14, 63)):
    run(*args)
print("CLK2 PIO phase, duty, polarity, rate and rollover sweeps passed")
