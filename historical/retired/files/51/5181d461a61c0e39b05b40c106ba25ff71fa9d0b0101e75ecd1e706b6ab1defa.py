"""Run a Python stock-game harness on a WinSta0 desktop that never receives input."""
import argparse
import ctypes as c
from ctypes import wintypes as w
import json
import msvcrt
import os
from pathlib import Path
import runpy
import subprocess
import sys
import time
import uuid
from contextlib import ExitStack

K = c.WinDLL("kernel32", use_last_error=True)
U = c.WinDLL("user32", use_last_error=True)
HANDLE, DWORD, BOOL = w.HANDLE, w.DWORD, w.BOOL
PTR = c.c_void_p
SIZE = c.c_size_t
LPWSTR = w.LPWSTR
HANDLE_LIST = 0x00020002
STARTF_USESTDHANDLES = 0x100
CREATE_SUSPENDED = 0x4
CREATE_NO_WINDOW = 0x08000000
EXTENDED_STARTUPINFO_PRESENT = 0x00080000
DESKTOP_READOBJECTS = 0x1
# Read/create/write access only. Do not request DESKTOP_SWITCHDESKTOP.
DESKTOP_ACCESS = DESKTOP_READOBJECTS | 0x2 | 0x4 | 0x40 | 0x80

def sig(lib, name, result, *args):
    api = getattr(lib, name)
    api.restype, api.argtypes = result, args
    return api

class StartInfo(c.Structure):
    _fields_ = [
        ("cb", DWORD), ("reserved", LPWSTR), ("desktop", LPWSTR), ("title", LPWSTR),
        *[(n, DWORD) for n in ("x", "y", "xs", "ys", "xc", "yc", "fill", "flags")],
        ("show", w.WORD), ("reserved_count", w.WORD), ("reserved_data", PTR),
        ("stdin", HANDLE), ("stdout", HANDLE), ("stderr", HANDLE),
    ]

class StartInfoEx(c.Structure):
    _fields_ = [("info", StartInfo), ("attributes", PTR)]

class Process(c.Structure):
    _fields_ = [("process", HANDLE), ("thread", HANDLE), ("pid", DWORD), ("tid", DWORD)]

class JobLimit(c.Structure):
    _fields_ = [("per_process_time", c.c_longlong), ("per_job_time", c.c_longlong),
                ("flags", DWORD), ("min_ws", SIZE), ("max_ws", SIZE),
                ("max_processes", DWORD), ("affinity", SIZE), ("priority", DWORD),
                ("scheduling", DWORD)]

class JobExtended(c.Structure):
    _fields_ = [("limit", JobLimit), ("io", c.c_ulonglong * 6),
                ("process_memory", SIZE), ("job_memory", SIZE),
                ("peak_process", SIZE), ("peak_job", SIZE)]

get_desktop = sig(U, "GetThreadDesktop", HANDLE, DWORD)
thread_id = sig(K, "GetCurrentThreadId", DWORD)
station = sig(U, "GetProcessWindowStation", HANDLE)
input_desktop = sig(U, "OpenInputDesktop", HANDLE, DWORD, BOOL, DWORD)
desktop_create = sig(U, "CreateDesktopW", HANDLE, LPWSTR, LPWSTR, PTR, DWORD, DWORD, PTR)
desktop_set_thread = sig(U, "SetThreadDesktop", BOOL, HANDLE)
desktop_close = sig(U, "CloseDesktop", BOOL, HANDLE)
object_info = sig(U, "GetUserObjectInformationW", BOOL, HANDLE, c.c_int, PTR, DWORD, c.POINTER(DWORD))
foreground = sig(U, "GetForegroundWindow", HANDLE)
close = sig(K, "CloseHandle", BOOL, HANDLE)
proto = c.WINFUNCTYPE(BOOL, HANDLE, w.LPARAM)
desktop_windows = sig(U, "EnumDesktopWindows", BOOL, HANDLE, proto, w.LPARAM)
window_process = sig(U, "GetWindowThreadProcessId", DWORD, HANDLE, c.POINTER(DWORD))
create_job = sig(K, "CreateJobObjectW", HANDLE, PTR, LPWSTR)
set_job = sig(K, "SetInformationJobObject", BOOL, HANDLE, c.c_int, PTR, DWORD)
assign_job = sig(K, "AssignProcessToJobObject", BOOL, HANDLE, HANDLE)
in_job = sig(K, "IsProcessInJob", BOOL, HANDLE, HANDLE, c.POINTER(BOOL))
open_process = sig(K, "OpenProcess", HANDLE, DWORD, BOOL, DWORD)
terminate_process = sig(K, "TerminateProcess", BOOL, HANDLE, c.c_uint)
terminate_job = sig(K, "TerminateJobObject", BOOL, HANDLE, c.c_uint)
init_attrs = sig(K, "InitializeProcThreadAttributeList", BOOL, PTR, DWORD, DWORD, c.POINTER(SIZE))
update_attrs = sig(K, "UpdateProcThreadAttribute", BOOL, PTR, DWORD, SIZE, PTR, SIZE, PTR, PTR)
delete_attrs = sig(K, "DeleteProcThreadAttributeList", None, PTR)
create_process = sig(K, "CreateProcessW", BOOL, LPWSTR, LPWSTR, PTR, PTR, BOOL, DWORD, PTR, LPWSTR,
                     c.POINTER(StartInfoEx), c.POINTER(Process))
