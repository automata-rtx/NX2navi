"""Start one protected test on a Win32 desktop that never becomes the input desktop."""

from contextlib import contextmanager
import ctypes as c
from ctypes import wintypes as w
import msvcrt
import os
from queue import Queue
import subprocess
from threading import Event, Thread
from time import monotonic, sleep
from uuid import uuid4


user = c.WinDLL("user32", use_last_error=True)
kernel = c.WinDLL("kernel32", use_last_error=True)
DESKTOP_READOBJECTS = 0x0001
DESKTOP_CREATEWINDOW = 0x0002
DESKTOP_CREATEMENU = 0x0004
DESKTOP_ENUMERATE = 0x0040
DESKTOP_WRITEOBJECTS = 0x0080
DESKTOP_ACCESS = (DESKTOP_READOBJECTS | DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU |
                  DESKTOP_ENUMERATE | DESKTOP_WRITEOBJECTS)
UOI_NAME = 2
PROC_THREAD_ATTRIBUTE_HANDLE_LIST = 0x00020002
PROC_THREAD_ATTRIBUTE_JOB_LIST = 0x0002000D
JOB_OBJECT_BASIC_ACCOUNTING_INFORMATION = 1
JOB_OBJECT_EXTENDED_LIMIT_INFORMATION = 9
JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000
JOB_OBJECT_LIMIT_JOB_MEMORY = 0x00000200


class StartupInfo(c.Structure):
    _fields_ = [("size", w.DWORD), ("reserved", w.LPWSTR), ("desktop", w.LPWSTR), ("title", w.LPWSTR),
                ("x", w.DWORD), ("y", w.DWORD), ("width", w.DWORD), ("height", w.DWORD),
                ("chars_x", w.DWORD), ("chars_y", w.DWORD), ("fill", w.DWORD), ("flags", w.DWORD),
                ("show", w.WORD), ("extra_len", w.WORD), ("extra", c.c_void_p),
                ("stdin", w.HANDLE), ("stdout", w.HANDLE), ("stderr", w.HANDLE)]


class StartupInfoEx(c.Structure):
    _fields_ = [("startup", StartupInfo), ("attributes", c.c_void_p)]


class ProcessInfo(c.Structure):
    _fields_ = [("process", w.HANDLE), ("thread", w.HANDLE), ("pid", w.DWORD), ("tid", w.DWORD)]


class BasicJobLimits(c.Structure):
    _fields_ = [("process_time", c.c_longlong), ("job_time", c.c_longlong), ("flags", w.DWORD),
                ("minimum_working_set", c.c_size_t), ("maximum_working_set", c.c_size_t),
                ("active_process_limit", w.DWORD), ("affinity", c.c_size_t),
                ("priority_class", w.DWORD), ("scheduling_class", w.DWORD)]


class ExtendedJobLimits(c.Structure):
    _fields_ = [("basic", BasicJobLimits), ("io_counters", c.c_ulonglong * 6),
                ("process_memory_limit", c.c_size_t), ("job_memory_limit", c.c_size_t),
                ("peak_process_memory", c.c_size_t), ("peak_job_memory", c.c_size_t)]


class JobAccounting(c.Structure):
    _fields_ = [("cpu_times", c.c_longlong * 4), ("page_faults", w.DWORD), ("total_processes", w.DWORD),
                ("active_processes", w.DWORD), ("terminated_processes", w.DWORD)]


