"""Isolated NEXT - 3 versus NEXT - 4 workflow. No launch without run-* commands."""
from pathlib import Path
import argparse, hashlib, importlib.util, json, os, shutil, subprocess, sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parent.parent
OUT = HERE / 'next5-workflow'
REPO = PROJECT / '.worktrees/resource-path'
NEXT0 = '159aaea320c654870294848ca5cd126f49547ec7'
LEGACY = 'e86ea45e5d7434c46da1af4fb3e8fc153970f16b'
OLD = HERE / 'next-workflow/candidate'
EXPECTED = {
    '': '6a8ce88d0d05e2bc19f794afebe4a83614002586c66f2d118b73f79bb117324c',
    'diagnostic': 'b8701bcc1b61d3bac945ddd366127a4a75bf1c1e1603bbcd61c8c1e8592f2c2f',
    'area-history': 'c8b889f20d0c80a933c04308a68c13fcc1f605b668c6624650e6e0ab51b6af4d',
}
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(PROJECT / 'tools'))

def digest(path):
    with Path(path).open('rb') as f: return hashlib.file_digest(f, 'sha256').hexdigest()

def load(name):
    spec = importlib.util.spec_from_file_location(name, HERE / ('next-build.py' if name == 'build' else name + '.py'))
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod

def checkpoint():
    OUT.mkdir(exist_ok=True)
    saved = OUT / 'checkpoint.json'
    if saved.exists():
        info = json.loads(saved.read_text())
    else:
        assert subprocess.check_output(['git','-C',str(REPO),'rev-parse','HEAD'],text=True).strip() == NEXT0
        m = json.loads((OLD / 'manifest.json').read_text())
        mismatches = [p for p,h in m['input_hashes'].items() if p != 'VERSION' and digest(REPO/p) != h]
        assert not mismatches, 'Checkpoint inputs differ; review before freezing: ' + str(mismatches)
        info = dict(schema=1, commit=NEXT0, label='NEXT - 3', executable_label=m['version'],
                    label_only_difference=True, source_input_hashes=m['input_hashes'],
                    expected_executables=EXPECTED, original_root=str(OLD),
                    note='Existing tested executable retained. Runtime inputs equal NEXT - 3; executable embeds Legacy - WIP 2.')
        saved.write_text(json.dumps(info,indent=2))
    assert info['commit'] == NEXT0 and info['expected_executables'] == EXPECTED
    for sub,expected in EXPECTED.items():
        path=OLD/sub
        m=json.loads((path/'manifest.json').read_text())
        assert m['sha256'] == expected and digest(path/'ocarina.exe') == expected, 'Checkpoint executable changed'
        stage=path/'stage/ocarina.exe'
        if stage.exists(): assert digest(stage) == expected, 'Checkpoint stage changed'
    alias=OUT/'baseline'
    if not alias.exists():
        env=dict(os.environ,NEXT_ALIAS=str(alias),NEXT_SOURCE=str(OLD))
        subprocess.run(['powershell.exe','-NoProfile','-NonInteractive','-Command',
                        "$ErrorActionPreference='Stop'; New-Item -ItemType Junction -Path $env:NEXT_ALIAS -Target $env:NEXT_SOURCE | Out-Null"],env=env,check=True)
    assert alias.resolve() == OLD.resolve(), 'Unexpected baseline alias'
    return info

def source_gate():
    assert subprocess.check_output(['git','-C',str(REPO),'rev-parse','HEAD'],text=True).strip() == '96239278cd5d468233dc3af7026446e948305ffc', 'Review a changed source commit before building'
    for part in ('recomp','include'):
        assert not subprocess.check_output(['git','-C',str(REPO),'diff',LEGACY,'--',part]), 'Generated-code compatibility changed: '+part

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('command', choices=('init','build','diagnostic','tour-build','stage','run-fresh','run-tour','run-scene'))
    p.add_argument('variant',nargs='?',choices=('baseline','candidate'),default='candidate')
    p.add_argument('--kind',choices=('production','diagnostic','area-history'),default='diagnostic')
    p.add_argument('--scene',choices=('kokiri','field'))
    p.add_argument('--repeat',type=int,default=1)
    p.add_argument('--jobs',type=int,default=4)
    a=p.parse_args(); checkpoint()
    if a.command=='init':
        print('Verified NEXT - 3 checkpoint; old outputs untouched. New outputs:',OUT); return
    build=load('build'); build.ROOT=OUT; build.PROJECT=PROJECT; build.BASE='96239278cd5d468233dc3af7026446e948305ffc'
    if a.command in ('build','diagnostic','tour-build','stage'):
        assert a.variant=='candidate', 'Frozen baseline must never be rebuilt or restaged'
        if a.command!='stage':source_gate()
    if a.command=='build':
        sys.argv=['build.py','candidate','--jobs',str(a.jobs)];build.main();return
    if a.command=='diagnostic':
        m=json.loads((OUT/'candidate/manifest.json').read_text())
        for name,h in m['input_hashes'].items():assert digest(REPO/name)==h, 'Production build is stale: '+name
        module=load('build_diagnostic');sys.argv=['build_diagnostic.py','candidate'];module.main();return
    if a.command=='tour-build':
        module=load('build_area_history');sys.argv=['build_area_history.py','candidate','--build'];module.main();return
    if a.command=='stage':
        module=load('stage');module.ROOT=OUT
        sys.argv=['stage.py','candidate']+([] if a.kind=='production' else ['--'+a.kind]);module.main()
        sub='' if a.kind=='production' else a.kind
        dest=OUT/'candidate'/sub/'stage'; reference=OLD/sub/'stage'
        original=json.loads((reference/'stage.json').read_text())
        created=json.loads((dest/'stage.json').read_text())
        assert created['dll_hashes']==original['dll_hashes'], 'Dependencies changed since NEXT - 3; review before testing'
        shutil.copyfile(reference/'nx2navi.ini',dest/'nx2navi.ini')
        created['settings_reference']=str(reference/'nx2navi.ini')
        created['settings_sha256']=digest(dest/'nx2navi.ini')
        (dest/'stage.json').write_text(json.dumps(created,indent=2));return
    assert a.repeat > 0
    if a.command=='run-tour':
        module=load('run_tour');module.ROOT=OUT
        import session,control,benchmark_roundtrip
        chosen='00be9eb412e99299a4ee6258791c433488227116' if a.variant=='baseline' else '96239278cd5d468233dc3af7026446e948305ffc'
        session.RUNS=OUT/'tour-runs';session.BASE=control.BASE=benchmark_roundtrip.BASE=chosen
        sys.argv=['run_tour.py',a.variant,str(a.repeat),'--launch'];module.main();return
    name='run_kakariko' if a.command=='run-fresh' else 'run_scene'
    module=load(name);module.ROOT=OUT;module.PROJECT=PROJECT
    if name=='run_scene':assert a.scene, '--scene required'
    sys.argv=[name+'.py',a.variant]+([a.scene] if name=='run_scene' else [])+[str(a.repeat)]
    module.main()

if __name__=='__main__':main()
