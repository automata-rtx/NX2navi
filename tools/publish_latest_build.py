"""Publish one completed normal renderer to the player's existing desktop."""

import argparse
import hashlib
import json
import msvcrt
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import tempfile
import uuid


WORKTREE = Path(__file__).resolve().parents[1]
ROOT = WORKTREE.parents[1] / 'build/latest-player'
NORMAL_OUTPUTS = WORKTREE / 'build'
MANUAL = Path(r'D:\NX2NaviPrivateDiagnostics\playable-next-compatibility-7b916239')
SHADERS = Path(r'D:\NX2NaviPrivateDiagnostics\latest-player-shader-cache')
PROFILE = ROOT / 'profile'
STATE = ROOT / 'latest.json'
FREEZE = ROOT / 'frozen.json'
SHORTCUT = '2NX2Navi Latest Build.lnk'
OLD_SHORTCUT = re.compile(r'\.latest-build-[0-9a-f]{32}(?:\.lnk)+', re.IGNORECASE)
SUPPORT = (
    'sdl3.dll', 'libgcc_s_seh-1.dll', 'libstdc++-6.dll', 'libwinpthread-1.dll', 'libvpx-1.dll',
    'libopus-0.dll', 'libzstd.dll', 'libiconv-2.dll', 'nx2navi_xlate.exe', 'nx2navi_xlate.id',
    'romfs-index.bin', 'romfs-check.json',
)
CACHE_INPUTS = ('pipeline-cache-play.bin', 'pipeline-keys.bin', 'seed-pipeline-keys.bin',
                'velocity-pipeline-keys.bin', 'compute-used.bin', 'shader-answers.bin', 'shader-prepared.bin')
GAME_ASSETS = ('exefs/main', 'exefs/rtld', 'exefs/main.npdm', 'romfs/romfs.bin', 'shader-cache/shader-cache.pack')
SLOTS = {'field': 'slot_02', 'kokiri': 'slot_01'}


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def copy_once(source, destination):
    if not destination.exists():
        temp = destination.with_name(f'.{destination.name}.{uuid.uuid4().hex}.tmp')
        shutil.copyfile(source, temp)
        os.replace(temp, destination)
    check(destination.is_file() and destination.stat().st_size > 0, f'Unavailable file {destination}')


def powershell(command, **values):
    environment = dict(os.environ, **{f'LATEST_{key.upper()}': str(value) for key, value in values.items()})
    return subprocess.run(['powershell.exe', '-NoProfile', '-NonInteractive', '-Command',
                           "$ErrorActionPreference='Stop'; " + command],
                          env=environment, check=True, text=True, encoding='utf-8', capture_output=True,
                          creationflags=subprocess.CREATE_NO_WINDOW).stdout.strip()


def executable_imports(binary):
    with binary.open('rb') as stream:
        dos = stream.read(64)
        check(dos[:2] == b'MZ', f'Missing Windows executable header {binary}')
        stream.seek(struct.unpack_from('<I', dos, 60)[0])
        pe = stream.read(24)
        check(pe[:4] == b'PE\0\0', f'Missing PE header {binary}')
        machine, section_count = struct.unpack_from('<HH', pe, 4)
        optional = stream.read(struct.unpack_from('<H', pe, 20)[0])
        check(machine == 0x8664 and optional[:2] == b'\x0b\x02', f'Expected a Windows x64 build {binary}')
        directory = struct.unpack_from('<I', optional, 120)[0]
        sections = [struct.unpack_from('<4I', stream.read(40), 8) for _ in range(section_count)]

        def file_offset(rva):
            for _, start, size, location in sections:
                if start <= rva < start + size:
                    return location + rva - start
            raise RuntimeError(f'Invalid PE import RVA in {binary}')

        first = file_offset(directory)
        result = []
        for index in range(128):
            stream.seek(first + 20 * index)
            name = struct.unpack_from('<I', stream.read(20), 12)[0]
            if not name:
                return sorted(result, key=str.casefold)
            stream.seek(file_offset(name))
            result.append(stream.read(256).split(b'\0', 1)[0].decode('ascii'))
        raise RuntimeError(f'Unterminated PE import directory in {binary}')


