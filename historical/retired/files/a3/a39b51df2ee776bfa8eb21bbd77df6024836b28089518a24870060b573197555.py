"""Exercise the exact registered native sample selector and its finite read receipt."""
import os
from pathlib import Path
import subprocess
import tempfile

from ordered_graphics_feedback_check import function

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ["CC"]

STUBS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t VkImage;
typedef struct {uint64_t scene,ordinal;} RcRegistryPosition;
typedef struct {int id;} RcInterval;
typedef struct {uint64_t serial; struct {int target,format,width,height;} d;
                struct {uint64_t size;} L;} tex_t;
typedef struct {int set_format,set_target,set_levels,set_layers,set_dsmode,set_swizzle;
                int format,target,base_level,nlevels,min_layer,nlayers,swz[4];} view_t;
typedef struct {VkImage image; int gpu_owned,gone,usage,type,view_type,levels,layers,depth,aspect,samples,skip;
                uint32_t width,height;} VkTexImage;
typedef int TexKey;
typedef struct {tex_t descriptor; struct {uint64_t id;} handle;} TextureRegistration;
typedef struct Tex {
    VkTexImage pub;
    tex_t t;
    TexKey key;
    int released,retiring,superseded,overwritten;
    unsigned alias_full_count;
    const RcInterval *alias_full_demand;
} Tex;
typedef struct {TextureRegistration *registration; Tex *entry; view_t view; int finalized;} TexSlot;
typedef struct {uint64_t registration; int native_slot,canonical,projected;} VkTextureReadKey;
typedef struct {const VkTexImage *image; view_t view; int has_view,native_slot,historical;
                uint64_t registration; int canonical,projected;} VkTextureSample;
typedef enum {VK_TEXTURE_SAMPLE_READY, VK_TEXTURE_SAMPLE_PREPARE,VK_TEXTURE_SAMPLE_FALLBACK,
              VK_TEXTURE_SAMPLE_ABSENT,VK_TEXTURE_SAMPLE_GONE} VkTextureSampleStatus;
enum {VK_TEXTURE_REGISTRATION_CURRENT=0,VK_TEXTURE_REGISTRATION_EXACT=1,VK_TEXTURE_REGISTRATION_GONE=-2,
      VK_TEXTURE_REGISTRATION_ABSENT=-1,VK_TEXTURE_READ_REQUIRED=1,VK_TEXTURE_READ_FORCE_COMPAT=2,
      VK_TEXTURE_BINDING_SOURCE=2,VK_IMAGE_USAGE_SAMPLED_BIT=1,VK_IMAGE_TYPE_2D=2,VK_IMAGE_VIEW_TYPE_2D=3,
      NVN_TEXTURE_TARGET_2D=4,VK_IMAGE_ASPECT_COLOR_BIT=5,VK_NULL_HANDLE=0};

static TextureRegistration record = {{81,{4,63,1280,720},{0x3c0000}},{12058}};
static RcInterval meaningful[] = {{1},{2}};
static Tex donor = {{71,1,0,1,2,3,1,1,1,5,1,0,1280,720},{81,{4,63,1280,720},{0x3c0000}},63,
                    0,0,0,0,2,meaningful};
static TexSlot tslots[1] = {{&record,&donor,{.set_format=1,.format=63},0}};
static RcRegistryPosition at = {5936,1042};
static unsigned legacy_selects,legacy_receipts,coverage_checks;
static int covering=1, mapped=1, retired=0;
static struct {unsigned calls;} binding_path;