resume = sig(K, "ResumeThread", DWORD, HANDLE)
wait = sig(K, "WaitForSingleObject", DWORD, HANDLE, DWORD)
exit_code = sig(K, "GetExitCodeProcess", BOOL, HANDLE, c.POINTER(DWORD))

def need(ok, operation):
    if not ok:
        error = c.get_last_error()
        raise OSError(error, f"{operation}: {c.FormatError(error).strip()}")
    return ok

def obj_name(handle):
    buf = c.create_unicode_buffer(260)
    used = DWORD()
    need(object_info(handle, 2, buf, c.sizeof(buf), c.byref(used)), "UOI_NAME")
    return buf.value

def visible_desktop():
    handle = need(input_desktop(0, False, DESKTOP_READOBJECTS), "OpenInputDesktop")
    try:
        return obj_name(handle)
    finally:
        desktop_close(handle)

def windows(handle):
    result = []
    @proto
    def record(hwnd, data):
        pid = DWORD()
        window_process(hwnd, c.byref(pid))
        result.append((int(hwnd), pid.value))
        return True
    c.set_last_error(0)
    ok = desktop_windows(handle, record, 0)
    if not ok and c.get_last_error():
        need(ok, "EnumDesktopWindows")
    return result

def active_job_windows(job):
    handle = need(input_desktop(0, False, DESKTOP_READOBJECTS), "OpenInputDesktop")
    try:
        for hwnd, pid in windows(handle):
            proc = open_process(0x1000, False, pid)
            if not proc:
                continue
            try:
                matched = BOOL()
                if in_job(proc, job, c.byref(matched)) and matched.value:
                    return hwnd, pid
            finally:
                close(proc)
        return None
    finally:
        desktop_close(handle)

def isolate(argv, log, cwd, deadline, probe):
    window_station = obj_name(need(station(), "GetProcessWindowStation"))
    if window_station.casefold() != "winsta0":
        raise RuntimeError(f"Expected interactive WinSta0, found {window_station}")
    before = visible_desktop()
    foreground_before = int(foreground() or 0)
    original = need(get_desktop(thread_id()), "GetThreadDesktop")
    name = "NaviQA-" + uuid.uuid4().hex
    started = time.monotonic()
    samples = []
    with ExitStack() as cleanup:
        alternate = need(desktop_create(name, None, None, 0, DESKTOP_ACCESS, None), "CreateDesktopW")
        cleanup.callback(desktop_close, alternate)
        if obj_name(get_desktop(thread_id())).casefold() != obj_name(original).casefold():
            need(desktop_set_thread(original), "restore launcher thread desktop")
        if visible_desktop() != before or visible_desktop().casefold() == name.casefold():
            raise RuntimeError("Input desktop changed during isolation preflight")
        job = need(create_job(None, None), "CreateJobObjectW")
        cleanup.callback(close, job)
        limits = JobExtended()
        limits.limit.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        need(set_job(job, 9, c.byref(limits), c.sizeof(limits)), "SetInformationJobObject")
        f = cleanup.enter_context(log.open("xb", buffering=0))
        nul = cleanup.enter_context(open(os.devnull, "rb", buffering=0))
        handles = [msvcrt.get_osfhandle(nul.fileno()), msvcrt.get_osfhandle(f.fileno())]
        for handle in handles:
            os.set_handle_inheritable(handle, True)
        inherited = (HANDLE * len(handles))(*handles)
        size = SIZE()
        init_attrs(None, 1, 0, c.byref(size))
        if not size.value:
            need(False, "size process attribute list")
        bytes_ = c.create_string_buffer(size.value)
        need(init_attrs(bytes_, 1, 0, c.byref(size)), "InitializeProcThreadAttributeList")
        cleanup.callback(delete_attrs, bytes_)
        need(update_attrs(bytes_, 0, HANDLE_LIST, inherited, c.sizeof(inherited), None, None),
             "UpdateProcThreadAttribute handle list")
        setup = StartInfoEx()
        setup.info.cb = c.sizeof(setup)
        setup.info.desktop = f"{window_station}\\{name}"
        setup.info.flags = STARTF_USESTDHANDLES
        setup.info.stdin, setup.info.stdout, setup.info.stderr = handles[0], handles[1], handles[1]
        setup.attributes = c.cast(bytes_, PTR)
        proc = Process()
        command = [sys.executable, "-B", str(Path(__file__).resolve()), "--worker", name, *argv]
        command_line = c.create_unicode_buffer(subprocess.list2cmdline(command))
        need(create_process(sys.executable, command_line, None, None, True,
                            CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                            None, str(cwd), c.byref(setup), c.byref(proc)), "CreateProcessW suspended")
        cleanup.callback(close, proc.thread)
        cleanup.callback(close, proc.process)
        if not assign_job(job, proc.process):
            error = c.get_last_error()
            terminate_process(proc.process, 125)
            wait(proc.process, 5000)
            c.set_last_error(error)
            need(False, "AssignProcessToJobObject before resume")
        try:
            if resume(proc.thread) == 0xffffffff:
                need(False, "ResumeThread")
            while True:
                status = wait(proc.process, 100 if probe else 1000)
                if status not in (0, 258):
                    need(False, "wait isolated worker")
                active = visible_desktop()
                if active != before or active.casefold() == name.casefold() or active_job_windows(job):
                    raise RuntimeError("Input desktop changed or a job window reached it")
                if probe:
                    samples.append(dict(input=active, foreground=int(foreground() or 0), alternate=windows(alternate)))
                if status == 0:
                    break
                if time.monotonic() - started >= deadline:
                    raise TimeoutError(f"Isolated harness exceeded {deadline:g} seconds")
            code = DWORD()
            need(exit_code(proc.process, c.byref(code)), "GetExitCodeProcess")
            foreground_after = int(foreground() or 0)
            if probe and (foreground_before != foreground_after or
                          any(s["foreground"] != foreground_before for s in samples)):
                raise RuntimeError("Foreground identity changed during harmless proof")
            if probe and not any(len({pid for _, pid in s["alternate"]}) >= 2 for s in samples):
                raise RuntimeError("Did not observe both probe-generation window owners")
            print(json.dumps(dict(desktop=f"{window_station}\\{name}", input_before=before,
                                  input_after=active, foreground_before=foreground_before,
                                  foreground_after=foreground_after, worker_pid=proc.pid, exit=code.value,
                                  max_probe_window_owners=max((len({p for _,p in s["alternate"]})
                                      for s in samples), default=0), log=str(log))), flush=True)
            return code.value
        except BaseException:
            terminate_job(job, 125)
            wait(proc.process, 5000)
            raise

