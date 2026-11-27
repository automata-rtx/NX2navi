"""Prepare identical private area-tour hooks; compile only with explicit --build. Never launch."""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from build import ROOT, PROJECT, BASE, digest

HOOK_NAMES = ('debug_tools', 'flight', 'frame_rate', 'ov_input', 'vk_dlaa', 'vk_texture')
NAMES = HOOK_NAMES + ('perf',)
OLD = PROJECT / 'build/area-history-diagnostic-src'

def fix_response_publication(path):
    text=path.read_text()
    old='    if (n > 0 && (size_t)n < sizeof buf) plat_file_write_cached(ad.response, buf, (size_t)n);'
    new='''    // A Windows reader can briefly deny replacement of response.json. Publish
    // this completed command's immutable result with bounded retries; this is
    // outside scored route work and never repeats the command itself.
    int published = 0, attempts = 0;
    uint64_t publication_start = plat_now_ns();
    if (n > 0 && (size_t)n < sizeof buf) {
        do {
            attempts++;
            if (plat_file_write_cached(ad.response, buf, (size_t)n)) { published = 1; break; }
            if (plat_now_ns()-publication_start >= 50000000ull) break;
            plat_sleep_ms(1);
        } while (plat_now_ns()-publication_start < 50000000ull);
    }
    if (!published) rt_log("area-diag: RESPONSE PUBLICATION FAILED id %llu reason %s after %d attempts, %.2f ms",
        (unsigned long long)ad.id, reason, attempts, (plat_now_ns()-publication_start)/1e6);
    else if (attempts > 1) rt_log("area-diag: response publication recovered id %llu after %d attempts, %.2f ms",
        (unsigned long long)ad.id, attempts, (plat_now_ns()-publication_start)/1e6);'''
    assert text.count(old)==1, 'Review changed response publisher before patching'
    path.write_text(text.replace(old,new))

