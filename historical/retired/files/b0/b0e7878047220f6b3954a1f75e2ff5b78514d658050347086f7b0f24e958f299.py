from difflib import SequenceMatcher, unified_diff
from pathlib import Path
import shutil
from tempfile import mkdtemp

root=Path.cwd()
private=root/"build/private-historical-texture-owner"
patch=[]
def edit(name, work):
    relative=Path("tests")/name
    original=(root/relative).read_bytes().decode("utf-8")
    result=work(original.replace("\r\n","\n"))
    original_lines=original.splitlines(True)
    if "\r\n" in original:
        normalized=[line.replace("\r\n","\n") for line in original_lines]
        edited=result.splitlines(True)
        restored=[]
        for op,a,b,c,d in SequenceMatcher(None, normalized, edited, autojunk=False).get_opcodes():
            if op=="equal":
                restored.extend(original_lines[a:b])
            elif op in ("insert","replace"):
                compatible_lines=original_lines[a:b] or original_lines[max(a-1,0):a]
                crlf=sum(line.endswith("\r\n") for line in compatible_lines)
                ending="\r\n" if crlf>len(compatible_lines)//2 else "\n"
                restored.extend(line.replace("\n",ending) for line in edited[c:d])
        result="".join(restored)
    assert original!=result,name
    target=private/relative
    target.parent.mkdir(exist_ok=True)
    target.write_bytes(result.encode("utf-8"))
    patch.extend(unified_diff(original.splitlines(True),result.splitlines(True),fromfile="a/"+relative.as_posix(),tofile="b/"+relative.as_posix()))
def swap(s,old,new):
    assert s.count(old)==1,old
    return s.replace(old,new)

def history_c(s):
    s=swap(s,"""typedef struct {struct {uint64_t id;} value;} TextureMaterialInstance;
""","""typedef struct {struct {uint64_t id;} value;} TextureMaterialInstance;
typedef struct {TextureMaterialInstance *instance;} TextureMaterialUse;
typedef struct {TextureMaterialUse use;} TextureUseNode;
""")
    s=swap(s,"""static void vk_texture_use_images(const uint64_t *image, size_t count) {
    assert(count == 1 && *image && holds[*image]);
    scene_uses[*image]++;
}
""","""static TextureUseNode indexed[] = {{{NULL}}, {{&resident[1]}}, {{&resident[2]}}, {{&resident[3]}}};
static const TextureUseNode *alternate_owner;
static const TextureUseNode *texture_publication_owner_locked(const TextureImagePublication *publication,
    uint32_t index, VkImage expected) {
    if (!publication || !expected || publication->images[index] != expected) return NULL;
    return alternate_owner ? alternate_owner : &indexed[expected];
}
static void texture_use_scene_material_locked(TextureMaterialInstance *instance, const TextureMaterialUse *owner) {
    assert(instance && owner && owner->instance == instance && holds[instance - resident]);
    scene_uses[instance - resident]++;
}
""")
    s=swap(s,"""typedef struct { const void *at; VkTextureRegistrationScope *registration_scope; int registration_deferred; } Cont;
#include "registration_resume_under_test.h" """.rstrip(),
"""typedef struct { const void *at; VkTextureRegistrationScope *registration_scope; int registration_deferred; } Cont;
typedef struct {const VkTexImage *image; view_t view; int has_view, native_slot, historical; uint64_t registration;} VkTextureSample;
#include "registration_resume_under_test.h" """.rstrip())
    s=swap(s,"""    assert(!holds[1] && scene_uses[1] == 1); // Registration retirement discharges its hold, while submitted use remains.""",
"""    assert(!holds[1] && scene_uses[1] == 1); // Registration retirement discharges its hold, while submitted use remains.""")
    return swap(s,"""    assert(reincarnated == a && vk_texture_pool_slot_locked(20, 3) == b);
    assert(resolve(3, 1, 101) == VK_TEXTURE_REGISTRATION_EXACT);""",
"""    assert(reincarnated == a && vk_texture_pool_slot_locked(20, 3) == b);
    VkTextureSample saved = {0};
    int live_slot = 999;
    assert(texture_history_sample_locked(3, &saved, &live_slot, 0) == VK_TEXTURE_REGISTRATION_EXACT);
    assert(saved.image->image == 1 && saved.view.view == 101 && saved.registration &&
           saved.native_slot == -1 && saved.historical == VK_TEXTURE_REGISTRATION_EXACT && live_slot == -1);
    const uint64_t archived_registration = saved.registration;
    assert(vk_texture_history_sample_current_locked(3, archived_registration, 1));
    assert(!vk_texture_history_sample_current_locked(3, archived_registration + 1, 1));
    assert(!vk_texture_history_sample_current_locked(3, archived_registration, 2));
    const int prior_uses = scene_uses[1];
    alternate_owner = &indexed[2]; // Even a matching raw VkImage value needs the original material incarnation.
    assert(!vk_texture_history_sample_current_locked(3, archived_registration, 1));
    assert(resolve(3, 0, 0) == VK_TEXTURE_REGISTRATION_GONE && scene_uses[1] == prior_uses);
    alternate_owner = NULL;
    assert(resolve(3, 1, 101) == VK_TEXTURE_REGISTRATION_EXACT && scene_uses[1] == prior_uses + 1);""")

