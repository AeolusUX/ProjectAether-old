#!/usr/bin/env python3
"""Symbolize a bifrost_prof.c sample file with `nm -n` of the executable: prof-report.py EXE SAMPLES [N].
Prints the busiest threads, then the top N functions of each thread that has 5% or more of the samples."""
import bisect
import subprocess
import sys

exe, samples = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 25
syms = []
for line in subprocess.run(["nm", "-n", "--defined-only", exe], capture_output=True, text=True, check=True).stdout.splitlines():
    parts = line.split()
    if len(parts) == 3 and parts[1] in "tTwW":
        syms.append((int(parts[0], 16), parts[2]))
addrs = [a for a, _ in syms]
threads, counts, total, header = {}, {}, 0, ""
with open(samples) as f:
    for line in f:
        if line.startswith("# thread"):
            _, _, k, tid, comm, n = line.split()
            threads[int(k)] = (comm, tid)
            continue
        if line.startswith("#"):
            header = line.strip()
            continue
        parts = line.split()
        k = 0
        if parts[0].startswith("t"):
            k, parts = int(parts[0][1:]), parts[1:]
        if parts[0] == "lib":
            _, lib, sym, n = parts
            name = f"[{lib}] {sym}"
        else:
            pc, n = parts
            i = bisect.bisect_right(addrs, int(pc, 16)) - 1
            name = syms[i][1] if i >= 0 else "?"
        per = counts.setdefault(k, {})
        per[name] = per.get(name, 0) + int(n)
        total += int(n)
print(header)
order = sorted(counts, key=lambda k: -sum(counts[k].values()))
for k in order:
    n = sum(counts[k].values())
    comm, tid = threads.get(k, ("?", "?"))
    print(f"thread {k} {comm} (tid {tid}): {100.0 * n / max(total, 1):.1f}% of samples")
for k in order:
    n = sum(counts[k].values())
    if n * 20 < total:
        continue
    comm, _ = threads.get(k, ("?", "?"))
    print(f"\n== thread {k} {comm}: {n} samples")
    for name, c in sorted(counts[k].items(), key=lambda kv: -kv[1])[:top]:
        print(f"{100.0 * c / n:6.2f}%  {c:8d}  {name}")
