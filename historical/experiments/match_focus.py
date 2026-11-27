"""Activate only the benchmark process's visible game window and verify the foreground owner."""
import ctypes as ct
from ctypes import wintypes as win
import time

user = ct.WinDLL("user32", use_last_error=True)
kernel = ct.WinDLL("kernel32", use_last_error=True)
visit_type = ct.WINFUNCTYPE(win.BOOL, win.HWND, win.LPARAM)
user.EnumWindows.argtypes = [visit_type, win.LPARAM]
user.GetForegroundWindow.restype = win.HWND
user.GetWindowThreadProcessId.argtypes = [win.HWND, ct.POINTER(win.DWORD)]
user.GetWindowThreadProcessId.restype = win.DWORD
user.GetClientRect.argtypes = [win.HWND, ct.POINTER(win.RECT)]
user.SetForegroundWindow.argtypes = [win.HWND]
user.IsWindowVisible.argtypes = [win.HWND]
user.IsIconic.argtypes = [win.HWND]
user.ShowWindowAsync.argtypes = [win.HWND, ct.c_int]
user.BringWindowToTop.argtypes = [win.HWND]
user.AttachThreadInput.argtypes = [win.DWORD, win.DWORD, win.BOOL]


def owner(window):
    pid = win.DWORD()
    tid = user.GetWindowThreadProcessId(window, ct.byref(pid)) if window else 0
    return tid, pid.value


def game_window(pid):
    windows = []

    @visit_type
    def visit(hwnd, _):
        if owner(hwnd)[1] == pid and user.IsWindowVisible(hwnd):
            rect = win.RECT()
            if user.GetClientRect(hwnd, ct.byref(rect)) and rect.right >= 640 and rect.bottom >= 360:
                windows.append((rect.right * rect.bottom, hwnd))
        return True

    user.EnumWindows(visit, 0)
    return max(windows)[1] if windows else None


def focus(pid, seconds=15):
    start = time.monotonic()
    attempts = 0
    while time.monotonic() - start < seconds:
        hwnd = game_window(pid)
        if hwnd:
            current = user.GetForegroundWindow()
            if hwnd == current:
                return dict(pid=pid, hwnd=int(hwnd), attempts=attempts, seconds=round(time.monotonic()-start, 3))
            attempts += 1
            if user.IsIconic(hwnd):
                user.ShowWindowAsync(hwnd, 9)  # SW_RESTORE
            if not user.SetForegroundWindow(hwnd):
                this = kernel.GetCurrentThreadId()
                other = owner(current)[0]
                attached = other and this != other and user.AttachThreadInput(this, other, True)
                try:
                    user.BringWindowToTop(hwnd)
                    user.SetForegroundWindow(hwnd)
                finally:
                    if attached:
                        user.AttachThreadInput(this, other, False)
        time.sleep(.08)
    raise RuntimeError(f"Could not verify foreground game window for benchmark PID {pid}")