window_callback = c.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
user.CreateDesktopW.argtypes = [w.LPCWSTR, w.LPCWSTR, c.c_void_p, w.DWORD, w.DWORD, c.c_void_p]
user.CreateDesktopW.restype = w.HANDLE
user.CloseDesktop.argtypes = [w.HANDLE]
user.CloseDesktop.restype = w.BOOL
user.OpenInputDesktop.argtypes = [w.DWORD, w.BOOL, w.DWORD]
user.OpenInputDesktop.restype = w.HANDLE
user.GetThreadDesktop.argtypes = [w.DWORD]
user.GetThreadDesktop.restype = w.HANDLE
user.GetUserObjectInformationW.argtypes = [w.HANDLE, c.c_int, c.c_void_p, w.DWORD, c.POINTER(w.DWORD)]
user.GetUserObjectInformationW.restype = w.BOOL
user.EnumDesktopWindows.argtypes = [w.HANDLE, window_callback, w.LPARAM]
user.EnumDesktopWindows.restype = w.BOOL
user.GetWindowThreadProcessId.argtypes = [w.HWND, c.POINTER(w.DWORD)]
user.GetWindowThreadProcessId.restype = w.DWORD
user.GetProcessWindowStation.restype = w.HANDLE
kernel.GetCurrentThreadId.argtypes = []
kernel.GetCurrentThreadId.restype = w.DWORD
kernel.GetCurrentProcess.restype = w.HANDLE
kernel.DuplicateHandle.argtypes = [w.HANDLE, w.HANDLE, w.HANDLE, c.POINTER(w.HANDLE), w.DWORD, w.BOOL, w.DWORD]
kernel.DuplicateHandle.restype = w.BOOL
kernel.CloseHandle.argtypes = [w.HANDLE]
kernel.CloseHandle.restype = w.BOOL
kernel.InitializeProcThreadAttributeList.argtypes = [c.c_void_p, w.DWORD, w.DWORD, c.POINTER(c.c_size_t)]
kernel.InitializeProcThreadAttributeList.restype = w.BOOL
kernel.UpdateProcThreadAttribute.argtypes = [c.c_void_p, w.DWORD, c.c_size_t, c.c_void_p,
                                            c.c_size_t, c.c_void_p, c.c_void_p]
kernel.UpdateProcThreadAttribute.restype = w.BOOL
kernel.DeleteProcThreadAttributeList.argtypes = [c.c_void_p]
kernel.DeleteProcThreadAttributeList.restype = None
kernel.CreateProcessW.argtypes = [w.LPCWSTR, w.LPWSTR, c.c_void_p, c.c_void_p, w.BOOL, w.DWORD, c.c_void_p,
                                w.LPCWSTR, c.POINTER(StartupInfoEx), c.POINTER(ProcessInfo)]
kernel.CreateProcessW.restype = w.BOOL
kernel.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
kernel.WaitForSingleObject.restype = w.DWORD
kernel.GetExitCodeProcess.argtypes = [w.HANDLE, c.POINTER(w.DWORD)]
kernel.GetExitCodeProcess.restype = w.BOOL
kernel.CreateJobObjectW.argtypes = [c.c_void_p, w.LPCWSTR]
kernel.CreateJobObjectW.restype = w.HANDLE
kernel.SetInformationJobObject.argtypes = [w.HANDLE, c.c_int, c.c_void_p, w.DWORD]
kernel.SetInformationJobObject.restype = w.BOOL
kernel.QueryInformationJobObject.argtypes = [w.HANDLE, c.c_int, c.c_void_p, w.DWORD, c.POINTER(w.DWORD)]
kernel.QueryInformationJobObject.restype = w.BOOL
kernel.TerminateJobObject.argtypes = [w.HANDLE, w.UINT]
kernel.TerminateJobObject.restype = w.BOOL


class TestProcess:
    def __init__(self, argv, info, job):
        self.args = argv
        self.pid = info.pid
        self.handle = info.process
        self.job = job
        self.returncode = None

    def wait(self, timeout=None):
        if self.returncode is None:
            milliseconds = 0xFFFFFFFF if timeout is None else min(0xFFFFFFFE, max(0, round(1000 * timeout)))
            status = kernel.WaitForSingleObject(self.handle, milliseconds)
            if status == 0x102:
                raise subprocess.TimeoutExpired(self.args, timeout)
            code = w.DWORD()
            if status != 0 or not kernel.GetExitCodeProcess(self.handle, c.byref(code)):
                raise c.WinError(c.get_last_error())
            self.returncode = code.value
        return self.returncode

    def poll(self):
        try:
            return self.wait(timeout=0)
        except subprocess.TimeoutExpired:
            return None

    def terminate(self):
        if not kernel.TerminateJobObject(self.job, 1):
            raise c.WinError(c.get_last_error())

    def active_processes(self):
        accounting = JobAccounting()
        if not kernel.QueryInformationJobObject(self.job, JOB_OBJECT_BASIC_ACCOUNTING_INFORMATION,
                                                c.byref(accounting), c.sizeof(accounting), None):
            raise c.WinError(c.get_last_error())
        return accounting.active_processes

    def peak_commit_bytes(self):
        limits = ExtendedJobLimits()
        if not kernel.QueryInformationJobObject(self.job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION,
                                                c.byref(limits), c.sizeof(limits), None):
            raise c.WinError(c.get_last_error())
        return limits.peak_job_memory

    def drain(self):
        active_before = self.active_processes()
        if active_before:
            self.terminate()
            deadline = monotonic() + 20
            while self.active_processes():
                if monotonic() >= deadline:
                    raise RuntimeError("Protected job still has live processes after termination")
                sleep(0.025)
        self.wait(timeout=20)
        return active_before