def history_py(s):
    return swap(s,'                function(pool, "vk_texture_pool_release")]','''                function(pool, "vk_texture_pool_release"),
                function(texture, "texture_history_sample_locked"),
                function(texture, "vk_texture_history_sample_current_locked")]''')

def flat(s):
    s=swap(s,"static TextureImagePublication *texture_registration_images=&archived_base;\n","")
    s=swap(s,"static int lock_depth,old_record_valid=1;","static int lock_depth,old_record_valid=1,archived_owner_valid=1;")
    s=swap(s,"return selected_scope==&old_scope?(old_record_valid?VK_TEXTURE_REGISTRATION_EXACT:VK_TEXTURE_REGISTRATION_GONE):",
             "return selected_scope==&old_scope?(old_record_valid&&archived_owner_valid?VK_TEXTURE_REGISTRATION_EXACT:VK_TEXTURE_REGISTRATION_GONE):")
    s=swap(s,"static TextureMaterialInstance *content_use_image_find(VkImage image){return mapped[image];}",
"""static int texture_registration_resolve_owner(int logical,const TextureRegistration **record,int *native,
                                                const TextureUseNode **retained) {
 int status=texture_registration_resolve(logical,record,native);
 *retained=status==VK_TEXTURE_REGISTRATION_EXACT?&archive_owner:NULL;
 return status;
}
static void texture_use_scene_material_locked(TextureMaterialInstance *instance,const TextureMaterialUse *previous) {
 if(previous){
    assert(instance==archive_use.instance && previous->instance==instance && previous!=&archive_use);
    assert(texture_material_use_fork(previous,&copy_uses[0])==RC_LIFETIME_OK);
 }else{
    assert(instance!=archive_use.instance);
    assert(texture_material_use_begin(instance->material,&copy_uses[1])==RC_LIFETIME_OK);
 }
}""")
    s=swap(s,"""static RcLifetimeResult texture_use_retain_instance(TextureUseNode *target,TextureMaterialInstance *source,const void *unused){
 assert(!unused&&source==archive_use.instance);""",
"""static RcLifetimeResult texture_use_retain_instance(TextureUseNode *target,TextureMaterialInstance *source,
                                                     const TextureMaterialUse *previous){
 assert(previous==&archive_use&&source==archive_use.instance);""")
    return swap(s,""" assert(vk_texture_history_flat3d_current(plan));
 RcVmaDependency dependency""",
""" assert(vk_texture_history_flat3d_current(plan));
 archived_owner_valid=0;
 assert(!vk_texture_history_flat3d_current(plan));
 assert(!vk_texture_history_flat3d_record_locked(plan,expected_cb));
 archived_owner_valid=1;
 RcVmaDependency dependency""")

