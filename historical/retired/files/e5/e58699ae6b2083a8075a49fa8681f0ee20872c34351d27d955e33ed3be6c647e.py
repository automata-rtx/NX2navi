"""Stage a fresh ignored normal build folder from a verified predecessor. No capture, build, or launch."""
import argparse
import ast
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


STORE = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")
VERIFIER = "verify_and_build.py"
UNCHANGED = (
    "archive_verified_checkpoint.py",
    "capture_live.py",
    "check_generated_inputs.py",
    "fg_companion.py",
    "run_correctness.py",
    "terminal_report.py",
    "verify_fragment_transform.py",
    "verify_mesh_transforms.py",
    "resource-path-game-stage.json",
)


def name(value):
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]{0,79}", value):
        raise argparse.ArgumentTypeError("use a single lowercase checkpoint directory name")
    return value


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def load_paired(local, private, filename):
    data = (local / filename).read_bytes()
    require(data == (private / filename).read_bytes(), f"Local and archived {filename} differ")
    return json.loads(data)


def predecessor(build, old, head):
    local = build / old
    private = STORE / old
    require(local.resolve(strict=True) == local and private.resolve(strict=True) == private,
            "Predecessor must be the exact local/private checkpoint directory")
    verified = load_paired(local, private, "verified-build.json")
    checkpoint = load_paired(local, private, "checkpoint-verification.json")
    executable = private / "candidate/ocarina.exe"
    archive = private / "source-checkpoint.zip"
    require(verified["variant"] == "candidate" and verified["diagnostic_overlay"] is False and
            Path(verified["artifact_root"]) == private and verified["base"] == checkpoint["head"] == head and
            verified["version"] == checkpoint["version"], "Predecessor is not a verified normal candidate on this base")
    require(Path(verified["exe"]) == Path(checkpoint["exe"]) == executable and
            Path(checkpoint["archive"]) == archive and executable.resolve(strict=True) == executable and
            archive.resolve(strict=True) == archive, "Predecessor hashes do not name the checkpoint files")
    expected = (checkpoint["exe_sha256"], checkpoint["archive_sha256"])
    require(expected[0] == verified["sha256"] and (digest(executable), digest(archive)) == expected,
            "Predecessor executable or archive changed")
    return local, expected


def assignment(tree, predicate):
    found = [node for node in tree.body if isinstance(node, ast.Assign) and
             len(node.targets) == 1 and predicate(node.targets[0])]
    require(len(found) == 1, "Build verifier template has changed. Review its assignments.")
    return found[0]


def updated_verifier(data, prior, hashes):
    source = data.decode("utf-8")
    tree = ast.parse(source)
    prior_path = assignment(tree, lambda target: isinstance(target, ast.Name) and target.id == "prior_checkpoint")
    expected = assignment(tree, lambda target: isinstance(target, ast.Name) and target.id == "expected_base")
    jobs = assignment(tree, lambda target: ast.unparse(target) == "sys.argv").value
    path = prior_path.value
    require(isinstance(path, ast.BinOp) and isinstance(path.op, ast.Div) and ast.unparse(path.left) == "out.parent" and
            isinstance(path.right, ast.Constant) and isinstance(path.right.value, str) and
            re.fullmatch(r"[a-z0-9][a-z0-9-]*/checkpoint-verification\.json", path.right.value),
            "Build verifier predecessor path no longer matches the normal template")
    old_hashes = ast.literal_eval(expected.value)
    require(isinstance(old_hashes, tuple) and len(old_hashes) == 2 and
            all(isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value) for value in old_hashes),
            "Build verifier predecessor checks no longer match the normal template")
    require(ast.literal_eval(jobs) == ["next-build.py", "candidate", "--jobs", "3"],
            "Build verifier must retain the candidate build and three-job cap")

    lines = source.splitlines(keepends=True)
    for node, replacement in sorted((
        (prior_path, f"prior_checkpoint = out.parent / '{prior}/checkpoint-verification.json'"),
        (expected, f"expected_base = ({hashes[0]!r},\n                 {hashes[1]!r})"),
    ), key=lambda entry: entry[0].lineno, reverse=True):
        eol = "\r\n" if lines[node.end_lineno - 1].endswith("\r\n") else "\n"
        lines[node.lineno - 1:node.end_lineno] = [replacement.replace("\n", eol) + eol]
    result = "".join(lines)
    compile(result, VERIFIER, "exec")
    return result.encode("utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("predecessor", type=name)
    parser.add_argument("next", type=name)
    parser.add_argument("--worktree", type=Path, default=Path.cwd())
    parser.add_argument("--temp-root", type=Path, help="Stage an inert test copy under an existing OS TEMP directory")
    parser.add_argument("--dry-run", action="store_true", help="Check inputs and print the intended folder without writing")
    args = parser.parse_args()

    try:
        repo = args.worktree.resolve(strict=True)
        build = repo / "build"
        require(build.resolve(strict=True) == build, "Worktree build directory resolves elsewhere")
        head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo, text=True).strip()
        local, hashes = predecessor(build, args.predecessor, head)
        if args.temp_root:
            target_root = args.temp_root.resolve(strict=True)
            require(target_root.is_relative_to(Path(tempfile.gettempdir()).resolve()) and
                    not target_root.is_relative_to(repo), "Test staging root must be under OS TEMP and outside the worktree")
        else:
            target_root = build
            ignored = subprocess.run(["git", "check-ignore", "-q", "--", f"build/{args.next}/"], cwd=repo)
            require(ignored.returncode == 0, "Output folder is not ignored by the worktree")
        dest = target_root / args.next
        require(not dest.exists() and not dest.is_symlink(), f"Output already exists: {dest}")
        artifact = STORE / args.next
        require(not artifact.exists() and not artifact.is_symlink(), f"Private artifact folder already exists: {artifact}")

        files = {filename: (local / filename).read_bytes() for filename in UNCHANGED}
        files[VERIFIER] = updated_verifier((local / VERIFIER).read_bytes(), args.predecessor, hashes)
        if not args.dry_run:
            dest.mkdir(exist_ok=False)
            for filename, content in files.items():
                with (dest / filename).open("xb") as stream:
                    stream.write(content)
        print(json.dumps({"status": "checked" if args.dry_run else "staged", "folder": str(dest),
                          "artifact": str(artifact), "predecessor_exe_sha256": hashes[0],
                          "predecessor_archive_sha256": hashes[1], "files": sorted(files),
                          "max_compile_jobs": 3, "compiled": False, "launched": False}, indent=2))
    except (OSError, ValueError, KeyError, TypeError, SyntaxError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