def create_process(argv, cwd, env, stdout, stderr, desktop, job):
    command = c.create_unicode_buffer(subprocess.list2cmdline(argv))
    environment = c.create_unicode_buffer("\0".join(f"{k}={v}" for k, v in sorted(env.items(), key=lambda p: p[0].upper())) + "\0")
    current = kernel.GetCurrentProcess()
    duplicated = []

    def inherit(stream):
        handle = w.HANDLE()
        if not kernel.DuplicateHandle(current, msvcrt.get_osfhandle(stream.fileno()), current, c.byref(handle), 0, True, 2):
            raise c.WinError(c.get_last_error())
        duplicated.append(handle)
        return handle

    size = c.c_size_t()
    kernel.InitializeProcThreadAttributeList(None, 2, 0, c.byref(size))
    if not size.value:
        raise c.WinError(c.get_last_error())
    attributes = c.create_string_buffer(size.value)
    if not kernel.InitializeProcThreadAttributeList(attributes, 2, 0, c.byref(size)):
        raise c.WinError(c.get_last_error())
    try:
        with open(os.devnull, "rb") as empty_input:
            stdin_handle = inherit(empty_input)
        stdout_handle = inherit(stdout)
        stderr_handle = stdout_handle if stderr == subprocess.STDOUT else inherit(stderr)
        allow = (w.HANDLE * len(duplicated))(*(h.value for h in duplicated))
        if not kernel.UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                allow, c.sizeof(allow), None, None):
            raise c.WinError(c.get_last_error())
        # Associate the process at creation, before it can spawn a helper.
        jobs = (w.HANDLE * 1)(job)
        if not kernel.UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                                jobs, c.sizeof(jobs), None, None):
            raise c.WinError(c.get_last_error())
        startup = StartupInfoEx(StartupInfo(size=c.sizeof(StartupInfoEx), desktop=desktop,
            flags=subprocess.STARTF_USESHOWWINDOW | subprocess.STARTF_USESTDHANDLES, show=subprocess.SW_HIDE,
            stdin=stdin_handle, stdout=stdout_handle, stderr=stderr_handle), c.cast(attributes, c.c_void_p))
        info = ProcessInfo()
        flags = subprocess.CREATE_NO_WINDOW | 0x00000400 | 0x00080000
        if not kernel.CreateProcessW(argv[0], command, None, None, True, flags, environment, str(cwd),
                                     c.byref(startup), c.byref(info)):
            raise c.WinError(c.get_last_error())
        kernel.CloseHandle(info.thread)
        return TestProcess(argv, info, job)
    finally:
        kernel.DeleteProcThreadAttributeList(attributes)
        for handle in duplicated:
            kernel.CloseHandle(handle)


def desktop_name(desktop):
    if not desktop:
        raise c.WinError(c.get_last_error())
    value = c.create_unicode_buffer(256)
    size = w.DWORD()
    if not user.GetUserObjectInformationW(desktop, UOI_NAME, value, c.sizeof(value), c.byref(size)):
        raise c.WinError(c.get_last_error())
    return value.value


def thread_desktop_name():
    return desktop_name(user.GetThreadDesktop(kernel.GetCurrentThreadId()))


def input_desktop_name():
    desktop = user.OpenInputDesktop(0, False, DESKTOP_READOBJECTS)
    try:
        return desktop_name(desktop)
    finally:
        if desktop:
            user.CloseDesktop(desktop)


