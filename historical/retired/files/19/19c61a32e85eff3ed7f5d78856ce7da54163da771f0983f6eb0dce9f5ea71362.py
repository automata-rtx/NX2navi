from pathlib import Path
p=Path('build/private-compute-descriptors/stage.py')
s=p.read_text()
key="""('''    if (result == VK_EXEC_GRAPHICS_READY && !dispatch_read_current(ex, dispatch)) return VK_EXEC_GRAPHICS_UNAVAILABLE;"""
extra="""('''VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,
    RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    if (pending) *pending = NULL;''','''VkExecGraphicsResult vk_exec_dispatch_prepare_native_inputs(VkExec *ex, VkExecDispatch *dispatch,
    RcRegistryPosition attempted, VkExecGpaSampleScope **pending) {
    if (pending) *pending = NULL;
    if (dispatch) dispatch->descriptors.refusal = VK_SUCCESS;'''),
"""
assert s.count(key)==1
p.write_text(s.replace(key,extra+key))