def inspect_dependencies(binary):
    system = Path(os.environ['WINDIR']) / 'System32'
    shipped = []
    for library in executable_imports(binary):
        if (binary.parent / library).is_file():
            shipped.append(library)
        elif not (library.lower().startswith(('api-ms-win-', 'ext-ms-')) or (system / library).is_file()):
            raise RuntimeError(f'Windows loader dependency is missing: {library}')
    check(any(name.casefold() == 'sdl3.dll' for name in shipped), 'The game has no local SDL loader dependency')
    for name in (*SUPPORT, *GAME_ASSETS, 'nx2navi.ini'):
        asset = binary.parent / name
        check(asset.is_file() and asset.stat().st_size > 0, f'Missing required launch file {name}')
    return shipped


def normal_build(directory):
    stage = directory.resolve(strict=True)
    label = stage.name
    check(stage.parent == NORMAL_OUTPUTS.resolve() and label.startswith('resource-core-hybrid-') and
          not any(word in label for word in ('diagnostic', 'private', 'fixture', 'probe', 'focused', 'warp', 'syntax', 'area-return')),
          f'Expected a normal game build directory, got {stage}')
    link = stage / 'verified-build.json'
    receipt = json.loads(link.read_bytes())
    manifest_path = stage / 'input-manifest.json'
    manifest = json.loads(manifest_path.read_bytes())
    check(not (manifest.get('diagnostic') or receipt.get('diagnostic')), f'Expected a normal game build directory, got {stage}')
    binary = stage / 'ocarina.exe'
    archive = stage / 'source-overlay.zip'
    digest = receipt['exe_sha256']
    check(receipt['variant'] == manifest['variant'] == label and Path(receipt['exe']).resolve() == binary
          and digest == receipt['sha256'] == manifest['sha256'] == sha(binary)
          and receipt['input_manifest_sha256'] == sha(manifest_path)
          and receipt['archive_sha256'] == sha(archive)
          and manifest['link_response_sha256'] == sha(stage / 'link.rsp'), f'Incomplete or mismatched link receipt for {stage}')
    return stage, binary, digest, link.stat().st_mtime_ns


def short_checks(path_root, digest, source_digest=None, compile_receipt=None):
    passed = {}
    for path in sorted(path_root.glob('*/basics.json')):
        try:
            result = json.loads(path.read_bytes())
        except (OSError, json.JSONDecodeError):
            continue
        save = result.get('save')
        if source_digest and (result.get('source_candidate_sha256') != source_digest or
                              result.get('ordinary_build_receipt_sha256') != compile_receipt):
            continue
        if (save in SLOTS and result.get('executable_sha256') == digest and result.get('passed') is True and
                result.get('exit_code') == 0 and result.get('world_loaded') is True and
                result.get('protected_state_unchanged') is True):
            passed[save] = sha(path)
    return passed if passed.keys() == SLOTS.keys() else {}


def source_build(stage, source_digest, directory):
    output = directory.resolve(strict=True)
    check(output.name == f'resource-core-normal-{source_digest[:8]}', 'Unexpected ordinary rebuild directory')
    cache = output / 'build-cache'
    compile_receipt = cache / 'normal-build.json'
    proof = json.loads(compile_receipt.read_bytes())
    final = json.loads((cache / 'normal-final-verification.json').read_bytes())
    closure = json.loads((cache / 'normal-object-closure.json').read_bytes())
    manifest_path = WORKTREE / 'resource-path-source/source-kit.json'
    manifest = json.loads(manifest_path.read_bytes())
    staged = NORMAL_OUTPUTS / 'resource-core-build-audit' / f'kit-{source_digest[:8]}-cached-lift/build/source-kit.json'
    staged_manifest = json.loads(staged.read_bytes())
    # The portable export divides the same reviewed patch into parts. The private compiled kit keeps
    # the unsplit patch and has its own receipt.
    manifest.pop('patch_parts', None)
    check(manifest == staged_manifest, 'Ordinary rebuild and durable source kit have different source inputs')
    binary = output / 'ocarina.exe'
    digest = sha(binary)
    compiled = sha(compile_receipt)
    check(manifest['artifact'] == source_digest == proof['source_artifact'] == final['source_artifact'] and
          sha(staged) == proof['source_receipt'] and digest == proof['sha256'] == final['ordinary_executable_sha256'] and
          Path(final['ordinary_executable']).resolve(strict=True) == binary and final['passed'] is True and
          proof['log_sha256'] == sha(cache / 'normal-build.log'), 'Ordinary rebuild or source provenance changed')
    basics = short_checks(stage / 'gameplay/source-built' / digest[:16], digest, source_digest, compiled)
    check(basics and basics == final['accepted_saves'] == closure['accepted_saves'],
          'Ordinary rebuild requires both exact accepted save receipts')
    check(closure['executable_sha256'] == digest and closure['source_artifact'] == source_digest and
          closure['compile_receipt_sha256'] == compiled and closure['link_response_sha256'] == sha(cache / 'link.rsp') and
          len(closure['objects']) == proof['linked_objects'], 'Ordinary rebuild link closure changed')
    return output, binary, digest, compile_receipt.stat().st_mtime_ns, basics, {
        'source_candidate_sha256': source_digest, 'source_candidate_build': str(stage),
        'source_manifest_sha256': sha(manifest_path), 'staged_source_receipt_sha256': proof['source_receipt'],
        'normal_build_receipt_sha256': compiled,
    }


