"""Shared memory and capture policy for private renderer tests."""

import ctypes
import subprocess
import time
from ctypes import wintypes


MIB = 1024 * 1024
# Use the archived 8d5a Field high-water delta (24,948 MiB) plus the largest
# transient unobserved commit in the counter investigation (4,224 MiB).
GAME_COMMIT_MIB = 24_948 + 4_224
COMMIT_RESERVE_MIB = 4_224


class PerformanceInfo(ctypes.Structure):
    _fields_ = [("size", wintypes.DWORD)] + [
        (name, ctypes.c_size_t) for name in (
            "commit_total", "commit_limit", "commit_peak", "physical_total",
            "physical_available", "system_cache", "kernel_total", "kernel_paged",
            "kernel_nonpaged", "page_size",
        )
    ] + [(name, wintypes.DWORD) for name in ("handles", "processes", "threads")]


def available_commit_mib():
    info = PerformanceInfo()
    info.size = ctypes.sizeof(info)
    get_info = ctypes.WinDLL("psapi", use_last_error=True).GetPerformanceInfo
    get_info.argtypes = [ctypes.POINTER(PerformanceInfo), wintypes.DWORD]
    get_info.restype = wintypes.BOOL
    if not get_info(ctypes.byref(info), info.size):
        raise ctypes.WinError(ctypes.get_last_error())
    return max(0, info.commit_limit - info.commit_total) * info.page_size // MIB


class CommitPressure(RuntimeError):
    def __init__(self, when, available, required):
        self.receipt = {"when": when, "available_mib": available, "required_mib": required}
        super().__init__(f"Protected {when} needs {required} MiB of system commit headroom; {available} MiB available")


def require_start_commit(required_mib, *, reserve_mib=COMMIT_RESERVE_MIB):
    if not 0 < reserve_mib <= required_mib:
        raise ValueError("The protected test must allow for system commit already in use")
    available = available_commit_mib()
    if available < required_mib:
        raise CommitPressure("startup", available, required_mib)
    return available


def wait_with_commit_guard(process, timeout, receipt, *, reserve_mib=COMMIT_RESERVE_MIB, poll_seconds=0.5, on_poll=None):
    """Leave the owning launch context to close only its private process on refusal."""
    deadline = time.monotonic() + timeout
    while True:
        code = process.poll()
        if code is not None:
            return code
        available = available_commit_mib()
        receipt["lowest_available_mib"] = min(available, receipt.get("lowest_available_mib", available))
        if available < reserve_mib:
            raise CommitPressure("run", available, reserve_mib)
        if on_poll:
            on_poll()
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise subprocess.TimeoutExpired(process.args, timeout)
        try:
            return process.wait(timeout=min(poll_seconds, remaining))
        except subprocess.TimeoutExpired:
            continue
