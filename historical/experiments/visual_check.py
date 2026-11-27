"""Capture the benchmark game client for visual review. Keep scored movement free of screenshot work."""
import csv
import ctypes as c
from ctypes import wintypes as w
from pathlib import Path
import time

from PIL import ImageGrab

ROOT = Path(__file__).resolve().parent
RUNS = ROOT / "runs"
USER = c.windll.user32
KERNEL = c.windll.kernel32
USER.SetProcessDPIAware()
KERNEL.OpenProcess.restype = w.HANDLE
KERNEL.QueryFullProcessImageNameW.argtypes = (w.HANDLE, w.DWORD, w.LPWSTR, c.POINTER(w.DWORD))
KERNEL.CloseHandle.argtypes = (w.HANDLE,)


def fork_phase(file):
    with file.open("rb") as trace:
        trace.seek(max(0, file.stat().st_size - 4096))
        rows = trace.read().splitlines()[:-1]
    row = next(csv.reader([rows[-1].decode()]))
    world = int(row[3]) / 1e6
    if 1 <= world < 3.5:
        return "entry"
    if 8 <= world <= 19:
        return "movement"


def capture(game, dest):
    hwnd = USER.GetForegroundWindow()
    pid = w.DWORD()
    USER.GetWindowThreadProcessId(hwnd, c.byref(pid))
    proc = KERNEL.OpenProcess(0x1000, False, pid)
    if not proc:
        return
    buf = c.create_unicode_buffer(32768)
    size = w.DWORD(len(buf))
    try:
        if not KERNEL.QueryFullProcessImageNameW(proc, 0, buf, c.byref(size)) or Path(buf.value) != game:
            return
    finally:
        KERNEL.CloseHandle(proc)
    rect = w.RECT()
    if not USER.GetClientRect(hwnd, c.byref(rect)) or rect.right < 1500 or rect.bottom < 650:
        return
    p = w.POINT(0, 0)
    USER.ClientToScreen(hwnd, c.byref(p))
    # Read the displayed client rectangle. A window-owned bitmap can retain an earlier Vulkan picture.
    image = ImageGrab.grab((p.x,p.y,p.x + rect.right,p.y + rect.bottom), all_screens=True)
    if USER.GetForegroundWindow() != hwnd:
        return
    image.thumbnail((960, 540))
    if dest.parent.is_dir():
        image.save(dest)
        print(dest, flush=True)


def watch():
    native = {}
    while True:
        for file in list(RUNS.glob("*/fork-*/app.csv")) + list(RUNS.glob("*/nx-*/game.log")):
            folder = file.parent
            scored = folder.parent.name.startswith(("scored-", "diagnostic-replay-prebuild-"))
            movement_image = not scored or folder.parent.name.startswith(("diagnostic-replay-prebuild-ordered-","diagnostic-replay-prebuild-successor-","diagnostic-replay-prebuild-lookup-"))
            try:
                if (folder/"visual-entry.png").exists() and (not movement_image or (folder/"visual-movement.png").exists()):
                    continue
                if file.name == "app.csv":
                    phase = fork_phase(file)
                    game = Path("F:/Games/TriforceFork-Benchmark/Triforce.exe")
                else:
                    offset,world,movement = native.get(file, (0,None,None))
                    now = time.monotonic()
                    with file.open("rb") as log:
                        log.seek(offset)
                        data = log.read()
                        offset += len(data)
                    if world is None and b"world clock starts at present " in data:
                        world = now
                    if movement is None and (b"route cadence marker: movement-start " in data or
                                             b"segment: 'movement-start' starts at frame " in data):
                        movement = now
                    native[file] = (offset,world,movement)
                    if world is not None and movement is None and 1 <= now-world < 3.5:
                        phase = "entry"
                    elif movement is not None and 2 <= now-movement < 7:
                        phase = "movement"
                    else:
                        continue
                    candidate = "replay-" in folder.parent.name
                    game = ROOT/"2nx2navi"/("ocarina-replay-candidate.exe" if candidate else "ocarina-writer-growth.exe")
                    if folder.parent.name.startswith("diagnostic-replay-prebuild-binding-"):
                        game = ROOT/"2nx2navi"/"ocarina-binding-audit.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-texture-"):
                        game = ROOT/"2nx2navi"/"ocarina-texture-reuse.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-address-"):
                        game = ROOT/"2nx2navi"/"ocarina-address-index.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-draw-"):
                        game = ROOT/"2nx2navi"/"ocarina-draw-reuse.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-finite-"):
                        game = ROOT/"2nx2navi"/"ocarina-finite-handles.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-origin-"):
                        game = ROOT/"2nx2navi"/"ocarina-finite-origin.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-mirror-"):
                        game = ROOT/"2nx2navi"/"ocarina-finite-mirror.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-choice-"):
                        game = ROOT/"2nx2navi"/"ocarina-native-choice-refresh.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-watch-"):
                        game = ROOT/"2nx2navi"/"ocarina-authority-watch.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-lookup-"):
                        game = ROOT/"2nx2navi"/"ocarina-resource-lookup.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-successor-"):
                        game = ROOT/"2nx2navi"/"ocarina-ordered-successor.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-ordered-"):
                        game = ROOT/"2nx2navi"/"ocarina-ordered-draw.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-reuse-"):
                        game = ROOT/"2nx2navi"/"ocarina-renderer-reuse.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-streamline-"):
                        game = ROOT/"2nx2navi"/"ocarina-replay-streamline.exe"
                    elif folder.parent.name.startswith("diagnostic-replay-prebuild-player-"):
                        game = ROOT/"2nx2navi"/"ocarina-player-cadence.exe"
                if phase and (phase == "entry" or movement_image):
                    dest = folder/f"visual-{phase}.png"
                    if not dest.exists():
                        capture(game,dest)
            except (OSError,IndexError,UnicodeError,ValueError,StopIteration):
                continue
        time.sleep(0.8)


if __name__ == "__main__":
    watch()