def account(profile):
    uid = (profile / 'account.uid').read_bytes()
    check(len(uid) == 16, f'Invalid profile identity in {profile}')
    number = int.from_bytes(uid, 'little')
    return profile / 'save' / f'{number:032x}'


def player_profile():
    seeded = False
    if not PROFILE.exists():
        field = MANUAL / 'profile-field'
        kokiri = MANUAL / 'profile-kokiri'
        check((field / 'account.uid').read_bytes() == (kokiri / 'account.uid').read_bytes(),
              'The two source saves must belong to the same account')
        work = ROOT / f'.profile-{uuid.uuid4().hex}'
        work.mkdir()
        check(work.resolve().is_relative_to(ROOT), 'Profile staging outside player layout')
        copy_once(field / 'account.uid', work / 'account.uid')
        target = account(work)
        target.mkdir(parents=True)
        for filename in ('account.sav', 'option.sav'):
            copy_once(account(field) / filename, target / filename)
        for scene, original in (('field', field), ('kokiri', kokiri)):
            slot = target / SLOTS[scene]
            slot.mkdir()
            for filename in ('caption.sav', 'progress.sav'):
                source = account(original) / 'slot_02' / filename
                copy_once(source, slot / filename)
                check(sha(source) == sha(slot / filename), f'{scene} save copy changed while publishing')
        os.replace(work, PROFILE)
        seeded = True
    current = account(PROFILE)
    slots = {scene: slot for scene, slot in SLOTS.items() if all(
        (current / slot / name).is_file() for name in ('caption.sav', 'progress.sav'))}
    check(not seeded or len(slots) == len(SLOTS), 'The seeded player profile is incomplete')
    return slots


def initial_ini(cache):
    return (MANUAL / 'nx2navi.ini').read_text(encoding='utf-8') + (
        '\n[display]\ndlaa = 0\nframegen = off\nfsr4 = 0\nfsr4_fg = 0\naa = game\n'
        'render_scale = game\nscene_share = 0\nupscaler = bilinear\ngame_aspect = window\n'
        'game_res = 1440\nwindow_size = 3440x1440\nfullscreen = 1\nfps_limit = 60\nperf_overlay = off\n'
        'contact_shadows = 0\nshadow_scale = 1\nshadow_res = game\nshadow_range = 100\npcss = 0\n'
        'foliage_shadow_cull = 255\nfoliage_shadow_vrs = 255\n'
        '\n[performance]\npipe_prebuild = 0\nreplay_async = 0\nreplay_pipe = 0\nreplay_workers = 3\n'
        f'vk_present = immediate\npipeline_cache = {cache / "pipeline-cache.bin"}\n'
    )


