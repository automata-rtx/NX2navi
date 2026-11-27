"""Run a source-only check against the accepted fea898a1 runtime overlay."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import json
import subprocess

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('units', nargs='*')
    args = parser.parse_args()
    output = Path(__file__).resolve().parent
    base = output/'baseline-fea898a1/runtime'
    captured = output.with_name('resource-core-hybrid-09')
    preset = json.loads((captured/'source-check.json').read_text())['syntax']['vk_memory.c']
    virtual = Path(preset[-1]).parent
    files = {f.relative_to(base).as_posix(): f for f in base.rglob('*') if f.is_file()}
    lane = output/'rebase-fea898a1/runtime'
    files.update({f.relative_to(lane).as_posix(): f for f in lane.rglob('*') if f.is_file()})
    roots = [{'type':'file','name':(virtual/n).as_posix(),'external-contents': f.as_posix()} for n,f in sorted(files.items())]
    overlay = output/'source-audit-overlay.json'
    overlay.write_text(json.dumps({'version':0,'use-external-names':False,'case-sensitive':False,'roots':roots}))
    units = args.units or ['resource_core_registry.c','resource_core_backing.c','resource_command_effects.c',
                         'resource_image_write.c','tex_deswizzle.c','vk_device.c','vk_exec.c','vk_exec_draw.c','vk_exec_xfer.c',
                         'vk_gpa.c','vk_memory.c','vk_texture.c','vk_sync.c']
    def check(name):
        argv=list(preset)
        argv[2]=str(overlay)
        argv[-1]=str(virtual/name if (virtual/name).exists() else files[name])
        r=subprocess.run(argv,capture_output=True,text=True)
        return {'unit':name,'exit_code':r.returncode,'errors':r.stderr}
    with ThreadPoolExecutor(max_workers=4) as pool:
        receipt=list(pool.map(check,units))
    (output/'source-audit.json').write_text(json.dumps(receipt,indent=2)+'\n')
    for r in receipt:
        print(r['unit'],r['exit_code'],r['errors'][:700])
    return int(any(r['exit_code'] for r in receipt))

if __name__=='__main__':
    raise SystemExit(main())
