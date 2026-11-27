"""Exercise the production texture/source authority bridge, including GPU stores invisible to write-watch."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CC = Path(os.environ["CC"])
source = (ROOT / "runtime/vk_texture.c").read_text()


def function(name):
    match = re.search(r"^static [^\n]*\b" + name + r"\([^;]*?\)\s*\{", source, re.M)
    if not match:
        raise RuntimeError(name)
    start = source.index("{", match.start())
    depth, end = 1, start + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


prefix = r'''
#include <assert.h>
#include <stdio.h>
#include "texture_source.h"
#define RC_REGISTRY_SINGLE_THREADED
#define rc_registry_runtime fixture_unused_runtime
#include "resource_core_registry.c"
#undef rc_registry_runtime
#define NVN_MEMORY_POOL_FLAGS_PHYSICAL 1u
#define NVN_MEMORY_POOL_FLAGS_VIRTUAL 2u
#include "resource_texture_source.h"
static RcRegistry *registry;
static RcRegistry *rc_registry_runtime(void) { return registry; }
typedef struct {uint64_t unused;} TextureBindingProof;
typedef struct {
    int released;
    int source_blocked;
    struct { uint64_t addr; } pub;
    struct { uint64_t serial; struct { uint64_t size; } L; unsigned pool_flags; } t;
    TextureSourceStamp source_stamp, source_authority_stamp;
    void *source_copy;
    TextureSourceStamp source_copy_stamp;
    TextureSourceAuthority source_copy_authority;
    RcRegistryHandle source_handle;
    RcRegistrySource source_registration;
    RcRegistryReadVersion material_version;
    RcRegistryBindingReceipt compatibility_receipt;
    RcRegistryPosition compatibility_position;
    TextureSourceAuthority source_authority, source_committed_authority;
    RcRegistryReadObservation source_read_permission;RcRegistryObservation source_maintenance_permission;
    TextureBindingProof binding_proof,pool_binding_proof;
    TextureSourceSpan *source_spans;
    uint32_t source_count, wgen, checked;
    uint64_t checked_authority;
    uint32_t source_retry_domains, source_retry_submit;
    uint8_t source_retry_source;
} Tex;
static int same_operation_write;
static int nvn_gpu_only(uint64_t address) { return address >> 63; }
static int vk_exec_effects_read_allowed(uint64_t addr,uint64_t size) { (void)addr;(void)size;return !same_operation_write; }
static RcRegistryPosition read_position;
static RcRegistryPosition vk_exec_resource_position(void) { return read_position; }
static uint32_t submit_epoch = 1;
static struct {
    unsigned observed,blocked,source_capacity,source_stale,source_other,observe_authority,observe_stale,observe_other,raced;
} resource_bridge;
static int race, passed_prior, mapped = 1;
static uint32_t watermark = 1;
static int source_spans_init(Tex *e) { return e->source_count != 0; }
static int mem_mapping_range_unchanged(uint64_t a, uint64_t n, uint64_t g) {
    (void)a; (void)n; (void)g; return mapped;
}
static int mem_protection_range_unchanged(uint64_t a, uint64_t n, uint64_t g) {
    return mem_mapping_range_unchanged(a,n,g);
}
static int vk_mem_observe_subresources(uint64_t a, uint64_t n, const TextureSourceStamp *prior,
    uint32_t epoch, const TextureSourceSpan *spans, uint32_t count, TextureSourceObservation *out) {
    (void)epoch; (void)spans;
    passed_prior = prior != NULL;
    out->stamp = (TextureSourceStamp){1, 1, 1, watermark}; // Deliberately unchanged even after a GPU store.
    if (race) rc_registry_cpu_changed(registry, (RcSourceRange){1,a,n});
    if (!prior) texture_source_all_dirty(out, count);
    return prior ? TEX_SOURCE_CLEAN : TEX_SOURCE_UNKNOWN;
}
'''

main = r'''
int main(void) {
    registry = rc_registry_create((RcRegistryConfig){32,16,4}); assert(registry);
    TextureSourceSpan span = {0,64};
    Tex e = {.pub={4096}, .t={7,{64},0}, .source_spans=&span, .source_count=1};
    TextureSourceObservation out;
    assert(source_observe(&e,NULL,&out)==TEX_SOURCE_UNKNOWN && !passed_prior);
    source_commit(&e,&out.stamp,0); assert(texture_source_stamp_valid(&e.source_stamp));
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_CLEAN && passed_prior);
    source_commit(&e,&out.stamp,0);

    RcRegistryWrite write;
    assert(rc_registry_write_begin(registry,(RcSourceRange){1,4096,64},RC_REGISTRY_BUFFER,&write)==RC_REGISTRY_OK);
    assert(rc_registry_write_submit(registry,write,1)==RC_REGISTRY_OK);
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_UNKNOWN);
    assert(!texture_source_stamp_valid(&out.stamp));
    assert(rc_registry_write_complete(registry,write,1)==RC_REGISTRY_OK);
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_UNKNOWN && !passed_prior);
    source_commit(&e,&out.stamp,0);
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_CLEAN && passed_prior);
    source_commit(&e,&out.stamp,0);

    assert(rc_registry_cpu_changed(registry,(RcSourceRange){1,8192,64})==RC_REGISTRY_OK);
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_CLEAN && passed_prior);
    source_commit(&e,&out.stamp,0);
    submit_epoch++;
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_CLEAN && passed_prior);
    source_commit(&e,&out.stamp,0);

    // Retained snapshot keeps the pre-copy proof even when a later memory observation advances its watermark.
    e.source_copy = &e;
    e.source_copy_stamp = out.stamp;
    e.source_copy_authority = e.source_authority;
    e.source_authority_stamp.generation++;
    source_commit(&e,&e.source_copy_stamp,0);
    assert(texture_source_stamp_valid(&e.source_stamp) && e.source_stamp.generation==1);
    rc_registry_cpu_changed(registry,(RcSourceRange){1,4096,64});
    source_commit(&e,&e.source_copy_stamp,0); assert(!texture_source_stamp_valid(&e.source_stamp));
    e.source_copy = NULL;
    source_observe(&e,NULL,&out); source_commit(&e,&out.stamp,0);

    // Optional admission failed after its empty observation advanced scratch state. The subsequent ordinary
    // upload takes a new, paired cutoff before copying. A raced refresh never grants a publication certificate.
    TextureSourceObservation earlier = out, scratch;
    watermark++;
    source_observe(&e,NULL,&scratch);
    TextureSourceStamp upload_cutoff = prepare_upload_observation(&e,&earlier);
    assert(upload_cutoff.generation==watermark);
    source_commit(&e,&upload_cutoff,0);assert(e.source_stamp.generation==watermark);
    race=1;upload_cutoff=prepare_upload_observation(&e,&earlier);race=0;
    source_commit(&e,&upload_cutoff,0);assert(!texture_source_stamp_valid(&e.source_stamp));
    // Owned snapshots keep their pre-copy cutoff instead of entering the noncaptured refresh path.
    source_observe(&e,NULL,&scratch);e.source_copy=&e;e.source_copy_stamp=scratch.stamp;
    e.source_copy_authority=e.source_authority;watermark++;source_observe(&e,NULL,&scratch);
    upload_cutoff=prepare_upload_observation(&e,&scratch);
    assert(upload_cutoff.generation==e.source_copy_stamp.generation);
    source_commit(&e,&upload_cutoff,0);assert(e.source_stamp.generation==watermark-1);
    e.source_copy=NULL;

    race=1;
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_UNKNOWN);
    assert(!texture_source_stamp_valid(&out.stamp)); race=0;
    assert(source_observe(&e,NULL,&out)==TEX_SOURCE_UNKNOWN);
    rc_registry_cpu_changed(registry,(RcSourceRange){1,4096,64});
    source_commit(&e,&out.stamp,0); assert(!texture_source_stamp_valid(&e.source_stamp));
    assert(source_observe(&e,NULL,&out)==TEX_SOURCE_UNKNOWN);
    mapped=0; source_commit(&e,&out.stamp,0); assert(!texture_source_stamp_valid(&e.source_stamp)); mapped=1;
    e.released=1;
    assert(source_observe(&e,NULL,&out)==TEX_SOURCE_UNKNOWN && !texture_source_stamp_valid(&out.stamp));
    // Two logical representations can observe the same guest source. Releasing one does not retire the other.
    e.released=0;
    Tex other = {.pub={4096}, .t={7,{64},0}, .source_spans=&span, .source_count=1};
    assert(source_observe(&other,NULL,&out)==TEX_SOURCE_UNKNOWN);
    source_commit(&other,&out.stamp,0);
    RcRegistryHandle shared = other.source_handle;
    assert(shared.id==e.source_handle.id);
    source_registration_release(&e);
    assert(!e.source_handle.id && !e.source_registration.id && !e.checked_authority);
    assert(source_observe(&other,&other.source_stamp,&out)==TEX_SOURCE_CLEAN);
    source_registration_release(&other);
    RcRegistryRecord record;
    assert(rc_registry_get(registry,shared,&record)!=RC_REGISTRY_OK || !record.current);
    // Guest identity replacement must not retain its predecessor's CPU certificate.
    e.t.serial=8;
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_UNKNOWN && !passed_prior);
    assert(e.source_handle.id!=shared.id);
    source_registration_release(&e);
    // An earlier draw may capture ordinary input before a declared future GPU writer; a later draw may not.
    e.t.serial=9;
    read_position=(RcRegistryPosition){2,2};
    RcRegistryWrite future;
    assert(rc_registry_write_begin_at(registry,(RcSourceRange){1,4096,64},RC_REGISTRY_BUFFER,
                                     (RcRegistryPosition){2,5},&future)==RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry,(RcRegistryPosition){2,7})==RC_REGISTRY_OK);
    assert(source_observe(&e,NULL,&out)==TEX_SOURCE_UNKNOWN && texture_source_stamp_valid(&out.stamp));
    source_commit(&e,&out.stamp,0);
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_CLEAN);
    read_position.ordinal=6;
    assert(!texture_authority_current(registry,&e.source_committed_authority,read_position));
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_UNKNOWN && e.source_blocked);
    assert(rc_registry_write_cancel(registry,future)==RC_REGISTRY_OK);
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_CLEAN && !e.source_blocked);
    source_commit(&e,&out.stamp,0);
    assert(rc_registry_handoff_through(registry,(RcRegistryPosition){2,7})==RC_REGISTRY_OK);
    read_position=(RcRegistryPosition){3,2};
    assert(rc_registry_declare_through(registry,(RcRegistryPosition){3,3})==RC_REGISTRY_OK);
    // The old position is closed, but a new observation of identical contents can reuse its memory stamp.
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_CLEAN && passed_prior);
    same_operation_write=1;
    assert(source_observe(&e,&e.source_stamp,&out)==TEX_SOURCE_UNKNOWN && e.source_blocked);
    same_operation_write=0;
    source_registration_release(&e);
    rc_registry_destroy(registry);
    puts("source registry bridge: invisible GPU writes, unrelated writes, races, publication and release passed");
}
'''

work = ROOT / "build/test"
work.mkdir(parents=True, exist_ok=True)
work.resolve().relative_to(ROOT.resolve())
env = dict(os.environ, PATH=str(CC.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="resource-source-", dir=work) as temporary:
    c = Path(temporary) / "check.c"
    upload = source.index("static void upload(Tex *e,")
    start = source.index("    TextureSourceObservation observation = {0};", upload)
    end = source.index("    uint8_t material_digest[32];", start)
    prepare = "static TextureSourceStamp prepare_upload_observation(Tex *e, const TextureSourceObservation *observed) {\n" + source[start:end] + "return cutoff;\n}\n"
    c.write_text(prefix + "\n".join(function(n) for n in ("source_registration_release", "source_registration_acquire", "source_stamp_equal", "source_observe", "source_commit")) + prepare + main)
    exe = c.with_suffix(".exe")
    subprocess.run([str(CC), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=all", "-I" + str(ROOT / "runtime"), str(c), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
