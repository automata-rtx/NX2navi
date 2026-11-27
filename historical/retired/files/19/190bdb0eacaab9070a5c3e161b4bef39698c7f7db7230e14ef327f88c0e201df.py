"""Stage the isolated attribution diagnostic without starting the game."""
from pathlib import Path
import hashlib, importlib.util, json, shutil, sys
HERE=Path(__file__).resolve().parent
spec=importlib.util.spec_from_file_location('stage',HERE.parent/'stage.py')
stage=importlib.util.module_from_spec(spec);spec.loader.exec_module(stage)
stage.ROOT=HERE/(sys.argv[1] if len(sys.argv)>1 else 'attribution')
sys.argv=['stage.py','candidate','--diagnostic'];stage.main()
dest=stage.ROOT/'candidate/diagnostic/stage'
source=HERE/'candidate/diagnostic/stage/nx2navi.ini'
shutil.copyfile(source,dest/'nx2navi.ini')
record=json.loads((dest/'stage.json').read_text())
record['configuration_source']=str(source)
record['configuration_sha256']=hashlib.sha256((dest/'nx2navi.ini').read_bytes()).hexdigest()
(dest/'stage.json').write_text(json.dumps(record,indent=2)+'\n')
print('Staged; no game launch and no player saves changed.')