def prepared(s):
    return swap(s,"""static int texture_registration_image(int id, const VkTexImage **image, view_t *view, int *has_view,
                                       uint64_t *size, int *native) {
    assert(texture_locked && id > 0 && image && view && has_view && !size && native);
    *native = vk_texture_pool_slot_locked(vk_exec_texture_pool(), id);
    if (history_status == VK_TEXTURE_REGISTRATION_EXACT) *image = &sample_image;
    return history_status;
}""","""static int texture_history_sample_locked(int id, VkTextureSample *sample, int *native, int recording) {
    assert(texture_locked && id > 0 && sample && native && recording);
    *native = vk_texture_pool_slot_locked(vk_exec_texture_pool(), id);
    if (history_status == VK_TEXTURE_REGISTRATION_EXACT) sample->image = &sample_image;
    return history_status;
}""")

def projected(s):
    return swap(s,"""static int texture_registration_image(int logical,const VkTexImage **image,view_t *view,int *hv,void *ignored,int *native){
    const TextureRegistration *history;
    (void)image;(void)view;(void)hv;(void)ignored;
    return texture_registration_resolve(logical,&history,native);
}""","""static int texture_history_sample_locked(int logical,VkTextureSample *sample,int *native,int recording){
    const TextureRegistration *history;
    (void)sample;(void)recording;
    return texture_registration_resolve(logical,&history,native);
}""")

def graphics(s):
    s=swap(s,"""static uint64_t token_of(uint64_t handle) { legacy_tokens++; return handle + 1; }""",
"""static int texture_history_sample_locked(int logical,VkTextureSample *out,int *native,int recording) {
    const TextureRegistration *record;
    assert(!recording && out);
    int status=texture_registration_resolve(logical,&record,native);
    if(status==VK_TEXTURE_REGISTRATION_EXACT)
        *out=(VkTextureSample){.image=&warm_sample,.registration=record->handle.id,.native_slot=-1,.historical=status};
    return status;
}
static int vk_texture_history_sample_current_locked(int logical,uint64_t registration,VkImage image) {
    return registration_status==VK_TEXTURE_REGISTRATION_EXACT && logical==731 &&
        registration==warm_registration.handle.id && image==warm_sample.image;
}
static uint64_t token_of(uint64_t handle) { legacy_tokens++; return handle + 1; }""")
    return swap(s,"""    registration_status = VK_TEXTURE_REGISTRATION_EXACT;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape, NULL) == VK_TEXTURE_SAMPLE_FALLBACK);
    assert(sample.historical == VK_TEXTURE_REGISTRATION_EXACT && !alias && native_queries == 1 && !alias_queries);""",
"""    registration_status = VK_TEXTURE_REGISTRATION_EXACT;
    assert(graphics_select_sample_locked(731, 0, &sample, &alias, &shape, NULL) == VK_TEXTURE_SAMPLE_READY);
    assert(sample.historical == VK_TEXTURE_REGISTRATION_EXACT && sample.registration == warm_registration.handle.id &&
           sample.native_slot == -1 && !alias && native_queries == 1 && !alias_queries);
    selected = (GraphicsSample){.handle = handle, .sample = sample, .image = *sample.image};
    assert(graphics_sample_shape_current(&selected));
    selected.sample.registration++;
    assert(!graphics_sample_shape_current(&selected));""")

def restore(s):
    return swap(s,"""static VkTexturePresentSource *vk_texture_present_retain_image(const VkTexImage *img,VkImage expected) {""",
"""static int vk_texture_history_sample_current_locked(int logical,uint64_t registration,VkImage image) {
    (void)logical;(void)registration;(void)image;assert(0);return 0;
}
static VkTexturePresentSource *vk_texture_history_sample_retain_locked(int logical,uint64_t registration,VkImage image) {
    (void)logical;(void)registration;(void)image;assert(0);return NULL;
}
static VkTexturePresentSource *vk_texture_present_retain_image(const VkTexImage *img,VkImage expected) {""")

