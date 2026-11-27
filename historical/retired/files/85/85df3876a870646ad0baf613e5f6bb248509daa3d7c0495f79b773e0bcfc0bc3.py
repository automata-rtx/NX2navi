from pathlib import Path
from difflib import unified_diff
p=Path('tests/ordered_graphics_feedback_check.py')
old=p.read_text()
new=old
def swap(a,b):
    global new
    assert new.count(a)==1,a
    new=new.replace(a,b,1)
swap('typedef enum { VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_FALLBACK } VkTextureSampleStatus;',
'''typedef enum { VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_FALLBACK, VK_TEXTURE_SAMPLE_ABSENT,
               VK_TEXTURE_SAMPLE_GONE, VK_TEXTURE_SAMPLE_UNAVAILABLE } VkTextureSampleStatus;
enum { VK_TEXTURE_READ_FORCE_COMPAT = 2 };''')
swap('''} TestRegistration;
typedef struct { int used,finalized; uint64_t pool_owner; TestRegistration *registration; Tex *entry; } TexSlot;
enum { VK_TEXTURE_REGISTRATION_EXACT = 1 };''',
''' } TextureRegistration;
typedef struct { int used,finalized; uint64_t pool_owner; TextureRegistration *registration; Tex *entry; } TexSlot;
enum { VK_TEXTURE_REGISTRATION_CURRENT, VK_TEXTURE_REGISTRATION_EXACT,
       VK_TEXTURE_REGISTRATION_ABSENT = -1, VK_TEXTURE_REGISTRATION_GONE = -2 };'''.replace(' } TextureRegistration;', '} TextureRegistration;'))
