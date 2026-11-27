"""Verify startup and descendant window isolation with noninteractive windows."""

import ctypes as c
from ctypes import wintypes as w
import json
import os
from pathlib import Path
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from isolated_desktop import input_desktop_name, kernel, launch, thread_desktop_name, user


def make_window(role):
    test_desktop = os.environ["NX2NAVI_TEST_DESKTOP_NAME"]
    owned_desktop = thread_desktop_name()
    active_desktop = input_desktop_name()
    if not test_desktop.startswith("NX2NaviTest-") or owned_desktop != test_desktop or active_desktop == owned_desktop:
        raise RuntimeError("The window was refused before creation because the test desktop is not isolated")
    user.CreateWindowExW.argtypes = [w.DWORD, w.LPCWSTR, w.LPCWSTR, w.DWORD, c.c_int, c.c_int, c.c_int,
                                     c.c_int, w.HWND, w.HMENU, w.HINSTANCE, c.c_void_p]
    user.CreateWindowExW.restype = w.HWND
    user.DestroyWindow.argtypes = [w.HWND]
    user.DestroyWindow.restype = w.BOOL
    kernel.GetModuleHandleW.argtypes = [w.LPCWSTR]
    kernel.GetModuleHandleW.restype = w.HINSTANCE
    hwnd = user.CreateWindowExW(0x08000080, "STATIC", "Isolated desktop self-test", 0x90000000,
                                0, 0, 32, 32, None, None, kernel.GetModuleHandleW(None), None)
    if not hwnd:
        raise c.WinError(c.get_last_error())
    try:
        print(json.dumps({"role": role, "desktop": owned_desktop, "input_desktop": active_desktop,
                          "desktop_dimensions": [user.GetSystemMetrics(0), user.GetSystemMetrics(1)],
                          "created_window": True}), flush=True)
        if role in {"child", "timeout", "orphan"}:
            descendant = "descendant" if role == "child" else "helper"
            helper = subprocess.Popen([sys.executable, "-B", str(Path(__file__).resolve()), descendant],
                                      stdin=subprocess.DEVNULL, stdout=sys.stdout, stderr=sys.stderr,
                                      close_fds=True, creationflags=subprocess.CREATE_NO_WINDOW)
            if role == "child" and helper.wait(timeout=10):
                raise RuntimeError("The ordinary descendant self-test failed")
        time.sleep(60 if role in {"timeout", "helper"} else 0.25)
        if input_desktop_name() == owned_desktop:
            raise RuntimeError("Test desktop became the input desktop")
    finally:
        user.DestroyWindow(hwnd)


def run_case(role):
    destination = HERE / f"desktop-selftest-{role}.log"
    argv = [sys.executable, "-B", str(Path(__file__).resolve()), role]
    minimum_active = {"child": 0, "timeout": 2, "orphan": 1}[role]
    with destination.open("wb") as output:
        try:
            with launch(argv, cwd=HERE, env=os.environ, stdout=output) as child:
                if role == "timeout":
                    deadline = time.monotonic() + 5
                    while b'"role": "helper"' not in destination.read_bytes():
                        if time.monotonic() > deadline:
                            raise RuntimeError("Protected timeout case did not start its helper")
                        time.sleep(0.025)
                    active = child.active_processes()
                    assert active >= minimum_active, (role, active, child.pid, destination.read_bytes())
                    child.wait(timeout=0.01)
                    raise RuntimeError("Protected timeout case did not actually time out")
                elif child.wait(timeout=15):
                    raise RuntimeError(destination.read_text(encoding="utf-8", errors="replace"))
                elif role == "child":
                    # Job accounting can lag briefly after the root process handle is signaled.
                    deadline = time.monotonic() + 1
                    while child.active_processes() and time.monotonic() < deadline:
                        time.sleep(0.025)
        except subprocess.TimeoutExpired:
            if role != "timeout":
                raise
    facts = [json.loads(line) for line in destination.read_bytes().splitlines()]
    result = child.test_desktop
    assert {row["role"] for row in facts} == {role, "descendant" if role == "child" else "helper"}
    assert all(row["created_window"] and row["desktop"] == result["desktop"] and
               row["input_desktop"] == result["input_before"] for row in facts)
    assert result["input_before"] == result["input_after"] and result["input_samples"] == [result["input_before"]]
    assert result["launcher_before"] == result["launcher_after"] and result["window_seen_on_test_desktop"]
    assert not result["isolated_desktop_became_input"] and result["desktop_handle_closed"] and result["process_handle_closed"]
    if role == "child":
        assert result["job_processes_before_cleanup"] == 0, (role, result)
    else:
        # A redirected Python can start a wrapper as well as the actual interpreter.
        assert result["job_processes_before_cleanup"] >= minimum_active, (role, result)
    assert result["job_handle_closed"] and result["job_processes_after_cleanup"] == 0
    return {"launcher": result, "windows": facts}


def main():
    cases = {role: run_case(role) for role in ("child", "timeout", "orphan")}
    receipt = {"cases": cases, "passed": True}
    (HERE / "desktop-selftest.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8", newline="\n")
    print("Isolated Win32 windows stayed off the input desktop. Timeout and orphan helpers were reaped.")


if __name__ == "__main__":
    if len(sys.argv) == 2:
        make_window(sys.argv[1])
    else:
        main()
