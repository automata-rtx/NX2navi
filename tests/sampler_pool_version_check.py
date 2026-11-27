"""Check the authored sampler pool's original-cut COW lifetime without Vulkan or game data."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from bind_recipe_check import function

source = Path(os.getenv("SAMPLER_POOL_TEXTURE_SOURCE", ROOT / "runtime/vk_texture.c")).read_text(encoding="utf-8")

MODEL = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_NULL_HANDLE 0
enum { NVN_WRAP_MODE_REPEAT=1, NVN_WRAP_MODE_MIRRORED_REPEAT, NVN_MAG_FILTER_LINEAR,
       NVN_MIN_FILTER_LINEAR_MIPMAP_NEAREST, NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR,
       NVN_COMPARE_FUNC_NEVER=20, NVN_COMPARE_FUNC_LEQUAL=23, NVN_COMPARE_FUNC_ALWAYS=27 };
typedef struct {int ws, wt, cmp_mode, cmp_func, magf, minf; float lod_bias, aniso;} samp_par;
typedef uintptr_t VkSampler;
typedef struct { unsigned active; } VkCtx;
typedef struct {samp_par p; VkSampler s,sp,sc,so,sd[2];int used;} SampSlot;
typedef struct VkSamplerPoolVersion VkSamplerPoolVersion;
void vk_sampler_pool_version_retain(VkSamplerPoolVersion *);
void vk_sampler_pool_version_release(VkSamplerPoolVersion *);
static SampSlot *sslots;
static uint32_t samp_gen=1;
static int nsslots,sampler_comparison_slots;
static unsigned locked, settings=1, samplers, count;
static float config_aniso=2;
static struct {float aniso;int init;} sf;
static VkCtx *vk_ctx(void){static VkCtx c={1};return &c;}
static void lock(void){assert(!locked);locked=1;}
static void unlock(void){assert(locked);locked=0;}
static unsigned cfg_version(void){return settings;}
static float aniso_setting(void){return config_aniso;}
static void aniso_log(void){}
static void rt_log(const char *m,...){(void)m;}
static void rt_fatal(const char *m,...){(void)m;abort();}
static void sampler_features(VkCtx *c){assert(c&&locked);if(!sf.init){sf.init=1;sf.aniso=config_aniso;}}
static samp_par keys[20];
static void *nvn_hm_get(const unsigned *hm,const samp_par *k){
 assert(hm==&samplers&&locked);
 for (unsigned i=0;i<count;i++) if(!memcmp(&keys[i],k,sizeof *k))return (void *)(uintptr_t)(i+1);
 return NULL;
}
static VkSampler make_sampler(VkCtx *c,const samp_par *k){assert(c&&locked&&count<20);keys[count++]=*k;return count;}
static void nvn_hm_put(unsigned *hm,const samp_par *k,void *sampler){
 assert(hm==&samplers&&locked&&(uintptr_t)sampler==count&&!memcmp(k,&keys[count-1],sizeof *k));
}
'''

TEST = r'''
int main(void) {
    const samp_par material = {.ws=1,.wt=1,.magf=NVN_MAG_FILTER_LINEAR,
        .minf=NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR,.aniso=1,.lod_bias=.75f};
    const samp_par original = {.cmp_mode=1,.cmp_func=22,.aniso=1};
    const samp_par replacement = {.cmp_mode=1,.cmp_func=26,.aniso=1};
    vk_sampler_register(0,&original);
    vk_sampler_register(1,&material);
    samp_par late=material;
    late.lod_bias=1;
    vk_sampler_register(3,&late);
    uint32_t a,b,c;
    VkSamplerPoolVersion *old=vk_sampler_pool_version_capture(&a);
    assert(old && old->refs==2 && a==vk_sampler_gen() && vk_sampler_pool_version_generation(old)==a);
    VkSamplerPoolVersion *peer=vk_sampler_pool_version_capture(&b);
    assert(old==peer && a==b && old->refs==3);
    assert(!vk_sampler_pool_version_all_compare(old));
    // Recycle one authored ID and add a previously absent ID before lazily creating old handles.
    vk_sampler_register(0,&replacement);
    vk_sampler_register(2,&material);
    assert(sampler_comparison_slots==1);
    VkSamplerPoolVersion *fresh=vk_sampler_pool_version_capture(&b);
    assert(fresh&&fresh!=old&&a!=b&&old->refs==2&&fresh->refs==2);
    lock();
    const VkSampler old_compare=vk_sampler_pool_version_by_id_locked(old,0,1);
    const VkSampler new_compare=vk_sampler_pool_version_by_id_locked(fresh,0,1);
    assert(old_compare!=new_compare&&keys[old_compare-1].cmp_func==22&&keys[new_compare-1].cmp_func==26);
    assert(vk_sampler_pool_version_by_id_locked(old,0,-1)==old_compare);
    assert(vk_sampler_pool_version_slot_mode(old,0)==1);
    assert(vk_sampler_pool_version_slot_mode(old,1)==0);
    assert(vk_sampler_pool_version_slot_mode(old,2)<0);
    assert(vk_sampler_pool_version_slot_mode(fresh,2)==0);
    const VkSampler ordinary=vk_sampler_pool_version_by_id_locked(old,0,0);
    assert(ordinary!=old_compare&&!keys[ordinary-1].cmp_mode);
    assert(!vk_sampler_pool_version_by_id_locked(old,2,0));
    assert(!vk_sampler_pool_version_by_id_locked(old,2,1));
    const VkSampler unchanged=vk_sampler_pool_version_by_id_locked(old,1,0);
    assert(unchanged==vk_sampler_pool_version_by_id_locked(fresh,1,0));
    assert(unchanged==vk_sampler_pool_version_by_id_locked(fresh,2,0));
    const VkSampler forced_compare=vk_sampler_pool_version_by_id_locked(fresh,2,1);
    assert(keys[forced_compare-1].cmp_mode&&keys[forced_compare-1].cmp_func==NVN_COMPARE_FUNC_LEQUAL);
    unlock();
    // Both parts of effective policy advance the same generation. A later materialization must use old policy.
    config_aniso=12;
    ++settings;
    vk_sampler_aniso_live();
    vk_sampler_dlss_bias(-.5f);
    VkSamplerPoolVersion *policy=vk_sampler_pool_version_capture(&c);
    assert(policy && c==b+2 && fresh->refs==1);
    lock();
    const VkSampler effective=vk_sampler_pool_version_by_id_locked(policy,1,0);
    assert(keys[effective-1].aniso==12 && keys[effective-1].lod_bias==.25f);
    assert(keys[unchanged-1].aniso==2 && keys[unchanged-1].lod_bias==.75f);
    const VkSampler old_late=vk_sampler_pool_version_by_id_locked(old,3,0);
    const VkSampler new_late=vk_sampler_pool_version_by_id_locked(policy,3,0);
    assert(keys[old_late-1].aniso==2 && keys[old_late-1].lod_bias==1);
    assert(keys[new_late-1].aniso==12 && keys[new_late-1].lod_bias==.5f);
    assert(new_compare==vk_sampler_pool_version_by_id_locked(policy,0,1));
    assert(new_compare==vk_sampler_pool_by_id_locked(0,1));
    unlock();
    vk_sampler_pool_version_release(peer);
    assert(old->refs==1);
    vk_sampler_pool_version_release(old);
    vk_sampler_pool_version_release(fresh);
    assert(keys[old_compare-1].cmp_func==22&&keys[new_compare-1].cmp_func==26); // native objects outlive versions
    vk_sampler_pool_version_release(policy);
    vk_sampler_pool_version_release(sampler_pool_version);
    free(sslots);
    puts("sampler pool version: original/recycled/absent cells, AF and LOD, and shared version/native lifetime passed");
}
'''


def definition(name):
    match = re.search(r"^(?:static )?[^\n ]+(?: \*)? ?" + name + r"\([^;{]*\)\s*\{", source, re.M)
    if not match:
        raise RuntimeError(f"Missing sampler production definition {name}")
    return function(source[match.start():], name)


names = ("vk_sampler_pool_comparison_locked", "vk_sampler_gen", "vk_sampler_slot_registered_locked", "vk_sampler_slot_comparison_locked",
         "aniso_raised", "vk_sampler_register", "dlss_biased", "vk_sampler_dlss_bias", "vk_sampler_aniso_live",
         "sampler_for_policy", "sampler_for")
start = source.index("typedef struct {\n    samp_par parameters;\n    VkSampler sampler[2];")
end = source.index("VkSampler vk_sampler_for(", start)
text = MODEL + "\n".join(definition(name) for name in names[:6]) + "\nstatic float dlss_bias;\n"
text += "\n".join(definition(name) for name in names[6:]) + source[start:end]
text += "\n".join(definition(name) for name in ("vk_sampler_by_id_locked", "sampler_pool_parameters",
                                              "vk_sampler_pool_version_slot_mode", "vk_sampler_pool_version_all_compare",
                                              "vk_sampler_pool_version_by_id_locked", "vk_sampler_pool_by_id_locked"))
compiler = Path(os.environ["CC"])
env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ.get("PATH", ""))
with tempfile.TemporaryDirectory(prefix="sampler-pool-version-") as temporary:
    harness = Path(temporary) / "sampler_pool_version.c"
    harness.write_text(text + TEST, encoding="utf-8")
    exe = harness.with_suffix(".exe")
    subprocess.run([str(compiler), "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-fsanitize-trap=all", str(harness), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)
