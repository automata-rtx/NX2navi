import re, hashlib, subprocess
from pathlib import Path
st =Path("build/private-native-image-baseline")
patch = bytearray()
for name in ("vk.h", "vk_memory.c"):
    old = (st / (name + ".before")).as_posix().encode()
    new = (st / name).as_posix().encode()
    delta = subprocess.run(["git","diff","--no-index","--no-prefix","--",old.decode(),new.decode()], capture_output=True)
    assert delta.returncode == 1,delta.stderr
    patch.extend(delta.stdout.replace(b"diff --git "+old+b" "+new,b"diff --git a/runtime/"+name.encode()+b" b/runtime/"+name.encode()).replace(b"--- "+old,b"--- a/runtime/"+name.encode()).replace(b"+++ "+new,b"+++ b/runtime/"+name.encode()))
(st/"physical-image-baseline.patch").write_bytes(patch)
subprocess.run(["git","apply","--check",str(st/"physical-image-baseline.patch")],check=True)
for name in ("vk.h","vk_memory.c"):
    cur = hashlib.sha256((Path("runtime")/name).read_bytes()).hexdigest()
    before = hashlib.sha256((st/(name + ".before")).read_bytes()).hexdigest()
    print(name,cur,"exact live preimage",cur == before)