def compute(s):
    s=swap(s,"enum { VK_TEXTURE_REGISTRATION_ABSENT=-1 };","enum { VK_TEXTURE_REGISTRATION_ABSENT=-1, VK_TEXTURE_REGISTRATION_EXACT=1 };")
    s=swap(s,"static int lock_count, reports, failure, allocations, releases, all_current;","static int lock_count, reports, failure, allocations, releases, all_current, aged;")
    s=swap(s,"static VkTexturePresentSource resident={1};","static VkTexturePresentSource resident={1}, historical={1};")
    s=swap(s,"""static VkTextureSampleStatus graphics_select_sample_locked(int logical,unsigned flags,VkTextureSample *sample,""",
"""static VkTexturePresentSource *vk_texture_history_sample_retain_locked(int logical,uint64_t registration,VkImage chosen) {
    assert(aged && logical==17 && registration==70 && chosen==image.image);
    return &historical;
}
static VkTextureSampleStatus graphics_select_sample_locked(int logical,unsigned flags,VkTextureSample *sample,""")
    s=swap(s,"    assert(logical==17); sample->image=&image;sample->canonical=1;sample->registration=78;return VK_TEXTURE_SAMPLE_READY;",
"""    assert(logical==17);sample->image=&image;
    if(aged) {
        sample->historical=VK_TEXTURE_REGISTRATION_EXACT;sample->native_slot=-1;sample->registration=70;
    } else {
        sample->canonical=1;sample->registration=78;
    }
    return VK_TEXTURE_SAMPLE_READY;""")
    return swap(s,'    puts("Direct compute: no uniform dependency, raw receipt, resident sibling, absence, specialty, retry and refusal passed");',
"""    failure=0;aged=1;
    assert(compute_samples_select(&ex,&dispatch,none,NULL)==VK_EXEC_GRAPHICS_READY);
    const GraphicsSample *old=&selection.samples->entries[1];
    assert(old->hold==&historical && old->sample.historical==VK_TEXTURE_REGISTRATION_EXACT &&
           old->sample.native_slot==-1 && old->sample.registration==70);
    compute_samples_release(&selection.samples);
    puts("Direct compute: raw receipt, current and historical custody, absence, specialty, retry and refusal passed");""")

def resource(s):
    s=swap(s,"from check_content import GENERATED_MARKER","from check_content import GENERATED_MARKER\nfrom bind_recipe_check import function")
    s=swap(s,"typedef struct VkTextureRestore VkTextureRestore;","typedef struct VkTextureRestore VkTextureRestore;\ntypedef struct VkTexturePresentSource VkTexturePresentSource;")
    s=swap(s, """REGISTRATION_ID = SOURCE[SOURCE.index("static uint64_t texture_slot_registration("):
                         SOURCE.index("// Installed bindless tables")]""",
        'REGISTRATION_ID = function(SOURCE, "texture_slot_registration")')
    return swap(s,"""static int texture_registration_resolve(int logical, const TextureRegistration **old, int *native) {
    assert(old && native);
    *old=NULL;
    *native=logical;
    return logical==0 ? VK_TEXTURE_REGISTRATION_CURRENT : VK_TEXTURE_REGISTRATION_ABSENT;
}""","""static int texture_history_sample_locked(int logical,VkTextureSample *out,int *native,int recording) {
    assert(out && native && !recording);
    *native=logical;
    return logical==0 ? VK_TEXTURE_REGISTRATION_CURRENT : VK_TEXTURE_REGISTRATION_ABSENT;
}
#define VK_NULL_HANDLE 0
static const Tex *texture_projected_sample_locked(const TexSlot *slot,int native,VkImage expected,
                                                  VkTextureSample *out,RcRegistryPosition *edge) {
    assert(slot==&tslots[native] && !expected && out && !edge);
    return NULL; // CPU preparation here, actual GPU projected selections have their own fixture.
}""")

