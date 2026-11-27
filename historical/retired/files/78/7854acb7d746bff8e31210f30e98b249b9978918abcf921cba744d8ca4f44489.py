"""Exercise actual recorder position and finite pool proof against real producer declarations."""
from pathlib import Path
import os
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tests'))
from bind_recipe_check import function

exec_source = (ROOT / 'runtime/vk_exec.c').read_text()
draw_source = (ROOT / 'runtime/vk_exec_draw.c').read_text()
order = re.search(r'static struct \{[^\n]+\} pool_order;', draw_source).group()
prefix = r'''
#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime unused_registry_runtime
#include "resource_core_registry.c"
#undef rc_registry_runtime
#define RWT_REGION(where, region) ((void)0)
typedef struct { uint64_t fence, resource_op; } VkExec;
static VkExec *x_cur;
static RcRegistry *registry;
static RcRegistry *rc_registry_runtime(void) { return registry; }
static uint64_t mem_mapping_serial(void) { return 3; }
static uint64_t mem_protection_serial(void) { return 4; }
static uint32_t vk_texture_slots_gen(void) { return 5; }
static uint32_t vk_texture_epoch(void) { return 6; }
static uint32_t vk_sampler_gen(void) { return 7; }
static uint32_t vk_pool_kinds_used = 1u << 2;
'''
cases = r'''
int main(void) {
    registry = rc_registry_create((RcRegistryConfig){16, 16, 8});
    assert(registry);
    VkExec ex = {.fence=9, .resource_op=7};
    x_cur = &ex;
    RcRegistryPosition read = vk_exec_resource_position();
    assert(read.scene == 9 && read.ordinal == 14);
    assert(rc_registry_declare_through(registry,read) == RC_REGISTRY_OK);
    pool_order = (__typeof__(pool_order)){
        .scene=read.scene, .ordinal=read.ordinal, .authority=rc_registry_authority_epoch(registry),
        .mapping=3, .protection=4, .slots=5, .epoch=6, .samplers=7, .kinds=vk_pool_kinds_used,
    };
    assert(pool_order_current());
    ex.resource_op = 0; // Ordered input preparation returns here before validating the same planned dispatch.
    assert(!pool_order_current());
    ex.resource_op = 7;
    assert(pool_order_current());

    const RcSourceRange sampled = {1, 0x1000, 0x100};
    uint64_t ordered = rc_registry_ordered_epoch(registry);
    RcRegistryWrite future;
    RcRegistryPosition output = {read.scene, read.ordinal+1};
    assert(rc_registry_write_begin_at(registry,(RcSourceRange){1,0x4000,0x100},RC_REGISTRY_IMAGE,output,&future) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry,output) == RC_REGISTRY_OK);
    assert(rc_registry_ordered_epoch(registry) == ordered);
    assert(rc_registry_authority_epoch(registry) != pool_order.authority);
    assert(rc_registry_read_range_at(registry,sampled,read) == RC_REGISTRY_OK);
    assert(!pool_order_current()); // A finite pool recheck after declaring this later output would reject it.
    assert(rc_registry_write_cancel(registry,future) == RC_REGISTRY_OK);
    rc_registry_destroy(registry);
    puts("recording ordinal and future output declaration reproduced distinct prepared pool refusals");
}
'''
work = Path(__file__).resolve().parent
source = work / 'phase-boundary-check.c'
source.write_text('\n'.join((prefix, order, function(exec_source, 'vk_exec_resource_position'),
                             function(draw_source, 'pool_order_current'), cases)))
exe = work / 'phase-boundary-check.exe'
cc = Path(os.environ['CC'])
env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get('PATH', ''))
subprocess.run([str(cc), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', '-fsanitize=undefined',
                '-fsanitize-trap=all', '-I', str(ROOT/'runtime'), str(source), '-o', str(exe)], env=env, check=True)
subprocess.run([str(exe)], env=env, check=True)
