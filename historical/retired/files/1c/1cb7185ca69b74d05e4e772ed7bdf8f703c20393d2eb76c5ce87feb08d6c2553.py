"""Compose the original direct compute image ownership delta without a new live build."""
from hashlib import sha256
from pathlib import Path
import json
import sys

HERE = Path(__file__).resolve().parent
PARENT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else HERE.parent / "resource-core-hybrid-direct-sampled-on-volume"
PIN = json.loads((PARENT/"input-manifest.json").read_bytes())
BASE = PARENT/f"baseline-{PIN['parent_exe_sha256'][:8]}"/"runtime"
OVER = PARENT/"inputs/runtime"
FILES = {}
OUT = HERE/"lane/runtime"
OUT.mkdir(parents=True,exist_ok=True)

def source(name):
    path = next(root/name for root in (OVER,BASE) if (root/name).is_file())
    raw = path.read_bytes()
    assert sha256(raw).hexdigest() == PIN["effective_source_inputs"]["runtime/"+name],name
    return raw.decode("utf8").replace("\r\n","\n")

def put(name, text):
    p=OUT/name
    p.write_text(text,encoding="utf8",newline="\n")
    FILES["runtime/"+name]={"sha256":sha256(p.read_bytes()).hexdigest()}

def one(body, old, new):
    assert body.count(old)==1,(old[:160],body.count(old))
    return body.replace(old,new)

n=source("resource_core_registry.h")
key="int rc_registry_native_attachment_write("
n=one(n,key, """// Advance a private native image after an actual partial store. A documented earlier native seed may
// initialize the native ledger on first use. This API never establishes a guest byte projection.
int rc_registry_native_storage_write(RcRegistry *, RcRegistryImageBinding, uint64_t birth, RcRegistryPosition output,
    RcRegistryNativeRecording, RcRegistryPosition completed_seed);
int rc_registry_native_storage_cancel(RcRegistry *, RcRegistryImageBinding, uint64_t birth,
    RcRegistryPosition abandoned, uint64_t part, const RcRegistryNativeAttachment *completed_prior);
"""+key)
put("resource_core_registry.h",n)

n=source("resource_core_registry.c")
key="""int rc_registry_native_attachment_write(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,
    RcRegistryPosition output, RcRegistryNativeRecording recording, int whole) {"""
n=one(n,key,"""static int native_attachment_write(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,
    RcRegistryPosition output, RcRegistryNativeRecording recording, int whole, RcRegistryPosition seed,
    int preserve_stale) {""")
n=one(n,"""    int valid = w && !r->stats.fail_closed &&
        (whole || native_attachment_before(version, birth, output, recording));
    if (valid && version && version->version && rc_registry_position_compare(version->output, output) >= 0) valid = 0;""",
"""    const int first_physical = (!version || !version->version) && rc_registry_position_valid(seed) &&
        rc_registry_position_compare(seed, output) < 0;
    const int prior = native_attachment_before(version, birth, output, recording);
    int valid = w && !r->stats.fail_closed && (whole || prior || first_physical);
    if (valid && version && version->version && rc_registry_position_compare(version->output, output) >= 0) valid = 0;""")
n=one(n,"const RcRegistryPosition initialized = whole ? output : version->initialized;",
        "const RcRegistryPosition initialized = whole ? output : (prior ? version->initialized : seed);")
key="""    } else if (version) *version = (RcRegistryNativeAttachment){0};
    unlock_registry(r);
    return identity_value != 0;
}"""
n=one(n,key,"""    } else if (version && (!preserve_stale || !version->version ||
                            rc_registry_position_compare(version->output, output) < 0))
        *version = (RcRegistryNativeAttachment){0};
    unlock_registry(r);
    return identity_value != 0;
}

int rc_registry_native_attachment_write(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,
    RcRegistryPosition output, RcRegistryNativeRecording recording, int whole) {
    return native_attachment_write(r, image, birth, output, recording, whole, (RcRegistryPosition){0}, 0);
}

int rc_registry_native_storage_write(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,
    RcRegistryPosition output, RcRegistryNativeRecording recording, RcRegistryPosition completed_seed) {
    return native_attachment_write(r, image, birth, output, recording, 0, completed_seed, 1);
}

int rc_registry_native_storage_cancel(RcRegistry *r, RcRegistryImageBinding image, uint64_t birth,
    RcRegistryPosition abandoned, uint64_t part, const RcRegistryNativeAttachment *completed_prior) {
    if (!r || !part || !birth || !completed_prior || !completed_prior->version || !completed_prior->completed ||
        completed_prior->birth != birth || completed_prior->recording.part == part ||
        rc_registry_position_compare(completed_prior->output, abandoned) >= 0) return 0;
    lock_registry(r);
    Writer *w = native_attachment_writer(r, image);
    RcRegistryNativeAttachment *latest = w ? w->native_attachment : NULL;
    const int exact = !r->stats.fail_closed && latest && latest->version && latest->birth == birth &&
        !latest->completed && latest->recording.part == part &&
        !rc_registry_position_compare(latest->output, abandoned) &&
        !rc_registry_position_compare(latest->initialized, completed_prior->initialized);
    if (exact) *latest = *completed_prior;
    unlock_registry(r);
    return exact;
}""")
put("resource_core_registry.c",n)