static RcRegistryPosition vk_exec_resource_position(void){return at;}
static void *rc_registry_runtime(void){return NULL;}
static int rc_registry_position_valid(RcRegistryPosition read){return read.scene && read.ordinal;}
static int rc_registry_native_image_covers(void *r,uint64_t image,const RcInterval *d,uint32_t n,RcRegistryPosition p){
    (void)r;
    coverage_checks++;
    return covering && image == 71 && d == meaningful && n == 2 && p.scene == 5936 && p.ordinal == 1042;
}
static const Tex *image_alias_sample_entry_locked(const TexSlot *slot,int native){assert(native==0);return slot->entry;}
static int image_alias_source_current(const Tex *e){return e==&donor && mapped;}
static void make_key(const tex_t *d,TexKey *key){*key=d->d.format;}
static int same_but_swizzle(const TexKey *a,const TexKey *b){return *a==*b;}
static void slot_result_view(const TexSlot *s,const Tex *e,view_t *v,int *hv){
    assert(e==&donor);*v=s->view;*hv=1;
}
static const TexSlot *texture_read_key_slot(VkTextureReadKey key){
    return !retired && key.native_slot == 0 && key.registration==record.handle.id ? tslots : NULL;
}
static int texture_registration_resolve(int logical,const TextureRegistration **history,int *native){
    assert(logical==4688);*history=NULL;*native=0;return VK_TEXTURE_REGISTRATION_CURRENT;
}
static int texture_history_sample_locked(int logical,VkTextureSample *sample,int *native,int recording){
    const TextureRegistration *history;
    (void)sample;(void)recording;
    return texture_registration_resolve(logical,&history,native);
}
static VkTextureSampleStatus vk_texture_sample_query_locked(int native,VkTextureSample *out){
    (void)native;(void)out;return VK_TEXTURE_SAMPLE_FALLBACK;
}
static VkTextureSampleStatus texture_sample_prepare_locked(int native,VkTextureSample *out,int optional){
    (void)native;(void)out;(void)optional;assert(0);return VK_TEXTURE_SAMPLE_GONE;
}
static void vk_texture_sample_use_locked(const VkTextureSample *out){(void)out;assert(0);}
static const VkTexImage *texture_by_slot_locked(int native,view_t *view,int *hv,VkTextureSampleStatus *status){
    assert(native==0 && *status==VK_TEXTURE_SAMPLE_FALLBACK);
    legacy_selects++;slot_result_view(tslots,&donor,view,hv);return &donor.pub;
}
static uint64_t texture_slot_registration(int native){assert(native==0);return record.handle.id;}
static int texture_registration_source_attach(TexSlot *s,Tex *e){(void)s;(void)e;assert(0);return 0;}
static int texture_read_key_compatibility(const TexSlot *s,int n){return s==tslots&&n==0;}
static int vk_texture_binding_receipt_locked(int id,VkImage expected,RcRegistryPosition *edge){
    (void)edge;legacy_receipts++;return id==0&&expected==71;
}
static int vk_texture_binding_schedule_locked(int id,VkImage expected,RcRegistryPosition *edge){
    return vk_texture_binding_receipt_locked(id,expected,edge);
}
static Tex *texture_read_key_image(const TexSlot *s,VkImage e){(void)s;(void)e;return NULL;}
static int source_binding_receipt(Tex *e,RcRegistryPosition *p){(void)e;(void)p;return 0;}
static int texture_binding_schedule(Tex *e,VkImage i,RcRegistryPosition *p,int proof){
    (void)e;(void)i;(void)p;return proof;
}
"""

CASE = r"""
static void remains_legacy(VkTextureSample *sample) {
    assert(vk_texture_select_sample_locked(4688,0,sample)==VK_TEXTURE_SAMPLE_FALLBACK && !sample->projected);
    assert(vk_texture_resolve_sample_locked(4688,VK_TEXTURE_READ_REQUIRED,sample)==VK_TEXTURE_SAMPLE_FALLBACK &&
           !sample->projected && !sample->registration);
}