def fix_alignment(path):
    """Use the existing route acceptance envelope while settling, without camera writes."""
    text=path.read_text()
    old='    uint64_t stable_at;'
    assert text.count(old)==1
    text=text.replace(old,'    uint64_t stable_at, align_log_at;')
    old='        ad.stable_at = 0; ad.mode = AD_ALIGN; return;'
    assert text.count(old)==1
    text=text.replace(old,'        ad.stable_at = ad.align_log_at = 0; ad.deadline = now + 30000000000ull; ad.mode = AD_ALIGN; return;')
    old='''        // Corrections are ordinary stick input. Incorrect polarity/deadzone fails the
        // bounded alignment gate rather than enabling a special rendering camera.
        if (fabs(ye) > 0.004) *rx = ye > 0 ? -10000 : 10000;
        if (fabs(pe) > 0.004) *ry = pe > 0 ? 10000 : -10000;
        double ce = 0;
        for (int i = 0; i < 3; i++) ce += (s.camera[i]-ad.target_camera[i])*(s.camera[i]-ad.target_camera[i]);
        if (*rx || *ry || fabs(s.player[1]-ad.target[1]) > 0.15 || ce > 0.25*0.25) { ad.stable_at = 0; return; }
        if (!ad.stable_at) ad.stable_at = s.ns;
        if (s.ns - ad.stable_at >= 500000000ull) ad_reply(1, "alignment_verified");'''
    new='''        double ce = 0, dot = 0, aa = 0, bb = 0;
        for (int i = 0; i < 3; i++) {
            ce += (s.camera[i]-ad.target_camera[i])*(s.camera[i]-ad.target_camera[i]);
            dot += s.forward[i]*ad.target_forward[i];
            aa += s.forward[i]*s.forward[i]; bb += ad.target_forward[i]*ad.target_forward[i];
        }
        double angle = aa*bb > 0.01 ? acos(fmax(-1, fmin(1, dot/sqrt(aa*bb)))) : 3.141592653589793;
        if (s.ns >= ad.align_log_at) {
            rt_log("area-diag: align residual position %.4f m, camera %.4f m, direction %.4f deg, yaw %.4f, pitch %.4f deg, stable %.0f ms",
                hypot(dist, s.player[1]-ad.target[1]), sqrt(ce), angle*180/3.141592653589793,
                ye*180/3.141592653589793, pe*180/3.141592653589793,
                ad.stable_at ? (s.ns-ad.stable_at)/1e6 : 0);
            ad.align_log_at = s.ns + 1000000000ull;
        }
        // Stop correcting once the same full-vector direction and camera-position
        // gates used by the external route audit hold. The previous stricter axis
        // deadband could keep injecting coarse stick corrections within that envelope.
        // Keep the original half-second neutral dwell and all external acceptance checks.
        if (angle <= 0.5*3.141592653589793/180 && fabs(s.player[1]-ad.target[1]) <= 0.15 && ce <= 0.25*0.25) {
            if (!ad.stable_at) ad.stable_at = s.ns;
            if (s.ns - ad.stable_at >= 500000000ull) ad_reply(1, "alignment_verified");
            return;
        }
        ad.stable_at = 0;
        if (fabs(ye) > 0.004) *rx = ye > 0 ? -10000 : 10000;
        if (fabs(pe) > 0.004) *ry = pe > 0 ? 10000 : -10000;'''
    assert text.count(old)==1, 'Review changed alignment code before patching'
    path.write_text(text.replace(old,new))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('variant', choices=('baseline', 'candidate'))
    parser.add_argument('--build', action='store_true')
    args = parser.parse_args()
    repo = PROJECT / '.worktrees' / ('legacy-checkpoint' if args.variant == 'baseline' else 'resource-path')
    assert subprocess.check_output(['git', '-C', str(repo), 'rev-parse', 'HEAD'], text=True).strip() == BASE
    base = ROOT / args.variant
    out = base / 'area-history'
    source = base / 'area-history-source'
    out.mkdir(parents=True, exist_ok=True)
    copied = source / 'runtime'
    copied.mkdir(parents=True, exist_ok=True)
    originals = {name: digest(repo / 'runtime' / (name + '.c')) for name in NAMES}
    for name in NAMES:
        shutil.copyfile(repo / 'runtime' / (name + '.c'), copied / (name + '.c'))
    patch = out / 'overlay.patch'
    patch.write_bytes(subprocess.check_output(['git', '-C', str(OLD), 'diff', '--',
                                              *('runtime/' + name + '.c' for name in HOOK_NAMES)]))
    assert patch.stat().st_size > 0
    apply = ['git', 'apply', '--ignore-space-change', '--ignore-whitespace',
             '--directory=' + source.relative_to(PROJECT).as_posix(), str(patch)]
    subprocess.run(apply[:2] + ['--check'] + apply[2:], cwd=PROJECT, check=True)
    subprocess.run(apply, cwd=PROJECT, check=True)
    recorder_patch = PROJECT / 'build/kakariko-wip7/benchmark-instrumentation.patch'
    recorder = ['git', 'apply', '--ignore-space-change', '--ignore-whitespace',
                '--include=**/runtime/perf.c',
                '--directory=' + source.relative_to(PROJECT).as_posix(), str(recorder_patch)]
    subprocess.run(recorder[:2] + ['--check'] + recorder[2:], cwd=PROJECT, check=True)
    subprocess.run(recorder, cwd=PROJECT, check=True)
    assert 'NX2FRM01' in (copied / 'perf.c').read_text()
    for name in ('area_diagnostic.h', 'area_diagnostic.inc'):
        shutil.copyfile(OLD / 'runtime' / name, copied / name)
    fix_alignment(copied / 'area_diagnostic.inc')
    fix_response_publication(copied / 'area_diagnostic.inc')
    sys.path.insert(0, str(repo / 'tools'))
    from check_content import GENERATED_MARKER
    marker = GENERATED_MARKER.decode() if isinstance(GENERATED_MARKER, bytes) else GENERATED_MARKER
    for path in copied.iterdir():
        if path.is_file():
            path.write_bytes(('// ' + marker + '\n').encode() + path.read_bytes())
    preparation = dict(variant=args.variant, base=BASE, diagnostic_only=True, compiled=False,
                       original_sources=originals, overlay_patch_sha256=digest(patch), recorder_patch_sha256=digest(recorder_patch),
                       sources={p.name: digest(p) for p in copied.iterdir() if p.is_file()},
                       route_source=str(OLD / 'tools/area_history/correctness.py'),
                       reference=str(PROJECT / 'build/area-history-diagnostic-runs/correctness-01/reference.json'))
    (out / 'preparation.json').write_text(json.dumps(preparation, indent=2))
    print('PREPARED ONLY', source, flush=True)
    if not args.build:
        return
    manifest = json.loads((base / 'manifest.json').read_text())
    assert manifest['base'] == BASE and manifest['variant'] == args.variant
    for name, expected in manifest.get('input_hashes', manifest['source_hashes']).items():
        assert digest(repo / name) == expected, 'Rebuild normal executable after source changes: ' + name
    assert digest(Path(manifest['exe'])) == manifest['sha256'], 'Normal executable changed'
    import make_game as kit
    tc = Path('C:/msys64/ucrt64')
    if not (tc / 'bin/clang.exe').exists():
        tc = Path('C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64')
    cc, cxx, env, vma = kit.toolchain(tc)
    rt = repo / 'runtime'
    headers = PROJECT / 'build/save-thumbnail-test'
    game = Path('F:/Games/2X2Navi')
    includes = [copied, rt, headers, headers / 'ui', rt / 'third_party/imgui',
                game / 'build-cache/lift', game / 'build-cache/gen', vma]
    command = kit.runtime_cmd(cc, cxx, ['-I' + str(p) for p in includes], first=kit.vulkan_headers(cc, env))
    replacements = {}
    for name in NAMES:
        obj = out / ('rt_' + name + '.o')
        cmd = command(copied / (name + '.c'), obj)
        cmd[1:1] = ['-DAREA_HISTORY_DIAGNOSTIC=1']
        subprocess.run(cmd, env=env, check=True)
        replacements[obj.name] = obj
    assert all(digest(rt / (name + '.c')) == expected for name, expected in originals.items())
    paths = [Path(line.strip('"')) for line in (base / 'link.rsp').read_text().splitlines() if line]
    assert replacements.keys() <= {p.name for p in paths}
    paths = [replacements.get(p.name, p) for p in paths]
    assert all(p.is_file() for p in paths)
    rsp = out / 'link.rsp'
    rsp.write_text('\n'.join('"' + p.as_posix() + '"' for p in paths))
    exe = out / 'ocarina.exe'
    subprocess.run([cxx, '-Wl,--stack,16777216', '-o', exe, '@' + str(rsp),
                    '-L', tc / 'lib', *kit.LINK_LIBS], env=env, check=True)
    manifest.update(exe=str(exe), sha256=digest(exe), diagnostic_only=True,
                    overlay=preparation, normal_sha256=manifest['sha256'])
    (out / 'manifest.json').write_text(json.dumps(manifest, indent=2))
    print('BUILT AREA DIAGNOSTIC', exe, manifest['sha256'], flush=True)


if __name__ == '__main__':
    main()
