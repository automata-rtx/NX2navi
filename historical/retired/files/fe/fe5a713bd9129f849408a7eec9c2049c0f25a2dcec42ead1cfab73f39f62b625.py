from hashlib import sha256
import json,os
from pathlib import Path
import subprocess,tempfile
from diagnostic_overlay_apply import apply_reviewed_patch

root=Path.cwd()
prior=root/'build/diagnostic-next7-retained-index-refusal'
case=json.loads((prior/'diagnostic.json').read_text())
patch=prior/case['patch']
frozen=Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-projected-transfers/worktree-frozen')
original={name:(frozen/name).read_bytes() for name in case['files']}
assert all(sha256(data).hexdigest()==case['files'][name]['original'] for name,data in original.items())
os.environ.update(GIT_CONFIG_COUNT='2',GIT_CONFIG_KEY_0='core.autocrlf',GIT_CONFIG_VALUE_0='true',
                  GIT_CONFIG_KEY_1='core.eol',GIT_CONFIG_VALUE_1='crlf')
out=root/'build/private-diagnostic-line-ending-fix'
verify={}
with tempfile.TemporaryDirectory(dir=out, prefix='apply-lf-') as scratch:
    tmp=Path(scratch)
    for old_logic in (True,False):
        test=tmp/('legacy' if old_logic else 'fixed')
        test.mkdir()
        unrelated=test/'runtime/unrelated.bin'
        unrelated.parent.mkdir()
        unrelated.write_bytes(bytes(range(256)))
        for name,data in original.items(): (test/name).write_bytes(data)
        if old_logic:
            subprocess.run(["git","apply","--no-index",str(patch)],cwd=test,
                           env=dict(os.environ,GIT_CEILING_DIRECTORIES=str(tmp)),check=True)
        else:
            apply_reviewed_patch(test,patch,case['files'],strict_whitespace=True)
        rows={}
        for name in case['files']:
            after=(test/name).read_bytes()
            exact=sha256(after).hexdigest()==case['files'][name]['result']
            rows[name]=dict(exact=exact,lf=b'\r\n' not in after,sha256=sha256(after).hexdigest())
            assert exact!=old_logic
            assert after.replace(b'\r\n',b'\n')==Path(case['files'][name]['payload']).read_bytes()
        assert unrelated.read_bytes()==bytes(range(256))
        verify[test.name]=rows
verify['original_archive_unchanged']=all((frozen/name).read_bytes()==data for name,data in original.items())
assert verify['original_archive_unchanged']
(out/'reproduction.json').write_text(json.dumps(verify,indent=2)+'\n')
print('Legacy apply reproduces CRLF drift on real archived fixture; fixed applies prove exact output, unchanged sibling and immutable base.')