def prepare_launch(binary, digest, previous):
    version = ROOT / 'versions' / digest[:16]
    assets = ROOT / 'support'
    cache = ROOT / 'pipeline-cache'
    for directory in (version, assets, cache, SHADERS):
        directory.mkdir(parents=True, exist_ok=True)
    for name in SUPPORT:
        shared = assets / name
        destination = version / name
        copy_once(MANUAL / name, shared)
        if not destination.exists():
            os.link(shared, destination)
        check(destination.samefile(shared), f'Wrong runtime dependency {destination}')
    pack = SHADERS / 'shader-cache.pack'
    pack_source = MANUAL / 'shader-cache/shader-cache.pack'
    if not pack.exists():
        os.link(pack_source, pack)
    check(pack.is_file() and pack.stat().st_size > 0, 'Missing player shader pack')
    for name in CACHE_INPUTS:
        copy_once(MANUAL / name, cache / name)
    links = {link.name: link.resolve(strict=True) for link in MANUAL.iterdir()
             if link.name in ('exefs', 'romfs', 'mods') or link.name.startswith('romfs-patches-')}
    links['shader-cache'] = SHADERS
    missing = {str(version / name): str(target) for name, target in links.items() if not (version / name).exists()}
    if missing:
        powershell("$links=ConvertFrom-Json $env:LATEST_LINKS; foreach($link in $links.psobject.Properties) "
                   "{ New-Item -ItemType Junction -Path $link.Name -Target $link.Value | Out-Null }",
                   links=json.dumps(missing))
    for name, target in links.items():
        check((version / name).resolve(strict=True) == target.resolve(strict=True), f'Wrong shared asset path {name}')
    ini = version / 'nx2navi.ini'
    if not ini.exists():
        earlier_ini = Path(previous['working_directory']) / 'nx2navi.ini' if previous else None
        if earlier_ini and earlier_ini.is_file() and earlier_ini.resolve().is_relative_to(ROOT / 'versions'):
            copy_once(earlier_ini, ini)
        else:
            ini.write_text(initial_ini(cache), encoding='utf-8')
    target = version / 'ocarina.exe'
    if not target.exists():
        if binary.stat().st_dev == version.stat().st_dev:
            os.link(binary, target)
        else:
            copy_once(binary, target)
    check(target.samefile(binary) or sha(target) == digest, f'Mismatched player executable {target}')
    (version / '.latest-player-version').write_text(digest + '\n', encoding='ascii')
    return target


def read_shortcut(link):
    check(link.is_file(), f'Shortcut file is unavailable {link}')
    return json.loads(powershell("$w=New-Object -ComObject WScript.Shell; $s=$w.CreateShortcut($env:LATEST_SHORTCUT); "
                                 "[Console]::OutputEncoding=[Text.Encoding]::UTF8; "
                                 "[ordered]@{target=$s.TargetPath; directory=$s.WorkingDirectory; args=$s.Arguments; "
                                 "icon=$s.IconLocation; style=$s.WindowStyle; description=$s.Description} | ConvertTo-Json -Compress",
                                 shortcut=link))


def desktop_paths():
    paths = json.loads(powershell("[Console]::OutputEncoding=[Text.Encoding]::UTF8; "
        "@([Environment]::GetFolderPath('DesktopDirectory'), "
        "[Environment]::GetFolderPath('CommonDesktopDirectory')) | ConvertTo-Json -Compress"))
    check(len(paths) == 2 and paths[0] and Path(paths[0]).is_absolute(), 'The desktop path is unavailable')
    return tuple(dict.fromkeys(Path(p).resolve(strict=True) for p in paths if p))


def shortcut_names(directory):
    stem = Path(SHORTCUT).stem.casefold()
    names = []
    for path in directory.iterdir():
        name = path.name.casefold().rstrip(' .')
        while name.endswith('.lnk'):
            name = name[:-4].rstrip(' .')
        if name in (stem, stem + '.url'):
            names.append(path.name)
    return sorted(names)


def shortcut_inventory(desktops, published):
    entries = {str(directory): shortcut_names(directory) for directory in desktops}
    expected = {str(directory): [SHORTCUT] if published and i == 0 else [] for i, directory in enumerate(desktops)}
    check(entries == expected, f'Unexpected Latest Build shortcut basename, case or extension: {entries}')
    temporary = [str(path) for directory in desktops for path in directory.iterdir()
                 if path.name.casefold().startswith('.latest-build')]
    return {'matching_shortcuts': entries, 'desktop_staging_entries': temporary}


def shortcut_staging(desktops):
    desktop = desktops[0]
    volume = desktop.stat().st_dev
    local = Path(os.environ['LOCALAPPDATA'])
    for directory in (local / '2NX2Navi/shortcut-staging', desktop.parent / '.nx2navi-shortcut-staging'):
        resolved = directory.resolve()
        if any(resolved.is_relative_to(path) for path in desktops):
            continue
        ancestor = next(parent for parent in (resolved, *resolved.parents) if parent.exists())
        if ancestor.stat().st_dev != volume:
            continue
        resolved.mkdir(parents=True, exist_ok=True)
        resolved = resolved.resolve(strict=True)
        if resolved.stat().st_dev == volume and not any(resolved.is_relative_to(path) for path in desktops):
            return resolved
    raise RuntimeError(f'No shortcut staging directory outside the Desktop on its volume {desktop}')


