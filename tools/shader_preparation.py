"""Read the native shader preparation identity and its archive inventory."""
import hashlib
import re
import struct
import subprocess


def device(out, exe_name):
    # Ask the built renderer for its effective translator, Vulkan driver and pipeline-cache UUID.
    probe = subprocess.run([str(out / exe_name), '--shader-cache-id'], cwd=out, capture_output=True,
                           encoding='utf-8', errors='replace')
    device = re.search(r'^shader-cache-id (.+)$', probe.stdout, re.M)
    storage = re.search(r'^shader-storage (.+)$', probe.stdout, re.M)
    driver = re.search(r'^shader-driver-cache-bytes ([0-9]+)$', probe.stdout, re.M)
    valid = re.search(r'^shader-driver-cache-ready ([01])$', probe.stdout, re.M)
    translations = re.search(r'^shader-translations-ready ([01])$', probe.stdout, re.M)
    if probe.returncode or not device or not storage or not driver or not valid or not translations:
        raise ValueError(f'could not identify the shader translator and Vulkan device: {probe.stderr[-1000:]}')
    carried = set(re.findall(r'^shader-carry-id ([0-9a-f]{64})$', probe.stdout, re.M))
    size = int(driver[1]) if valid[1] == '1' else 0
    return device[1].strip(), out / storage[1].strip(), size, translations[1] == '1', carried


def manifests(out):
    try:
        manifest = out / 'shader-prepared.bin'
        result = {}
        for path, magic, stride in ((manifest, b'NX2NSPRP', 36), (out / 'mesh-programs.bin', b'NX2NMSID', 96),
                                    (out / 'vertex-programs.bin', b'NX2NVSID', 96)):
            data = path.read_bytes()
            if (data[:16] != struct.pack('<8sII', magic, 1, stride) or (len(data) - 16) % stride
                    or (path == manifest and len(data) == 16)):
                return None
            result[path.name] = hashlib.sha256(data).hexdigest()
        return result
    except OSError:
        return None