def verify_worker(expected):
    actual = obj_name(need(get_desktop(thread_id()), "GetThreadDesktop in worker"))
    where = obj_name(need(station(), "GetProcessWindowStation in worker"))
    active = visible_desktop()
    if actual != expected or active == expected or where.casefold() != "winsta0":
        raise RuntimeError(f"Isolated desktop attestation failed: {where}/{actual}, input {active}")
    print(f"isolated worker pid={os.getpid()} desktop={where}\\{actual} input={active}", flush=True)

def harmless_probe(expected, child):
    verify_worker(expected)
    create_window = sig(U, "CreateWindowExW", HANDLE, DWORD, LPWSTR, LPWSTR, DWORD, c.c_int, c.c_int,
                        c.c_int, c.c_int, HANDLE, HANDLE, HANDLE, PTR)
    destroy_window = sig(U, "DestroyWindow", BOOL, HANDLE)
    window = need(create_window(0, "STATIC", "Inactive desktop isolation test", 0x10cf0000,
                               10, 10, 160, 60, None, None, None, None), "create harmless window")
    print(f"probe window={int(window):#x} pid={os.getpid()} child={child}", flush=True)
    try:
        if child:
            time.sleep(0.9)
            return 0
        cp = subprocess.run([sys.executable, "-B", str(Path(__file__).resolve()),
                             "--probe-child", expected], check=False)
        if cp.returncode:
            return cp.returncode
        return 37  # Confirm exact, nonzero exit status survives the launcher.
    finally:
        destroy_window(window)

def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--probe-child":
        return harmless_probe(sys.argv[2], True)
    if len(sys.argv) > 1 and sys.argv[1] == "--worker":
        name, *args = sys.argv[2:]
        verify_worker(name)
        if args == ["--harmless-window"]:
            return harmless_probe(name, False)
        harness = Path(args[0]).resolve(strict=True)
        sys.path.insert(0, str(harness.parent))
        sys.argv = [str(harness), *args[1:]]
        runpy.run_path(str(harness), run_name="__main__")
        return 0
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log", required=True, type=Path)
    parser.add_argument("--cwd", type=Path, default=Path.cwd())
    parser.add_argument("--timeout", type=float, default=370)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("harness", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.harness[:1] == ["--"]:
        args.harness.pop(0)
    if args.self_test == bool(args.harness) or not 0 < args.timeout <= 900:
        parser.error("supply a harness or --self-test, with a timeout of 1–900 seconds")
    log = args.log.resolve()
    cwd = args.cwd.resolve(strict=True)
    launcher_args = ["--harmless-window"] if args.self_test else [str(Path(args.harness[0]).resolve(strict=True)),
                                                                   *args.harness[1:]]
    return isolate(launcher_args, log, cwd, args.timeout, args.self_test)

if __name__ == "__main__":
    raise SystemExit(main())