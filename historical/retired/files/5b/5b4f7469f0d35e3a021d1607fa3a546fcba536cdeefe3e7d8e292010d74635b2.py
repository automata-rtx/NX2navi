from pathlib import Path
from difflib import unified_diff
from hashlib import sha256
stage=Path('build/private-ubo-gpa')
fixtures={
 'tests/gpa_check.c': [
('''    RcRegistryPosition producer = {scene, 41}, read = {scene, 134}, output = {scene, 135};
    VkGpaWriteScope *prior = vk_gpa_write_begin_at(&footprint, 1, 1, producer);''', '''    RcRegistryPosition producer = {scene, 41}, read = {scene, 134}, output = {scene, 135};
    const RcSourceRange untouched = {90003, 32, 32};
    const RcSourceRange captured[] = {sample.range, untouched};
    RcRegistryGpuCapture uniforms = {0};
    CHECK(rc_registry_gpu_capture_begin(registry, captured, 2, &uniforms) == RC_REGISTRY_OK,
          "capture the two uniform ranges before the GPU writer");
    VkGpaWriteScope *prior = vk_gpa_write_begin_at(&footprint, 1, 1, producer);'''),
('''    uint32_t sampled_pixels = 0x11223344;''', '''    CHECK(rc_registry_gpu_capture_read_at(registry, uniforms, &sample.range, 1, read) == RC_REGISTRY_BLOCKED &&
          rc_registry_gpu_capture_read_at(registry, uniforms, &untouched, 1, read) == RC_REGISTRY_BLOCKED,
          "an immutable snapshot cannot bypass a live mutable projection on either range");
    uint32_t sampled_pixels = 0x11223344;'''),
('''    RcRegistryReadObservation observation;
    CHECK(rc_registry_observe_at(registry, input, 1, read, &observation)''','''    RcRegistryGpuReadEvidence evidence;
    CHECK(rc_registry_gpu_capture_read_evidence(registry, uniforms, &sample.range, 1, read, &evidence) == RC_REGISTRY_STALE &&
          evidence == RC_GPU_CAPTURE_EARLIER_VISIBLE,
          "a real earlier overlap survives settlement and expires the original uniform snapshot");
    CHECK(rc_registry_gpu_capture_read_evidence(registry, uniforms, &untouched, 1, read, &evidence) == RC_REGISTRY_OK &&
          evidence == RC_GPU_CAPTURE_NO_EVIDENCE,
          "disjoint immutable uniform bytes become usable at their original read without recapture");
    CHECK(rc_registry_gpu_capture_end(registry, &uniforms) == RC_REGISTRY_OK, "retire the capture once");
    RcRegistryReadObservation observation;
    CHECK(rc_registry_observe_at(registry, input, 1, read, &observation)'''),
],
 'tests/ordered_dispatch_preparation_check.py': [
('''    helpers = dispatch_work + "} OrderedDispatchWork;\\n" + "\\n".join(''', '''    # The GPA fixture uses actual projection and uniform capture authority. These selected
    # dispatches have no bound host uniform range that can request a prefix.
    helpers = r\'''\nstatic VkExecGpaSampleScope *prepare_dispatch_uniform_gpa(VkExec *ex, const VkExecDispatch *dispatch,
                                                        RcRegistryPosition read, RcRegistryPosition attempted) {
    assert(ex == &exec && dispatch->selection && read.scene == SCENE && read.ordinal == 2 * ORDINAL);
    (void)attempted;
    return NULL;
}
\''' + dispatch_work + "} OrderedDispatchWork;\\n" + "\\n".join('''),
],
}
patch=[]
for filename,replacements in fixtures.items():
    orig=Path(filename).read_text(); new=orig
    for before,after in replacements:
        assert new.count(before)==1, (filename,before,new.count(before))
        new=new.replace(before,after,1)
    path=stage/'edit'/filename; path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(new.encode())
    patch.extend(unified_diff(orig.splitlines(keepends=True),new.splitlines(keepends=True),'a/'+filename,'b/'+filename))
path=stage/'fixtures.patch';path.write_bytes(''.join(patch).encode());print(sha256(path.read_bytes()).hexdigest())
