"""Prepare a protected stock, area or profiling runner for an isolated test desktop."""

import argparse
from pathlib import Path
import re


def replace(source, original, replacement):
    if source.count(original) != 1:
        raise ValueError(f"Expected one protected runner anchor: {original}")
    return source.replace(original, replacement, 1)


def prepare(source):
    if "from isolated_desktop import launch" in source:
        verify(source)
        return source
    source = replace(source, "import threading\n", "")
    source = replace(source, "from terminal_report_native_aa import graphics_terminal\n",
                     "from terminal_report_native_aa import graphics_terminal\n"
                     "sys.path.insert(0, str(REPO / 'tools/protected_harness'))\n"
                     "from isolated_desktop import launch\n"
                     "from protected_launch import CommitPressure, GAME_COMMIT_MIB, require_start_commit, wait_with_commit_guard\n\n"
                     "WALL_LIMIT = 275\n")
    start = source.index("def capture_present_after_shot(")
    end = source.index("def pair_captures(", start)
    source = source[:start] + source[end:]
    source = replace(source, '    log = root / "game.log"', '''    settings.update(BACKGROUND_WINDOW="1", FULLSCREEN="0", INPUT="none", ASSUME_FOCUS="1")
    log = root / "game.log"''')
    source = replace(source, 'FLIGHT_EVERY="60", FLIGHT_AT="",', 'FLIGHT_EVERY="40", FLIGHT_AT="",')
    source = replace(source, "    capture_cancel = threading.Event()\n    capture_events = []\n    capture_thread = None\n",
                     '''    commit = meta["commit_headroom"] = {"requested_mib": GAME_COMMIT_MIB}
    meta["capture_origin"] = "application Vulkan flight ring (periodic) and guest render outputs"
''')
    source = replace(source, '        seed, cache, expected = reusable_diagnostic_cache.prepare()\n',
                     '''        commit["before_stage_mib"] = require_start_commit(GAME_COMMIT_MIB)
        seed, cache, expected = reusable_diagnostic_cache.prepare()
''')
    start = source.index('        with log.open("wb") as output:')
    end = source.index('        meta["paired_capture_ids"] =', start)
    source = source[:start] + '''        commit["before_launch_mib"] = require_start_commit(GAME_COMMIT_MIB)
        with log.open("wb") as output, launch(argv, cwd=STAGE, env=env, stdout=output,
                                              stderr=subprocess.STDOUT) as process:
            gate.pid = process.pid
            meta["test_desktop"] = process.test_desktop
            try:
                meta["exit_code"] = wait_with_commit_guard(process, WALL_LIMIT, commit)
            except subprocess.TimeoutExpired:
                process.terminate()
                process.wait(timeout=20)
                meta["exit_code"], meta["wall_limit"] = 124, WALL_LIMIT
''' + source[end:]
    source = replace(source, '''    finally:
        capture_cancel.set()
        if capture_thread is not None and capture_thread.is_alive():
            capture_thread.join(timeout=1)
''', '''    except CommitPressure as error:
        meta["commit_refusal"] = error.receipt
        meta["game_outcome"] = str(error)
        meta["exit_code"] = 75
        print(str(error), flush=True)
        raise SystemExit(75) from error
    finally:
''')
    verify(source)
    return source


def verify(source):
    compile(source, "protected run_native_game_aa.py", "exec")
    forbidden = re.compile(r"keybd_event|SendInput|SetForegroundWindow|GetForegroundWindow|subprocess\.Popen")
    if forbidden.search(source) or source.count("with log.open(\"wb\") as output, launch(") != 1:
        raise ValueError("Protected runner must route the only game launch through the isolated desktop")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("runner", type=Path)
    cli.add_argument("output", type=Path)
    args = cli.parse_args()
    changed = prepare(args.runner.read_text(encoding="utf8"))
    args.output.write_text(changed, encoding="utf8")
