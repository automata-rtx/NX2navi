"""Pin the hardware-tested required allocation retry for the next normal link."""

from hashlib import sha256
import json
from pathlib import Path
import re


HERE = Path(__file__).resolve().parent
PARENT = HERE.with_name('resource-core-hybrid-area-result-cadence')
REFERENCE = HERE.with_name('resource-core-hybrid-ordinary-physical-writers-on-cadence')


def digest(file):
    return sha256(file.read_bytes()).hexdigest()


def read(file):
    return json.loads(file.read_text(encoding='utf8'))


def write(file, value):
    file.write_text(json.dumps(value, indent=2) + '\n', encoding='utf8')


def main():
    verified = read(PARENT / 'verified-build.json')
    inputs = PARENT / 'input-manifest.json'
    assert digest(inputs) == verified['input_manifest_sha256']
    assert digest(PARENT / 'source-overlay.zip') == verified['archive_sha256']
    native = HERE / 'native-6b97-v5'
    driver = read(native / 'verified-build.json')
    assert driver['parent'] == verified['sha256'] and digest(native / 'ocarina.exe') == driver['sha256']
    assert digest(native / 'probe-sources.zip') == driver['archive']
    parent_files = read(inputs)['effective_source_inputs']
    source = HERE / 'based-on-6b97'
    manifest = source / 'composition-manifest.json'
    composition = read(manifest)
    assert composition == driver['source']
    hardware = {}
    for mode in (1, 2, 3):
        receipt = native / f'run-{mode}/run.json'
        run = read(receipt)
        assert run['passed'] and run['driver'] == driver['sha256'] and run['numeric']['mode'] == mode
        assert run['isolation']['job_processes_after_cleanup'] == 0 and not run['isolation']['isolated_desktop_became_input']
        hardware[str(mode)] = digest(receipt)
    files = {name: hashes['candidate'] for name, hashes in composition['files'].items()}
    effective = {'parent_exe_sha256': verified['sha256'], 'effective_lane_sha256': files,
                 'verified_composition': digest(manifest), 'driver': driver['sha256'], 'numeric': hardware}
    pin = sha256(json.dumps(effective, sort_keys=True).encode()).hexdigest()[:16]
    stage = HERE / 'integrated-inputs' / pin
    for name, content in composition['files'].items():
        assert content['parent'] == parent_files[name] and content['candidate'] == digest(source / name)
        destination = stage / 'lane' / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        if destination.exists():
            assert digest(destination) == content['candidate']
        else:
            destination.write_bytes((source / name).read_bytes())
    write(stage / 'lane.json', {'layout_changes': False, 'files': list(files)})
    write(stage / 'composition.json', effective)

    text = (REFERENCE / 'build_candidate.py').read_text(encoding='utf8')
    units = '{' + ', '.join(repr(name) for name in composition['rebuild_units']) + '}'
    text, count = re.subn(r'^NATIVE_UNITS = .*$', 'NATIVE_UNITS = ' + units, text, flags=re.M)
    assert count == 1
    for name in (path for path in files if path.endswith('.h')):
        text = text.replace('NATIVE_PRIVATE = {', f'NATIVE_PRIVATE = {{\n    {name!r},', 1)
    compile(text, str(HERE / 'build_candidate.py'), 'exec')
    (HERE / 'build_candidate.py').write_text(text, encoding='utf8')
    print(stage)


if __name__ == '__main__':
    main()