def clean_old_shortcuts(desktops):
    removed, unverified, failures = [], [], []
    for directory in desktops:
        for path in directory.iterdir():
            if not path.name.casefold().startswith('.latest-build'):
                continue
            try:
                if not OLD_SHORTCUT.fullmatch(path.name) or path.is_symlink() or not path.is_file():
                    unverified.append(str(path))
                    continue
                info = read_shortcut(path)
                target = Path(info['target'])
                version = target.parent
                owned = (target.name.casefold() == 'ocarina.exe' and version.parent == ROOT / 'versions' and
                    re.fullmatch('[0-9a-f]{16}', version.name) and Path(info['directory']) == version and
                    info['args'] == f'--profile "{PROFILE}"' and info['style'] == 1 and
                    info['description'].startswith(f'2NX2Navi normal build {version.name[:8]} ('))
                if not owned:
                    unverified.append(str(path))
                    continue
                path.unlink()
                removed.append(str(path))
            except (OSError, RuntimeError, subprocess.CalledProcessError, ValueError) as failure:
                failures.append({'path': str(path), 'error': str(failure)})
    remaining = [str(path) for directory in desktops for path in directory.iterdir()
                 if path.name.casefold().startswith('.latest-build')]
    return {'removed': removed, 'unverified': unverified, 'failures': failures, 'remaining': remaining}


def publish_shortcut(binary, description):
    desktops = desktop_paths()
    link = desktops[0] / SHORTCUT
    shortcut_inventory(desktops, link.is_file())
    args = f'--profile "{PROFILE}"'
    check(len(str(binary)) < 260 and '"' not in str(PROFILE), 'The Windows shortcut path is invalid')
    if link.is_file():
        existing = read_shortcut(link)
        if (Path(existing['target']) == binary and Path(existing['directory']) == binary.parent and
                existing['args'] == args and existing['style'] == 1 and existing['description'] == description and
                existing['icon'] == str(binary) + ',0'):
            return link, existing
    staging = shortcut_staging(desktops)
    with tempfile.TemporaryDirectory(prefix='publish-', dir=staging) as scratch:
        scratch = Path(scratch)
        temporary = scratch / SHORTCUT
        powershell("$w=New-Object -ComObject WScript.Shell; $s=$w.CreateShortcut($env:LATEST_SHORTCUT); "
                   "$s.TargetPath=$env:LATEST_EXE; $s.WorkingDirectory=$env:LATEST_DIR; $s.Arguments=$env:LATEST_ARGS; "
                   "$s.IconLocation=$env:LATEST_EXE+',0'; $s.WindowStyle=1; $s.Description=$env:LATEST_DESCRIPTION; $s.Save()",
                   shortcut=temporary, exe=binary, dir=binary.parent, args=args, description=description)
        check([path.name for path in scratch.iterdir()] == [SHORTCUT],
              'WScript.Shell wrote an unexpected shortcut basename, case or extension')
        prepared = read_shortcut(temporary)
        check(Path(prepared['target']) == binary and Path(prepared['directory']) == binary.parent and
              prepared['args'] == args and prepared['style'] == 1, 'Shortcut failed WScript.Shell readback')
        os.replace(temporary, link)
        observed = read_shortcut(link)
        check(observed == prepared, 'Published shortcut changed after replacement')
    shortcut_inventory(desktops, True)
    return link, prepared


def retire_old_versions(current, predecessor):
    if FREEZE.is_file():
        return []
    versions = ROOT / 'versions'
    raw = powershell("[Console]::OutputEncoding=[Text.Encoding]::UTF8; "
                     "$paths=@(Get-Process -Name ocarina -ErrorAction SilentlyContinue | "
                     "ForEach-Object { if($_.Path) { $_.Path } else { '!unknown' } }); "
                     "ConvertTo-Json -Compress -InputObject @($paths)")
    running = json.loads(raw)
    if '!unknown' in running:
        return []
    keep = {current.parent}
    if predecessor:
        keep.add(Path(predecessor))
    keep.update(Path(image).parent for image in running)
    retired = []
    for version in versions.iterdir():
        marker = version / '.latest-player-version'
        if version in keep or version.is_junction() or not marker.is_file():
            continue
        digest = marker.read_text(encoding='ascii').strip()
        check(version.resolve().parent == versions.resolve() and version.name == digest[:16] and len(digest) == 64,
              f'Refusing retirement outside the endorsed per-build layout {version}')
        # rmtree removes Windows junction entries without traversing their external targets.
        try:
            shutil.rmtree(version)
        except PermissionError:
            continue
        retired.append(version.name)
    return retired