def published(s):
    return swap(s,'return PREFIX + function(uses, "texture_publication_image_locked") + "\\n" + function(',
        'return PREFIX + function(uses, "texture_publication_owner_locked") + "\\n" + function(uses, "texture_publication_image_locked") + "\\n" + function(')

def scene(s):
    return swap(s,"""    TextureUseBatch *scene=vk_texture_uses_seal(60,12);assert(scene);
    vk_texture_uses_handed(scene);vk_texture_publication_release(copy);
    assert(a->lifetime.captures==1&&b->lifetime.captures==1);
    vk_texture_uses_complete(59,12);assert(a->lifetime.captures==1);
    vk_texture_uses_complete(60,12);assert(!a->lifetime.captures&&!b->lifetime.captures);
    uint64_t old_id=a->value.id;destroy(a,&first);destroy(b,&second);

    // The same backend handle, after real retirement, identifies a new instance and a new owning record.
    TextureMaterial reused;init(&reused,&ledger,601,0);a=reused.resident.instance;assert(a->value.id!=old_id);
    p=vk_texture_publication_create_indexed(1);recording_fence=61;""",
"""    TextureUseBatch *scene=vk_texture_uses_seal(60,12);assert(scene);
    vk_texture_uses_handed(scene);

    // The archived exact owner still supplies the same detached material to a new recording.
    recording_fence=61;
    lock();
    const TextureUseNode *published=texture_publication_owner_locked(copy,9,601);
    assert(published&&published->use.instance==a);
    texture_use_scene_material_locked(a,&published->use);
    unlock();
    vk_texture_publication_release(copy);
    assert(a->lifetime.captures==2&&b->lifetime.captures==1);
    vk_texture_uses_complete(59,12);assert(a->lifetime.captures==2);
    vk_texture_uses_complete(60,12);assert(a->lifetime.captures==1&&!b->lifetime.captures);
    TextureUseBatch *history=vk_texture_uses_seal(61,12);assert(history);
    vk_texture_uses_handed(history);
    vk_texture_uses_complete(61,12);assert(!a->lifetime.captures);
    uint64_t old_id=a->value.id;destroy(a,&first);destroy(b,&second);

    // The same backend handle, after real retirement, identifies a new instance and a new owning record.
    TextureMaterial reused;init(&reused,&ledger,601,0);a=reused.resident.instance;assert(a->value.id!=old_id);
    p=vk_texture_publication_create_indexed(1);recording_fence=62;""").replace(
        "assert(a->lifetime.captures==1);vk_texture_uses_cancel(61);",
        "assert(a->lifetime.captures==1);vk_texture_uses_cancel(62);",1)

for name, change in (
    ("texture_registration_history_check.c",history_c),("texture_registration_history_check.py",history_py),
    ("flat3d_lifetime_check.py",flat),("prepared_texture_check.c",prepared),("projected_texture_sample_check.py",projected),
    ("ordered_graphics_feedback_check.py",graphics),("ordered_sample_restore_check.py",restore),
    ("direct_compute_samples_check.py",compute),("texture_resource_check.py",resource),("published_sample_schedule_check.py",published),
    ("resource_core_scene_check.c",scene),
):
    edit(name,change)
(private / "tests.patch").write_bytes("".join(patch).encode("utf-8"))
fixture = Path(mkdtemp(prefix="history-host-checks-",dir=private))
for name in ("runtime","tests"):
    shutil.copytree(root/name,fixture/name,ignore=shutil.ignore_patterns("__pycache__","*.pyc"))
    for p in (private/name).iterdir():
        shutil.copyfile(p,fixture/name/p.name)
(private/"fixture-root.txt").write_text(str(fixture),encoding="utf-8")
print(fixture)
