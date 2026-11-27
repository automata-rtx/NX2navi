"""Apply an already reviewed private source delta without Git line-ending conversion."""

import os
from pathlib import Path
import subprocess


def apply_reviewed_patch(source: Path, patch: Path, expected_paths, *, strict_whitespace=False):
    source = source.resolve(strict=True)
    patch = patch.resolve(strict=True)
    environment = dict(os.environ, GIT_CEILING_DIRECTORIES=str(source.parent))
    command = ["git", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "apply", "--no-index"]
    if strict_whitespace:
        command.append("--whitespace=error")
    stats = subprocess.check_output([*command, "--numstat", str(patch)], cwd=source, env=environment, text=True)
    actual = {line.split("\t", 2)[2] for line in stats.splitlines()}
    assert actual == set(expected_paths), (actual, expected_paths)
    subprocess.run([*command, "--check", str(patch)], cwd=source, env=environment, check=True)
    subprocess.run([*command, str(patch)], cwd=source, env=environment, check=True)
