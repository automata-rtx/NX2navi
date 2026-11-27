"""Compact Windows replay sample report from the existing in-process profiler."""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
from pathlib import Path, PureWindowsPath
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tools"))
from prof_report import load_map, load_profile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("profile", type=Path)
parser.add_argument("executable", type=Path)
parser.add_argument("toolchain", type=Path, help="Directory containing nm.exe and objdump.exe")
parser.add_argument("--map", type=Path, help="Fallback link map if the executable lacks local symbols")
args = parser.parse_args()
profile = load_profile(args.profile)
total = profile["samples"]
if not total:
    raise SystemExit("The profiler recorded no samples")

def tool(program, *options):
    return subprocess.check_output([str(args.toolchain / (program + ".exe")), *map(str, options)],
                                   encoding="utf-8", errors="replace")

def nm_symbols():
    symbols = {}
    try:
        listing = tool("nm", "-n", args.executable)
    except subprocess.CalledProcessError:
        listing = ""
    for line in listing.splitlines():
        match = re.match(r"^([0-9A-Fa-f]+) [Tt] (\S+)$", line)
        if match and match[2] != ".text":
            symbols.setdefault(int(match[1], 16), match[2])
    if symbols:
        return sorted(symbols), symbols
    if args.map:
        addresses, names = load_map(args.map)
        return addresses, dict(zip(addresses, names))
    raise SystemExit("No executable symbols found. Provide its matching link map.")

addr, symbols = nm_symbols()
link_base = addr[0] & ~0xFFFFF
image = next((row for row in profile["modules"] if row[0] == profile["base"]), None)
if not image:
    raise SystemExit("Executable base missing from profile module list")
modules = sorted(profile["modules"])
bases = [row[0] for row in modules]
system = {"ntdll.dll", "kernelbase.dll", "kernel32.dll", "win32u.dll",
          "ucrtbase.dll", "msvcrt.dll", "user32.dll", "gdi32full.dll"}
driver = re.compile(r"^(nvoglv|nvgpucomp|nvldumd|nvapi|amdvlk|amdxc|igvk|igc|libvulkan_)\w*\.dll$")
wait = re.compile(r"^(?:Nt|Zw)(?:Wait|DelayExecution|SignalAndWait|RemoveIoCompletion|"
                  r"UserMsgWaitForMultipleObjectsEx|GdiDdDDIWait)")

def exports(path):
    """Read local exports without loading DLLs. Syscall thunks need no vendor PDB."""
    by_ordinal = {}
    names = {}
    try:
        listing = tool("objdump", "-p", path)
    except (OSError, subprocess.CalledProcessError):
        return [], names
    for line in listing.splitlines():
        location = re.match(r"^\s*\[\s*\d+\]\s+\+base\[\s*(\d+)\]\s+([0-9a-f]+) Export RVA$", line)
        if location:
            by_ordinal[int(location[1])] = int(location[2], 16)
            continue
        name = re.match(r"^\s*\[\s*\d+\]\s+\+base\[\s*(\d+)\]\s+[0-9a-f]+\s+(\S+)$", line)
        if name:
            rva = by_ordinal.get(int(name[1]))
            if rva:
                # Nt and Zw can share a stub. Prefer the public Nt spelling.
                if rva not in names or name[2].startswith("Nt"):
                    names[rva] = name[2]
    return sorted(names), names

outside = {base: exports(path) for base, _, path in modules
           if PureWindowsPath(path).name.lower() in {"ntdll.dll", "win32u.dll"}}

def where(rip, call=False):
    i = bisect_right(bases, rip) - 1
    if i < 0 or rip >= modules[i][0] + modules[i][1]:
        return "Unmapped", "?"
    base, _, path = modules[i]
    name = PureWindowsPath(path).name.lower()
    if base == image[0]:
        j = bisect_right(addr, link_base + (rip - base) - int(call)) - 1
        symbol = symbols[addr[j]] if j >= 0 else "?"
        if symbol == "?":
            return "App symbol missing", symbol
        return ("Guest code" if symbol.startswith("f_") else "App runtime"), symbol
    rva = rip - base
    exp, names = outside.get(base, ([], {}))
    j = bisect_right(exp, rva) - 1
    symbol = names[exp[j]] if j >= 0 and rva - exp[j] < 32 else ""
    if symbol and wait.match(symbol):
        return "Windows wait stub", name + "!" + symbol
    if driver.match(name):
        return "Graphics driver", name + f"!+{rva:#x}"
    if name == "vulkan-1.dll":
        return "Vulkan loader", name + f"!+{rva:#x}"
    if name in system:
        return "Windows unresolved state", name + (f"!{symbol}" if symbol else f"!+{rva:#x}")
    return "Other DLL", name + f"!+{rva:#x}"

def show(title, counts, limit, denominator=total):
    if not counts:
        return
    print(f"\n{title}")
    for key, n in counts.most_common(limit):
        print(f"{100*n/denominator:6.2f}% {n:7d}  {key}")
    remainder = sum(counts.values()) - sum(n for _, n in counts.most_common(limit))
    if remainder:
        print(f"{100*remainder/denominator:6.2f}% {remainder:7d}  Other entries in group")

rips = sum(n for _, n in profile["rips"])
chains = sum(n for n, _ in profile["stacks"])
observed_threads = ", ".join(f"{tid}:{n}" for tid, n, _ in profile["threads"] if n)
print(f"Samples {total}, RIPs accounted {rips}, chains accounted {chains}, threads {observed_threads}.")
print("Wall samples from a nominal 1 ms timer plus collection time. "
      "A wait stub is evidence of a wait call. Other leaves do not establish on-CPU state. "
      "Chain truncation and sampling delays may bias shares.")
kinds = Counter({"RIP omitted": total - rips})
self_app = Counter()
for rip, n in profile["rips"]:
    kind, symbol = where(rip)
    kinds[kind] += n
    if kind == "App runtime":
        self_app[symbol] += n
show("Leaf category, share of all successful samples", +kinds, 10)
show("App runtime leaf, share of all successful samples", self_app, 12)
callers = defaultdict(Counter)
incl = Counter()
wait_paths = Counter()
replay = Counter()
for n, stack in profile["stacks"]:
    if not stack:
        continue
    kind, leaf = where(stack[0])
    frames = [where(rip, call=i > 0) for i, rip in enumerate(stack)]
    app = [sym for cat, sym in frames if cat == "App runtime"]
    if kind in {"Graphics driver", "Vulkan loader", "Windows wait stub", "Windows unresolved state"}:
        callers[kind][app[0] if app else "(no app runtime frame)"] += n
    if kind == "Windows wait stub":
        wait_paths[leaf] += n
    if "vk_exec_record" in app:
        replay[kind] += n
    for sym in set(app):
        incl[sym] += n
print(f"\nVerified vk_exec_record ancestry {sum(replay.values())}/{total} samples; "
      "the remainder may be outside replay or have no retained frame.")
show("Categories within verified replay ancestry (share of all successful samples)", replay, 10)
show("Inclusive app runtime frames (overlap, share of all successful samples)", incl, 12)
show("Explicit wait thunks (share of all successful samples)", wait_paths, 8)
for kind in ("Graphics driver", "Vulkan loader", "Windows wait stub", "Windows unresolved state"):
    show(kind + " nearest app caller (share of all successful samples)", callers[kind], 7)