n=source("vk_texture.c")
key="static int shared_native_plane_layout(const Tex *e) {"
n=one(n,key,"""static int native_compute_storage_layout(const Tex *e) {
    const VkTexImage *i = &e->pub;
    const nvn_texdesc *d = &e->t.d;
    return nvn_gpu_only(i->addr) && (d->flags & NVN_TEXTURE_FLAGS_IMAGE) &&
        d->target == NVN_TEXTURE_TARGET_2D && d->levels == 1 && e->f.ideal == i->format &&
        i->type == VK_IMAGE_TYPE_2D && i->aspect == VK_IMAGE_ASPECT_COLOR_BIT && i->samples == 1 &&
        i->levels == 1 && i->layers == 1 && i->depth == 1 && i->scale <= 1 &&
        !i->skip && !i->block_views && !i->mirrored && !format_compressed(i->format) &&
        (i->usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT)) ==
            (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
}

"""+key)
n=one(n,"return !e->alloc || e->bound_to || !native_mapping_layout(e) || !vk_native_mapping_capture(texture, &selected);",
"""return !e->alloc || e->bound_to || (!native_mapping_layout(e) && !native_compute_storage_layout(e)) ||
            !vk_native_mapping_capture(texture, &selected);""")
n=one(n,"""    int custody = native_custody_shape(e);
    if (custody || native_output_shape(e)) vk_native_image_begin(e->pub.image);""",
"""    const int custody = native_custody_shape(e) ||
        (e->alloc && !e->bound_to && e->native_placement.original.interval.mapping && native_compute_storage_layout(e));
    if (custody || native_output_shape(e)) vk_native_image_begin(e->pub.image);""")
n=one(n,"    if (legacy_placement || shared_native_plane_layout(e)) vk_native_mapping_capture(t, &original);",
"""    if (legacy_placement || shared_native_plane_layout(e) || native_compute_storage_layout(e))
        vk_native_mapping_capture(t, &original);""")
put("vk_texture.c",n)

n=source("vk_native_custody_memory.inc")
key="struct VkNativeImageHold {"
n=one(n,key,"""typedef struct {
    RcRegistryNativeAttachment predecessor;
    uint64_t part;
} VkComputeStorageUndo;

"""+key)
key="    VkImagePlane plane;"
n=one(n,key,key+"""
    // Binding metadata for the same registry-owned native version, cleared with its physical birth.
    RcRegistryPosition storage_output;
    VkComputeStorageUndo *storage_undo;
    int storage_zero_seed;""")
key="        hold->fact.init_upload = upload;"
n=one(n,key,key+"""
        hold->storage_zero_seed = init == VK_NATIVE_INIT_ZERO_CLEAR && upload && !hold->pool_placement;""")
key="    if (hold) hold->fact.last_effect = at;"
n=one(n,key,"""    if (hold) {
        hold->fact.last_effect = at;
        hold->storage_zero_seed = 0;
    }""")
put("vk_native_custody_memory.inc",n)

n=source("vk_native_image_plane.h")
key="int vk_texture_plane_storage_prepare("
n=one(n,key,"""typedef struct {
    VkImagePlaneWrite write;
    RcRegistryNativeAttachment prior;
    RcRegistryPosition completed_seed;
    uint64_t registration;
} VkComputeStorageWrite;

typedef struct {
    VkImagePlane plane;
    RcRegistryNativeAttachment producer;
    uint64_t part, registration;
} VkComputeStorageRead;

int vk_native_compute_storage_read(VkImage, const VkNativeMapping *, RcRegistryPosition,
    RcRegistryNativeRecording, VkComputeStorageRead *);
int vk_native_compute_storage_ready(const VkImagePlaneWrite *, RcRegistryNativeAttachment *prior,
                                    RcRegistryPosition *completed_seed);
int vk_native_compute_storage_issued(const VkComputeStorageWrite *);
int vk_texture_compute_storage_read_selected_locked(int id, VkImage, VkFormat, RcRegistryPosition,
    uint64_t fence, VkComputeStorageRead *);
int vk_texture_compute_storage_prepare(int id, VkImage, VkFormat, VkImageSubresourceRange,
    uint64_t fence, VkComputeStorageWrite *);

"""+key)
put("vk_native_image_plane.h",n)

n=source("vk_native_image_plane_memory.inc")
k="static void native_plane_forget(VkNativeImageHold *hold) {"
n=one(n,k,k+"""
    hold->storage_zero_seed = 0;
    free(hold->storage_undo);
    hold->storage_undo = NULL;""")
