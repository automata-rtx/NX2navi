import argparse, difflib, hashlib, json, os, pathlib, re, shutil, subprocess, zipfile
parser = argparse.ArgumentParser()
parser.add_argument("mode", choices=("regional", "sample"))
args = parser.parse_args()
root = pathlib.Path(__file__).resolve().parents[2]
disc = pathlib.Path("D:/NX2NaviPrivateDiagnostics")
name = "diagnostic-next7-current-alias-" + args.mode
dest = root / "build" / name
dest.mkdir(exist_ok=True)
frozen = disc / "resource-path-checkpoints/next-joint-alias-ledger"
fate = root / "build/private-mfb-disjoint/alias-fate/reviewed.patch"
owner = disc / "resource-path-image-lifetime" / ("current-alias-" + args.mode)
fate_hash = "be220497ee37ba6fe197cbac8014d232c8950c97194c83d34653d8d3ac32cd69"
base_exe = "cea1a8ca54d882705d52f1143bdfc8d872c883f7b4ec9fe941c4041e142b902f"
base_zip = "5caf330eee98a9681e66569817546882ff188c820c189239227ced8a54401b5f"
owner_hash = {"regional":"2d9ad8cc7727d56307d496d5bbc2088ea7328b6755d4925bf1c953cda53e9282", "sample":"893da49974f7a43bd2f1f1001d97bbeae8b1657e190befe9147e387fd2892dea"}[args.mode]
digest = lambda raw: hashlib.sha256(raw).hexdigest()
owner_pair = json.loads((owner / "hashes.json").read_text())
patches = [(fate, fate_hash), (owner / "paired-review.patch", owner_hash)]
raw_before, files, overlays, reviews = {}, {}, {}, []
norm = lambda data: data.replace(b"\r\n", b"\n")
for i, (patch, sha) in enumerate(patches):
    p = patch.read_bytes()
    assert digest(p) == sha, patch
    path = dest / ("reviewed-%d.patch" % i)
    path.write_bytes(p)
    touched = sorted(set(re.findall(r"^\+\+\+ b/(runtime/[^\r\n]+)", p.decode(), re.M)))
    overlay = dest / "archive-overlay"
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(dest))
    for n in touched:
        target = overlay / n
        now = (frozen / "worktree-frozen" / n).read_bytes()
        assert n not in raw_before, n
        raw_before[n] = now
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(norm(now))
        if i:
            vendor_base = (owner / "base" / n).read_bytes()
            assert digest(vendor_base) == owner_pair[n][0], n
    for opt in (["--check"], []):
        subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--no-index", *opt, str(path)], cwd=overlay, env=env, check=True)
    rows = {}
    for n in touched:
        target = overlay / n
        now = raw_before[n]
        after = target.read_bytes()
        if i:
            vendor_base = norm((owner / "base" / n).read_bytes())
            vendor_edit = (owner / "edit" / n).read_bytes()
            assert digest(vendor_edit) == owner_pair[n][1], n
            if norm(now) == vendor_base:
                assert after == norm(vendor_edit), n
            else:
                before_path = dest / "merge-input-frozen"
                donor_path = dest / "merge-input-review-before"
                after_path = dest / "merge-input-review-after"
                before_path.write_bytes(norm(now))
                donor_path.write_bytes(vendor_base)
                after_path.write_bytes(norm(vendor_edit))
                independently = subprocess.check_output(["git", "merge-file", "-p", str(before_path), str(donor_path), str(after_path)])
                assert norm(independently) == after, n
        if b"\r\n" in now:
            assert b"\n" not in now.replace(b"\r\n", b""), n
            after = after.replace(b"\n", b"\r\n")
        target.write_bytes(after)
        overlays[n] = after
        files[n] = {"original":digest(now), "result":digest(after), "payload":str(target)}
        rows[n] = files[n] | ({"review_before":owner_pair[n][0], "review_after":owner_pair[n][1]} if i else {})
    reviews.append({"patch":str(path), "sha":sha,"files":rows})
raw_patch = "".join(line for n in sorted(files) for line in difflib.unified_diff(
    raw_before[n].decode().splitlines(keepends=True), overlays[n].decode().splitlines(keepends=True), "a/"+n, "b/"+n
)).encode()
(dest / "reviewed.patch").write_bytes(raw_patch)
forensics = frozen / "source-checkpoint.zip"
assert digest(forensics.read_bytes()) == base_zip
with zipfile.ZipFile(forensics) as z:
    accepted = json.loads(z.read("inputs-before.json"))
    assert all(accepted["worktree_paths"][n] == digest(p) for n,p in raw_before.items())
old = root / "build/diagnostic-next7-current-alias-fate"
for fname in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json"):
    shutil.copy2(old / fname, dest / fname)
run = (old / "run_probe.py").read_text()
run = run.replace('parser.add_argument("--current-image-alias", action="store_true")','parser.add_argument("--current-image-alias", type=int, choices=(1,2,3,4,5), default=0)')
run = run.replace('("current-image-alias", options.current_image_alias,','("current-image-alias-" + str(options.current_image_alias), options.current_image_alias,')
run = run.replace('settings[knob] = "1"', 'settings[knob] = str(options.current_image_alias) if knob == "PROBE_CURRENT_IMAGE_ALIAS" else "1"')
if args.mode == "sample":
    run = run.replace('"probe-vkexec: current image alias passed"),', '"probe-vkexec: current image alias sample passed"),')
(dest / "run_probe.py").write_text(run)
recompile = sorted(n for n in files if n.endswith(".c"))
j = {"label": "Verify original producer ownership and current alias " + args.mode,
     "chain": [{"directory":"next-joint-alias-ledger","exe_sha256":base_exe,"archive_sha256":base_zip}],
     "files":files,"recompile":recompile,"patch":"reviewed.patch","patch_sha256":digest(raw_patch),
     "private_artifacts":True}
(dest / "diagnostic.json").write_text(json.dumps(j, indent=2)+"\n")
(dest / "reviewed-input-provenance.json").write_text(json.dumps(reviews, indent=2)+"\n")
print(dest, j["patch_sha256"], len(files), recompile)