swap('static int compatibility_current, canonical_current = 1;',
'''static int compatibility_current, canonical_current = 1;
static int registration_status, native_selection = 258, warm_is_canonical = 1, alias_status;
static unsigned registration_calls, native_queries, alias_queries, legacy_tokens;
static VkTextureAliasRead *const acquired_alias = (VkTextureAliasRead *)(uintptr_t)17;
static TextureRegistration warm_registration = {.handle.id=741,.publication=4,.descriptor.serial=80};
static Tex warm_owner = {.t.serial=80};
static int texture_registration_resolve(int logical, const TextureRegistration **record, int *native) {
    assert(logical == 731 && record && native);
    *record = &warm_registration;
    *native = native_selection;
    registration_calls++;
    return registration_status;
}
static int vk_texture_alias_sample_capture_locked(int logical, VkTextureAliasRead **out, VkTextureSample *sample,
                                                   VkTexImage *shape, int force) {
    assert(logical == 731 && !force && !*out && sample && shape);
    alias_queries++;
    if (alias_status > 0) { *out = acquired_alias; *shape = warm_sample; }
    return alias_status;
}''')
swap('''    *sample = (VkTextureSample){.image = &warm_sample, .canonical = 1};
    return VK_TEXTURE_SAMPLE_READY;
}
static uint64_t token_of(uint64_t handle) { return handle + 1; }''',
'''    native_queries++;
    *sample = (VkTextureSample){.image = &warm_sample, .registration = warm_registration.handle.id,
                               .canonical = warm_is_canonical};
    return VK_TEXTURE_SAMPLE_READY;
}
static uint64_t token_of(uint64_t handle) { legacy_tokens++; return handle + 1; }''')
swap('''static int warm_sample_current(int native, int ordered) {
    (void)ordered;
    const GfxShaderRes *resource = &(GfxShaderRes){0};
    int historical = 0;
    VkTextureSample sample = {0};
    VkTextureSampleStatus status = VK_TEXTURE_SAMPLE_FALLBACK;
''',
'''static void test_warm_sample_selection(void) {
    tslots[258] = (TexSlot){.used=1,.pool_owner=7,.registration=&warm_registration,.entry=&warm_owner};
    VkTextureSample sample = {0};
    VkTextureAliasRead *alias = NULL;
    VkTexImage shape;
    alias_status = -1; // The raw alias probe would fail this qualified current source.
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape) == VK_TEXTURE_SAMPLE_READY);
''')
a=new.index('SAMPLE_ASSERTIONS = r')
b=new.index('\nSAMPLE_COMPATIBILITY_CASES',a)
new=new[:a]+'''SAMPLE_ASSERTIONS = r\'\'\'
    assert(sample.image == &warm_sample && sample.canonical && sample.native_slot == 258 &&
           sample.registration == warm_registration.handle.id && !alias);
    assert(registration_calls == 1 && native_queries == 1 && !alias_queries);
    uint64_t handle = 731;
    @TOKEN@
    GraphicsSample selected = {.handle = handle, .token = token, .sample = sample, .image = *sample.image};
    assert(!legacy_tokens && graphics_sample_shape_current(&selected));
    TextureRegistration replacement = warm_registration;
    replacement.handle.id++;
    tslots[258].registration = &replacement;
    assert(!graphics_sample_shape_current(&selected)); // Same image handle cannot validate the wrong publication.
    tslots[258].registration = &warm_registration;
    canonical_current = 0;
    assert(!graphics_sample_shape_current(&selected));
    canonical_current = 1;

    registration_status = VK_TEXTURE_REGISTRATION_ABSENT;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape) == VK_TEXTURE_SAMPLE_ABSENT);
    registration_status = VK_TEXTURE_REGISTRATION_GONE;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape) == VK_TEXTURE_SAMPLE_GONE);
    registration_status = VK_TEXTURE_REGISTRATION_EXACT;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape) == VK_TEXTURE_SAMPLE_FALLBACK);
    assert(sample.historical == VK_TEXTURE_REGISTRATION_EXACT && !alias && native_queries == 1 && !alias_queries);

    registration_status = VK_TEXTURE_REGISTRATION_CURRENT;
    alias_status = 1; // A forced native/specialty request still asks its actual compatible provider.
    assert(graphics_select_sample_locked(731, VK_TEXTURE_READ_FORCE_COMPAT, &sample, &alias, &shape) ==
           VK_TEXTURE_SAMPLE_READY && alias == acquired_alias && native_queries == 1 && alias_queries == 1);
    alias = NULL;
    warm_is_canonical = 0; // A mutable alias receives its separate explicit source path.
    alias_status = -1;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape) == VK_TEXTURE_SAMPLE_UNAVAILABLE);
    alias_status = 0;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape) == VK_TEXTURE_SAMPLE_READY && !alias);
    assert(native_queries == 3 && alias_queries == 3);
}
\'\'\'
''' + new[b:]
swap('TestRegistration registration =', 'TextureRegistration registration =')
a=new.index('def sample_identity(draw, texture):')
b=new.index('    chooser = """',a)
new=new[:a]+'''def sample_identity(draw, texture):
    select = function(draw, "graphics_stage_samples")
    token = next(line for line in select.splitlines() if "uint64_t token = sample.registration" in line)
    shared, test = SAMPLE_STUBS.split("static void test_warm_sample_selection(", 1)
    helper = function(draw, "graphics_select_sample_locked")
    provider = "\\n".join(function(texture, name) for name in
                         ("vk_texture_select_sample_locked", "texture_read_key_slot",
                          "texture_read_key_compatibility", "vk_texture_resolved_receipt_locked"))
'''+new[b:]
swap('''    return "\\n".join((parts[0], helper, provider, function(draw, "graphics_sample_shape_current"),
                      function(draw, "graphics_sample_admit"), "static int warm_sample_current(" + parts[1], choose,
                      SAMPLE_ASSERTIONS, chooser, SAMPLE_COMPATIBILITY_CASES))''',
'''    return "\\n".join((shared, provider, helper, function(draw, "graphics_sample_shape_current"),
                      function(draw, "graphics_sample_admit"), "static void test_warm_sample_selection(" + test,
                      SAMPLE_ASSERTIONS.replace("@TOKEN@", token.strip()), chooser, SAMPLE_COMPATIBILITY_CASES))''')
stage=Path('build/private-sample-selection')
(stage/'tests.patch').write_bytes(''.join(unified_diff(old.splitlines(keepends=True),new.splitlines(keepends=True),
    'a/'+p.as_posix(),'b/'+p.as_posix())).encode())
(stage/p.name).write_text(new)