def verify_published(previous):
    check(previous is not None, 'No normal game build has been published yet')
    target = Path(previous['target'])
    link = Path(previous['shortcut'])
    desktops = desktop_paths()
    check(link == desktops[0] / SHORTCUT, 'The recorded shortcut is outside the current Desktop')
    observed = read_shortcut(link)
    check(Path(observed['target']) == target and observed == previous['wscript'] and
          sha(target) == previous['exe_sha256'], 'The active desktop shortcut failed verification')
    check(Path(previous['profile']) == PROFILE and PROFILE.is_dir(), 'The persistent player profile is missing')
    inventory = shortcut_inventory(desktops, True)
    check(not inventory['desktop_staging_entries'], 'The Desktop still contains shortcut staging names')
    return target, link, inventory


def freeze_current(previous, expected, pinned):
    check(previous and previous['exe_sha256'] == expected, 'The active build differs from the requested freeze')
    target, link, _ = verify_published(previous)
    record = {'exe_sha256': expected, 'target': str(target), 'shortcut': str(link), 'shortcut_sha256': sha(link)}
    if pinned is None:
        temporary = FREEZE.with_name(f'.frozen-{uuid.uuid4().hex}.json')
        temporary.write_text(json.dumps(record, indent=2) + '\n', encoding='utf-8')
        os.replace(temporary, FREEZE)
    else:
        check(record == pinned, 'The active shortcut differs from its existing freeze')
    print(json.dumps({'publication_frozen': True, **record}, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--build', type=Path)
    mode.add_argument('--formal-resource-lookup', action='store_true',
                      help='publish the exact completed WIP27 formal and normal-player evidence')
    mode.add_argument('--verify-only', action='store_true')
    mode.add_argument('--clean-shortcut-staging', action='store_true')
    mode.add_argument('--freeze-current', metavar='SHA256', help='pin the currently verified desktop build')
    parser.add_argument('--source-built', type=Path, help='verified ordinary rebuild of the --build source')
    parser.add_argument('--status', choices=('unconfirmed', 'verified', 'playtest-failed'))
    parser.add_argument('--advance-frozen', metavar='SHA256', help='pin this exact build; requires two save checks or --status unconfirmed')
    options = parser.parse_args()
    if options.advance_frozen and (not (options.build or options.formal_resource_lookup) or options.source_built or
                                   options.status not in (None, 'unconfirmed') or
                                   not re.fullmatch(r'[0-9a-f]{64}', options.advance_frozen)):
        parser.error('--advance-frozen requires a build input and the exact executable SHA-256')
    if options.formal_resource_lookup and (not options.advance_frozen or options.status is not None):
        parser.error('--formal-resource-lookup requires --advance-frozen with the exact executable SHA-256 and verified evidence')
    if options.source_built and not options.build:
        parser.error('--source-built requires --build')
    if options.freeze_current and not re.fullmatch(r'[0-9a-f]{64}', options.freeze_current):
        parser.error('--freeze-current requires the full lowercase executable SHA-256')
    ROOT.mkdir(parents=True, exist_ok=True)
    with (ROOT / '.publish.lock').open('a+b') as lock:
        lock.seek(0)
        msvcrt.locking(lock.fileno(), msvcrt.LK_LOCK, 1)
        previous = json.loads(STATE.read_bytes()) if STATE.exists() else None
        pinned = json.loads(FREEZE.read_bytes()) if FREEZE.is_file() else None
        if options.freeze_current:
            freeze_current(previous, options.freeze_current, pinned)
            return
        if options.advance_frozen:
            check(pinned and previous and pinned['exe_sha256'] == previous['exe_sha256'], 'Expected a matching desktop pin')
            verify_published(previous)
        if pinned is not None and options.build and not options.advance_frozen:
            print(json.dumps({'publication_frozen': True, 'skipped_build': str(options.build), **pinned}, indent=2))
            return
        if options.clean_shortcut_staging:
            cleanup = clean_old_shortcuts(desktop_paths())
            print(json.dumps(cleanup, indent=2))
            check(not cleanup['failures'] and not cleanup['remaining'], 'Some Desktop staging names need review')
            return
        if options.verify_only:
            target, link, inventory = verify_published(previous)
            if pinned is not None:
                check(pinned == {'exe_sha256': previous['exe_sha256'], 'target': str(target),
                                 'shortcut': str(link), 'shortcut_sha256': sha(link)}, 'The desktop freeze changed')
            print(json.dumps({**previous, 'local_pe_imports': inspect_dependencies(target),
                              'saves': player_profile(), 'game_assets': GAME_ASSETS,
                              'publication_frozen': pinned is not None, **inventory}, indent=2))
            return
        details = {}
        if options.formal_resource_lookup:
            adapter = ROOT.parent / 'triforce-match/resource-lookup/player_handoff.py'
            verify_formal = runpy.run_path(str(adapter))['verify_for_publish']
            stage, binary, digest, linked, details = verify_formal(options.advance_frozen)
            basics = {}
        else:
            stage, binary, digest, linked = normal_build(options.build)
        if options.source_built:
            # A newer candidate source takes precedence even if an older source was rebuilt later.
            if previous and previous.get('source_candidate_sha256', previous['exe_sha256']) != digest and \
                    previous['link_finished_ns'] > linked:
                print(json.dumps(previous, indent=2))
                return
            stage, binary, digest, linked, basics, details = source_build(stage, digest, options.source_built)
        elif not options.formal_resource_lookup:
            basics = short_checks(stage / 'gameplay/basics', digest)
        if previous and previous['link_finished_ns'] > linked and previous['exe_sha256'] != digest:
            print(json.dumps(previous, indent=2))
            return
        saved_slots = player_profile()
        if options.advance_frozen:
            check(digest == options.advance_frozen and
                  (basics or options.formal_resource_lookup or options.status == 'unconfirmed'),
                  'Expected the requested hash and verified saves or explicit unconfirmed status')
        target = prepare_launch(binary, digest, previous)
        if options.formal_resource_lookup:
            check(sha(target.parent / 'nx2navi.ini') == details['normal_player_settings_sha256'],
                  'Player settings changed between the normal smoke and the staged launch')
        libraries = inspect_dependencies(target)
        same_build = previous and previous['exe_sha256'] == digest
        predecessor = (previous.get('previous_working_directory') if same_build else
                       previous['working_directory'] if previous else None)
        verified = same_build and previous['playtest'] == 'verified'
        status = options.status or ('verified' if verified else 'short-checks-passed' if basics else
                                    previous['playtest'] if same_build else 'unconfirmed')
        if options.formal_resource_lookup:
            status = 'formal-and-player-checks-passed'
        statuses = {'unconfirmed': 'awaiting protected playtest', 'verified': 'protected playtest passed',
                    'short-checks-passed': 'Field and Kokiri short checks passed',
                    'playtest-failed': 'protected playtest stopped before gameplay',
                    'formal-and-player-checks-passed': 'formal routes and normal player smoke passed'}
        link, observation = publish_shortcut(target, f'2NX2Navi normal build {digest[:8]} ({statuses[status]})')
        data = {'shortcut': str(link), 'target': str(target), 'working_directory': str(target.parent), 'exe_sha256': digest,
                'source_build': str(stage), 'link_finished_ns': linked, 'playtest': status,
                'profile': str(PROFILE), 'saves': saved_slots, 'shader_cache': str(SHADERS), 'wscript': observation,
                'local_pe_imports': libraries, 'previous_working_directory': predecessor, **details}
        if basics:
            data['short_check_receipts'] = basics
        try:
            data['retired_versions'] = retire_old_versions(target, predecessor)
        except (RuntimeError, OSError, subprocess.CalledProcessError) as failure:
            data['retirement_deferred'] = str(failure)
        temporary = STATE.with_name(f'.latest-{uuid.uuid4().hex}.json')
        temporary.write_text(json.dumps(data, indent=2) + '\n', encoding='utf-8')
        os.replace(temporary, STATE)
        if options.advance_frozen:
            freeze_current(data, digest, None)
        print(json.dumps(data, indent=2))


if __name__ == '__main__':
    main()