k="    hold->plane = (VkImagePlane){0};"
n=one(n,k,k+"\n    hold->storage_output = (RcRegistryPosition){0};")
k="""static int native_plane_record_write(const VkImagePlaneWrite *write, int project) {
    VkNativeImageHold *hold = write->native;
    native_image_lock();"""
n=one(n,k,k+"\n    hold->storage_zero_seed = 0;")
k="""int vk_native_plane_opaque_copy_issued(const VkImagePlaneWrite *write) {
    VkNativeImageHold *hold = write->native;
    if (!hold) return 0;
    native_image_lock();"""
n=one(n,k,k+"\n    hold->storage_zero_seed = 0;")
k="""void vk_native_plane_attachment_update(VkImage image, RcRegistryPosition output, RcRegistryNativeRecording recording) {
    if (!image) return;
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);"""
n=one(n,k,k+"\n    if (hold) hold->storage_zero_seed = 0;")
k="static int placed_transfer_shape("
n=one(n,k,'#include "vk_compute_storage_memory.inc"\n\n'+k)
k="void vk_native_plane_finish(VkNativeImageHold *hold, uint64_t batch, int handed) {\n    native_image_lock();"
n=one(n,k,k+"\n    native_compute_storage_finish_locked(hold, batch, handed);")
put("vk_native_image_plane_memory.inc",n)
put("vk_compute_storage_memory.inc",(HERE/"native.inc").read_text(encoding="utf8"))

n=source("vk_texture_uses.h")
k="int vk_texture_plane_storage_prepare("
n=one(n,k,'#include "vk_compute_storage_texture.inc"\n\n'+k)
put("vk_texture_uses.h",n)
put("vk_compute_storage_texture.inc",(HERE/"texture.inc").read_text(encoding="utf8"))

n=source("vk_image_plane_draw.inc")
k="static int plane_sample_binding("
n=one(n,k,'#include "vk_compute_storage_draw.inc"\n\n'+k)
put("vk_image_plane_draw.inc",n)
put("vk_compute_storage_draw.inc",(HERE/"draw.inc").read_text(encoding="utf8"))

n=source("vk_exec_draw.c")
k="    VkImagePlaneWrite plane_storage[8];"
n=one(n,k,k+"""
    VkComputeStorageWrite compute_writes[8];
    VkComputeStorageRead compute_reads[8];
    VkImageView compute_read_view[8], compute_write_view[8];
    uint32_t compute_read_set[8], compute_read_binding[8], compute_write_set[8], compute_write_binding[8];
    VkDescriptorType compute_read_kind[8];
    uint32_t compute_read_count, compute_write_count;
    int original_direct_compute;""")
k="    uint32_t n = cx->n_storage_writes;\n"
n=one(n,k,"    compute_storage_read_issued(ex);\n"+k)
k="""        int published = image == plane->plane.recipe.image && vk_texture_plane_issued(plane, OP_DISPATCH);"""
k2="""        if (!published) {
            vk_native_plane_revoke(image);"""
n=one(n,k2,"""        if (!published) published = compute_storage_output_issued(ex, image);
"""+k2)
clear = "    cx->plane_storage_count = 0;"
for endpoint in ("static void storage_images_written(", "// The packed descriptor"):
    k = clear + "\n}\n\n" + endpoint
    if k in n:
        n = one(n, k, k.replace(clear, "    cx->plane_storage_count = cx->compute_write_count = 0;"))
        break
else:
    raise ValueError("storage publication reset anchor")
k = clear + "\n"
n=one(n,k,k+"""    cx->compute_write_count = 0;
    cx->compute_read_count = 0;
    cx->original_direct_compute = native_opcode == OP_DISPATCH && compute_shader && effect_current &&
        effect_current->opcode == OP_DISPATCH && effect_current->shader[NVN_STAGE_CS] == compute_shader &&
        gfx_shader_write_inventory_complete(compute_shader);
""")
k="""        plane_storage_before_dispatch(ex, info, d);"""
n=one(n,k,k+"""
    if (native_opcode == OP_DISPATCH) {
        compute_storage_prepare_outputs(ex, info, d);
        compute_storage_retain_reads(ex, info, d, nd);
    }""")
k="static void plane_sample_issued(VkExec *ex);"
n=one(n,k,k+"""
static void compute_storage_read_issued(VkExec *ex);
static int compute_storage_output_issued(VkExec *ex, VkImage image);""")
put("vk_exec_draw.c",n)

(HERE/"lane.json").write_text(json.dumps({"parent_exe_sha256":PIN["sha256"],"layout_changes":False,
    "files":dict(sorted(FILES.items()))},indent=2)+"\n",encoding="utf8")
print(PIN["sha256"][:8],len(FILES),"exact compute storage paths")
