"""Cold-cache native compiler comparison. Reads own captured shaders, never gameplay.

Arguments: benchmark.exe captured-input-directory compiler-tools evidence-directory
"""
from pathlib import Path
import csv
import ctypes as C
from ctypes import wintypes as W
import json
import statistics
import subprocess
import sys
import time
import uuid

exe, captures, tools, evidence = map(Path, sys.argv[1:5])
evidence.mkdir(parents=True, exist_ok=True)


class Memory(C.Structure):
    _fields_ = [("length", W.DWORD), ("load", W.DWORD)] + [(n, C.c_uint64) for n in
        ["total", "available", "page_total", "page_available", "virtual_total", "virtual_available", "extended"]]


class Counters(C.Structure):
    _fields_ = [("cb", W.DWORD), ("faults", W.DWORD)] + [(n, C.c_size_t) for n in
        ["peak_ws", "ws", "peak_paged", "paged", "peak_nonpaged", "nonpaged", "pagefile", "peak_pagefile", "private"]]


class Entry(C.Structure):
    _fields_ = [("size", W.DWORD), ("usage", W.DWORD), ("pid", W.DWORD), ("heap", C.c_size_t),
                ("module", W.DWORD), ("threads", W.DWORD), ("parent", W.DWORD),
                ("priority", W.LONG), ("flags", W.DWORD), ("exe", W.WCHAR * 260)]


kernel = C.WinDLL("kernel32", use_last_error=True)
psapi = C.WinDLL("psapi", use_last_error=True)
kernel.CreateToolhelp32Snapshot.argtypes = [W.DWORD, W.DWORD]
kernel.CreateToolhelp32Snapshot.restype = W.HANDLE
kernel.Process32FirstW.argtypes = [W.HANDLE, C.POINTER(Entry)]
kernel.Process32NextW.argtypes = [W.HANDLE, C.POINTER(Entry)]
kernel.OpenProcess.argtypes = [W.DWORD, W.BOOL, W.DWORD]
kernel.OpenProcess.restype = W.HANDLE
kernel.CloseHandle.argtypes = [W.HANDLE]
kernel.GlobalMemoryStatusEx.argtypes = [C.POINTER(Memory)]
psapi.GetProcessMemoryInfo.argtypes = [W.HANDLE, C.POINTER(Counters), W.DWORD]


def memory_of_tree(pid):
    snapshot = kernel.CreateToolhelp32Snapshot(2, 0)
    if snapshot in (None, C.c_void_p(-1).value):
        raise OSError(C.get_last_error())
    try:
        parents = {}
        entry = Entry()
        entry.size = C.sizeof(entry)
        ok = kernel.Process32FirstW(snapshot, C.byref(entry))
        while ok:
            parents[entry.pid] = entry.parent
            ok = kernel.Process32NextW(snapshot, C.byref(entry))
    finally:
        kernel.CloseHandle(snapshot)
    family = {pid}
    while True:
        more = {p for p, parent in parents.items() if parent in family}
        if more <= family:
            break
        family |= more
    private = working = 0
    for p in family:
        handle = kernel.OpenProcess(0x410, False, p)
        if not handle:
            continue
        try:
            counters = Counters()
            counters.cb = C.sizeof(counters)
            if psapi.GetProcessMemoryInfo(handle, C.byref(counters), counters.cb):
                private += counters.private
                working += counters.ws
        finally:
            kernel.CloseHandle(handle)
    return private, working


def run(batch, mode="normal", count=192, workers=6):
    fixture = evidence / f"batch{batch}-{mode}-{uuid.uuid4().hex[:8]}"
    print(f"Starting batch={batch}, workers={workers}, stages={count}, {mode}", flush=True)
    with fixture.with_suffix(".log").open("w", encoding="utf-8") as log:
        p = subprocess.Popen([str(exe), str(fixture), str(captures), str(tools), str(workers),
                              str(batch), str(count), mode], stdout=log, stderr=subprocess.STDOUT)
        peak_private = peak_working = 0
        min_free = 1 << 63
        while p.poll() is None:
            private, working = memory_of_tree(p.pid)
            peak_private = max(peak_private, private)
            peak_working = max(peak_working, working)
            available = Memory()
            available.length = C.sizeof(available)
            if not kernel.GlobalMemoryStatusEx(C.byref(available)):
                p.terminate()
                p.wait()
                raise OSError(C.get_last_error())
            min_free = min(min_free, available.available)
            if available.available < 2 * 1024**3:
                # Terminate only OUR benchmark. Its owned jobs close/kill compiler children.
                p.terminate()
                p.wait()
                raise RuntimeError("Stopped own benchmark at the 2 GiB free-RAM floor")
            time.sleep(0.1)
    assert p.returncode == 0, fixture.with_suffix(".log").read_text(errors="replace")
    result = json.loads((fixture / "result.json").read_text())
    result.update(peak_tree_private_mib=round(peak_private / 1024**2, 1),
                  peak_tree_working_mib=round(peak_working / 1024**2, 1),
                  minimum_system_free_gib=round(min_free / 1024**3, 2), fixture=str(fixture))
    print(json.dumps(result), flush=True)
    return result


def compare(a, b):
    left = Path(a["fixture"]) / "spirv/runtime"
    right = Path(b["fixture"]) / "spirv/runtime"
    assert {p.name for p in left.iterdir()} == {p.name for p in right.iterdir()}
    for stage in left.iterdir():
        other = right / stage.name
        assert (stage / (stage.name + ".spv")).read_bytes() == (other / (stage.name + ".spv")).read_bytes(), stage.name
        rows = []
        for p in [stage, other]:
            with (p / "results.tsv").open(encoding="utf-8-sig", newline="") as f:
                row, = list(csv.DictReader(f, delimiter="\t"))
            assert row["hash"] == stage.name and row["status"] in ["ok", "ok-retry"]
            rows.append(row["resources"])
        assert rows[0] == rows[1], stage.name


results = [run(1), run(16), run(32), run(1), run(16)]
for result in results[1:]:
    compare(results[0], result)
regressions = [run(8, mode, 8, 1) for mode in ["changed-input", "invalid-program", "cancelled", "cache-conflict"]]
baseline = statistics.mean(r["seconds"] for r in results if r["batch"] == 1)
batched = statistics.mean(r["seconds"] for r in results if r["batch"] == 16)
report = {"cold_cache_runs": results, "regressions": regressions, "spirv_and_resources_equivalent": True,
          "batch16_speedup": baseline / batched, "gameplay_started": False}
(evidence / "results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
print("MEASURED batch16 speedup:", round(baseline / batched, 2), flush=True)