def process_has_window(desktop, process_id):
    found = False

    @window_callback
    def visit(hwnd, _):
        nonlocal found
        pid = w.DWORD()
        user.GetWindowThreadProcessId(hwnd, c.byref(pid))
        found = found or pid.value == process_id
        return True

    user.EnumDesktopWindows(desktop, visit, 0)
    return found


@contextmanager
def launch(argv, *, cwd, env, stdout, stderr=subprocess.STDOUT, commit_limit_bytes=None):
    if not argv or not os.path.isabs(argv[0]):
        raise ValueError("Protected launch requires an absolute executable path")
    if commit_limit_bytes is not None and commit_limit_bytes <= 0:
        raise ValueError("Private job commit limit must be positive")
    parent_desktop = thread_desktop_name()
    before = input_desktop_name()
    name = f"NX2NaviTest-{os.getpid()}-{uuid4().hex[:12]}"
    result = Queue(maxsize=1)

    def spawn():
        desktop = job = None
        try:
            desktop = user.CreateDesktopW(name, None, None, 0, DESKTOP_ACCESS, None)
            if not desktop:
                raise c.WinError(c.get_last_error())
            if desktop_name(desktop) != name or input_desktop_name() == name:
                raise RuntimeError("Protected desktop was not isolated before launch")
            job = kernel.CreateJobObjectW(None, None)
            if not job:
                raise c.WinError(c.get_last_error())
            limits = ExtendedJobLimits()
            limits.basic.flags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if commit_limit_bytes is not None:
                limits.basic.flags |= JOB_OBJECT_LIMIT_JOB_MEMORY
                limits.job_memory_limit = commit_limit_bytes
            if not kernel.SetInformationJobObject(job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION,
                                                  c.byref(limits), c.sizeof(limits)):
                raise c.WinError(c.get_last_error())
            child_env = dict(env, NX2NAVI_TEST_DESKTOP_NAME=name,
                             NX2NAVI_BACKGROUND_WINDOW="1", NX2NAVI_FULLSCREEN="0", NX2NAVI_INPUT="none")
            station = desktop_name(user.GetProcessWindowStation())
            process = create_process(argv, cwd, child_env, stdout, stderr, f"{station}\\{name}", job)
        except BaseException as error:
            if job:
                kernel.CloseHandle(job)
            result.put((desktop, None, error))
        else:
            result.put((desktop, process, None))

    worker = Thread(target=spawn, name="Isolated desktop launch")
    worker.start()
    desktop, process, error = result.get()
    worker.join()
    if error is not None:
        if desktop:
            user.CloseDesktop(desktop)
        raise error

    process.test_desktop = {"desktop": name, "input_before": before, "input_samples": [before],
                            "launcher_before": parent_desktop, "window_seen_on_test_desktop": False,
                            "isolated_desktop_became_input": False}
    stop = Event()

    def report():
        record = process.test_desktop
        while not stop.is_set() and process.poll() is None:
            try:
                active = input_desktop_name()
                if active not in record["input_samples"]:
                    record["input_samples"].append(active)
                if active == name:
                    record["isolated_desktop_became_input"] = True
                    process.terminate()
                    return
                if not record["window_seen_on_test_desktop"]:
                    record["window_seen_on_test_desktop"] = process_has_window(desktop, process.pid)
            except OSError as error:
                record["monitor_error"] = error.winerror
            stop.wait(0.05)

    monitor = Thread(target=report, name="Isolated desktop observation")
    monitor.start()
    try:
        yield process
    finally:
        stop.set()
        monitor.join()
        record = process.test_desktop
        try:
            record["job_processes_before_cleanup"] = process.drain()
            record["job_processes_after_cleanup"] = process.active_processes()
            record["job_peak_commit_bytes"] = process.peak_commit_bytes()
            record["input_after"] = input_desktop_name()
            record["launcher_after"] = thread_desktop_name()
        finally:
            record["job_handle_closed"] = bool(kernel.CloseHandle(process.job))
            record["process_handle_closed"] = bool(kernel.CloseHandle(process.handle))
            record["desktop_handle_closed"] = bool(user.CloseDesktop(desktop))