int main(void){
    VkTextureSample sample;
    assert(vk_texture_resolve_sample_locked(4688,VK_TEXTURE_READ_FORCE_COMPAT|VK_TEXTURE_READ_REQUIRED,&sample)
           ==VK_TEXTURE_SAMPLE_FALLBACK && !sample.projected);
    assert(legacy_selects==1 && coverage_checks==0);
    assert(vk_texture_select_sample_locked(4688,0,&sample)==VK_TEXTURE_SAMPLE_READY);
    assert(vk_texture_resolve_sample_locked(4688,VK_TEXTURE_READ_REQUIRED,&sample)==VK_TEXTURE_SAMPLE_READY);
    assert(legacy_selects==1 && sample.projected && !sample.canonical && sample.image==&donor.pub);
    const VkTextureReadKey key = {sample.registration,sample.native_slot,0,1};
    VkTexImage earlier = *sample.image;
    assert(key.registration==12058 && sample.view.set_format && sample.view.format==63);
    assert(vk_texture_projected_sample_receipt_locked(key,71,&sample) && sample.projected && sample.image == &donor.pub);
    RcRegistryPosition edge = {0};
    assert(vk_texture_resolved_receipt_locked(key,71,&edge)==VK_TEXTURE_BINDING_SOURCE);
    assert(edge.scene==5936 && edge.ordinal==1043);
    assert(vk_texture_resolved_schedule_locked(key,71,&edge)==VK_TEXTURE_BINDING_SOURCE);
    assert(!vk_texture_resolved_receipt_locked(key,70,NULL));
    assert(!vk_texture_resolved_receipt_locked(key,0,NULL));

    covering=0;  // Later overlapping authoritative writer, or only a partial projected winner.
    assert(!vk_texture_resolved_receipt_locked(key,71,NULL) && !vk_texture_resolved_schedule_locked(key,71,NULL));
    remains_legacy(&sample);
    covering=1;
    donor.alias_full_count=0; remains_legacy(&sample); donor.alias_full_count=2;
    donor.alias_full_count=1; remains_legacy(&sample); donor.alias_full_count=2;
    donor.released=1; remains_legacy(&sample); donor.released=0;
    donor.overwritten=1; remains_legacy(&sample); donor.overwritten=0;
    donor.retiring=1; remains_legacy(&sample); donor.retiring=0;
    donor.superseded=1; remains_legacy(&sample); donor.superseded=0;
    donor.pub.gone=1; remains_legacy(&sample); donor.pub.gone=0;
    donor.t.serial++; remains_legacy(&sample); donor.t.serial--;
    donor.pub.samples=2; remains_legacy(&sample); donor.pub.samples=1;
    donor.pub.width--; remains_legacy(&sample); donor.pub.width++;
    tslots[0].view.format=56; remains_legacy(&sample); tslots[0].view.format=63;
    tslots[0].view.set_levels=1; tslots[0].view.base_level=1;
    remains_legacy(&sample); tslots[0].view.set_levels=0;
    mapped=0; remains_legacy(&sample); mapped=1;
    at.ordinal=1044; remains_legacy(&sample); at.ordinal=1042;
    assert(!legacy_receipts && !memcmp(&earlier,&donor.pub,sizeof earlier));

    record.handle.id++;
    assert(!vk_texture_resolved_receipt_locked(key,71,NULL));
    assert(vk_texture_resolve_sample_locked(4688,VK_TEXTURE_READ_REQUIRED,&sample)==VK_TEXTURE_SAMPLE_READY);
    assert(sample.registration==12059);
    retired=1;
    assert(!vk_texture_projected_sample_receipt_locked(key,71,&sample) && !legacy_receipts);
    puts("current GPU sampled image used once, ordered whole-view proof preserved, stale and incomplete refusals");
}
"""


def main():
    source = (ROOT / "runtime/vk_texture.c").read_text(encoding="utf-8")
    selected = "\n".join(function(source, name) for name in (
        "image_alias_sample_entry_stale", "texture_projected_sample_locked",
        "vk_texture_projected_sample_receipt_locked", "vk_texture_select_sample_locked",
        "vk_texture_resolve_sample_locked", "vk_texture_resolved_receipt_locked",
        "vk_texture_resolved_schedule_locked"))
    with tempfile.TemporaryDirectory(prefix="projected-sample-") as temp:
        directory = Path(temp)
        c = directory / "test.c"
        c.write_text(STUBS + selected + CASE, encoding="utf-8")
        executable = directory / ("test.exe" if os.name == "nt" else "test")
        subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fsanitize-trap=all", str(c), "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()

