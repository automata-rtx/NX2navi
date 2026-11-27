from pathlib import Path
from difflib import unified_diff
p=Path('tests/resource_core_scene_check.c')
before=p.read_bytes().decode()
new=before
anchor='static uint64_t vk_exec_recording_fence(void) { return recording_fence; }'
addition='''// The fixture supplies the alias's own refcount; the real publication and scene code choose its lifetime.
typedef struct { unsigned refs; } VkTextureAliasRead;
static VkTextureAliasRead *vk_texture_alias_read_retain(VkTextureAliasRead *alias) {
    if (alias) { assert(locked && alias->refs); alias->refs++; }
    return alias;
}
static void vk_texture_alias_read_cancel(VkTextureAliasRead *alias) {
    assert(locked && alias && alias->refs);
    alias->refs--;
}
'''
assert new.count(anchor)==1
new=new.replace(anchor, addition+anchor)
anchor='int main(void) {'
addition='''static void indexed_alias_descriptor_handoff(void) {
    TextureImagePublication *publication = vk_texture_publication_create_indexed(2);
    VkTextureAliasRead alias = {1};
    const VkImage image = 8002;
    recording_fence = 101;
    lock();
    assert(vk_texture_publication_retain_alias_locked(publication, 0, image, &alias));
    assert(vk_texture_publication_retain_alias_locked(publication, 1, image, &alias));
    assert(vk_texture_publication_alias_locked(publication, 0, image) == &alias);
    assert(!vk_texture_publication_alias_locked(publication, 0, image + 1));
    vk_texture_alias_read_cancel(&alias); // The descriptor edges now own the original alias.
    unlock();
    assert(alias.refs == 2);
    vk_texture_publication_use(publication);
    vk_texture_publication_use(publication);
    TextureUseBatch *handed = vk_texture_uses_seal(101, 0);
    assert(handed && handed->native && handed->native->alias == &alias && !handed->native->next && alias.refs == 3);
    vk_texture_publication_use(publication);
    TextureUseBatch *unissued = vk_texture_uses_seal(101, 0);
    assert(unissued && unissued != handed && alias.refs == 4);
    vk_texture_publication_update(publication, 0, VK_NULL_HANDLE);
    assert(alias.refs == 4 && publication->pending_native);
    vk_texture_publication_commit_updates(publication);
    assert(alias.refs == 3);
    vk_texture_publication_release(publication);
    vk_texture_uses_handed(handed);
    vk_texture_uses_abandon(unissued);
    vk_texture_uses_complete(100, 0);
    assert(alias.refs == 1 && !native_owner.refs);
    vk_texture_uses_complete(101, 0);
    assert(!alias.refs && !native_owner.refs);
}

'''
assert new.count(anchor)==1
new=new.replace(anchor, addition+anchor)
new=new.replace("    indexed_native_descriptor_handoff();\n", "    indexed_native_descriptor_handoff();\n    indexed_alias_descriptor_handoff();\n")
patch=''.join(unified_diff(before.splitlines(keepends=True),new.splitlines(keepends=True),'a/'+p.as_posix(),'b/'+p.as_posix()))
Path('build/private-mfb-disjoint/pass-tail/scene-fixture.patch').write_bytes(patch.encode())
