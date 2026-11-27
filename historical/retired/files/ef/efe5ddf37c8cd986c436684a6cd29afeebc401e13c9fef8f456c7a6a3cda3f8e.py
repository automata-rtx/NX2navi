"""Check production pin ownership through copy retirement and event cancellation."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CMD = (ROOT / 'runtime/nvn_api_cmd.c').read_text()
PLAN = (ROOT / 'runtime/nvn_parent_plan.h').read_text()
EXEC = (ROOT / 'runtime/vk_exec.c').read_text()


def section(source, start, stop):
    first = source.index(start)
    return source[first:source.index(stop, first)]


PREFIX = r'''
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include "nvn_hmap.h"
typedef struct { uint64_t serial, address; } tex_t;
typedef tex_t NVNtexture;
typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
#define plat_mutex_lock_shared plat_mutex_lock
#define plat_mutex_unlock_shared plat_mutex_unlock
static void plat_mutex_lock(PlatMutex *m) { assert(!*m); *m = 1; }
static void plat_mutex_unlock(PlatMutex *m) { assert(*m); *m = 0; }
#define RP_SCOPE(...)
#define RP_VALUE(...)
#define NX2NAVI_REPLAY_PHASES 0
#define NVN_PIN_AGE 1200
static const char *cfg_get(const char *name) { (void)name; return NULL; }
static void rt_log(const char *message, ...) { (void)message; }
static void rt_fatal(const char *message, ...) { fputs(message, stderr); abort(); }
typedef struct { uint32_t op, size; } op_hdr;
enum { OP_BEGIN, OP_CLEAR_TEX, OP_END };
#define PIN_OPS (1ull << OP_CLEAR_TEX)
static const op_hdr *nvn_op_first(uint64_t handle) { return (const void *)(uintptr_t)handle; }
static const op_hdr *nvn_op_next(const op_hdr *op) { return (const void *)((const char *)op + op->size); }
static const void *nvn_op_payload(const op_hdr *op) { return op + 1; }
static int op_pins(unsigned op, const void *payload, const tex_t **out) {
    assert(op == OP_CLEAR_TEX);
    *out = *(const tex_t *const *)payload;
    return 1;
}
typedef int NvnRecordSpan;
typedef int NvnExecStep;
typedef int NvnFrontStep;
typedef int VkTextureRegistrationScope;
typedef int p_bind_buf;
typedef struct { const tex_t *color[8], *depth; } p_set_rt;
static uint64_t replayed, vk_exec_submit_seq;
static uint64_t gfx_replayed_submits(void) { return replayed; }
static VkTextureRegistrationScope *vk_exec_texture_registration_scope(void) { return NULL; }
static VkTextureRegistrationScope *vk_texture_registration_scope_retain(VkTextureRegistrationScope *s) { return s; }
static void vk_texture_registration_scope_end(VkTextureRegistrationScope *s) { assert(!s); }
'''

MAIN = r'''
typedef struct { op_hdr begin, clear; const tex_t *texture; op_hdr end; } Clear;
static int releases, last_release;
static void release_owner(void *arg) {
    assert(!pin_lock && !copy_lock);
    releases++;
    last_release = *(int *)arg;
}

int main(void) {
    tex_t old = {41, 0x4000}, replacement = {42, 0x4000};
    const tex_t *pin = tex_pin(&old);
    const tex_t *next = tex_pin(&replacement);
    int owner = 100, newer_owner = 200;
    assert(!nvn_texture_pin_attach(&old, &owner, release_owner));
    assert(nvn_texture_pin_attach(pin, &owner, release_owner));
    assert(!nvn_texture_pin_attach(pin, &newer_owner, release_owner));
    assert(nvn_texture_pin_attach(next, &newer_owner, release_owner));
    assert(!nvn_texture_pin_attachment(&old));
    assert(nvn_texture_pin_attachment(pin) == &owner && nvn_texture_pin_attachment(next) == &newer_owner);
    assert(!nvn_texture_pin_retain_attachment(old.serial, &newer_owner));
    const tex_t *producer_pin = nvn_texture_pin_retain_attachment(old.serial, &owner);
    assert(producer_pin == pin);

    copy_prefix *pf = calloc(1, sizeof *pf + sizeof(Clear));
    assert(pf);
    *pf = (copy_prefix){.bytes = sizeof(Clear), .magic = 1, .used_at = 17, .pins = 1};
    Clear *bytes = (void *)(pf + 1);
    *bytes = (Clear){{OP_BEGIN, sizeof(op_hdr)}, {OP_CLEAR_TEX, sizeof(op_hdr) + sizeof pin},
                    pin, {OP_END, sizeof(op_hdr)}};
    assert(copy_pin_refs(pf, 1) == 1);
    const uint64_t handle = (uintptr_t)bytes;
    nvn_hm_put(&copy_live, &handle, pf);
    Cont *c = cont_new(&handle, 1, 0, &bytes->clear);
    assert(c->pin_leases[0] == pf && pf->plan_readers == 1 && c->h[0] != handle);
    assert(*(const tex_t *const *)nvn_op_payload(c->at) == pin);

    // The game released the command and replay reached its original fence. A parked event keeps its pin counted.
    nvn_hm_del(&copy_live, &handle);
    pf->magic = 0;
    zombie_add(pf);
    replayed = 17;
    doom_free(zombie_sweep(replayed, NULL));
    assert(nzombies == 1);
    uint64_t now = NVN_PIN_AGE + 90;
    nsubmits = now;
    nvn_pins_sweep(now, &next, 1);
    assert(!releases && nvn_texture_pin_attachment(pin) == &owner);

    // Canceling a continuation drops the original copy exactly once. A later pin sweep retires only its owner.
    cont_free(c);
    assert(nzombies == 0);
    nvn_pins_sweep(now + NVN_PIN_AGE, &next, 1);
    assert(!releases && nvn_texture_pin_attachment(producer_pin) == &owner);
    nsubmits = now + NVN_PIN_AGE;
    nvn_texture_pin_release(producer_pin);
    nvn_pins_sweep(now + 2 * NVN_PIN_AGE, &next, 1);
    assert(releases == 1 && last_release == 100 && nvn_texture_pin_attachment(next) == &newer_owner);
    nvn_texture_pin_attachments_clear();
    nvn_texture_pin_attachments_clear();
    assert(releases == 2 && last_release == 200 && !nvn_texture_pin_attachment(next));
    nvn_pins_sweep(now + 3 * NVN_PIN_AGE, NULL, 0);
    assert(!pins_live && releases == 2);
    puts("texture pins: same-address serial isolation, event copy lease, sweep and shutdown passed");
}
'''

parts = [
    section(CMD, 'typedef struct {\n    tex_t t;', '// (flatten_recording, pin_refs)'),
    section(CMD, 'static void pin_ref(', '// ---------- recording copies'),
    section(CMD, 'typedef struct {\n    uint64_t magic, bytes,', 'int nvn_record_uniform_offsets('),
    section(CMD, 'static void zombie_add(', 'int nvn_handle_live('),
    section(CMD, 'static copy_prefix *copy_find_submitted(', 'uint64_t nvn_submission_handle_bytes('),
    section(PLAN, 'static void plan_drop_readers(', 'static void parent_plan_release('),
    section(CMD, 'void *nvn_record_retain_pins(', '// Validate newly recorded bytes'),
    section(EXEC, 'typedef struct Cont {', 'static struct { uintptr_t q;'),
    section(EXEC, 'static Cont *cont_new(', 'void vk_exec_discard_held('),
]
with tempfile.TemporaryDirectory() as tmp:
    directory = Path(tmp)
    source = directory / 'texture_pin_attachment_check.c'
    binary = directory / 'texture_pin_attachment_check.exe'
    source.write_text(PREFIX + '\n'.join(parts) + MAIN)
    cc = Path(os.environ.get('CC', 'clang'))
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get('PATH', ''))
    subprocess.run([str(cc), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-Wno-unused-variable', '-fsanitize=undefined', '-fsanitize-trap=all',
                    '-I', str(ROOT / 'runtime'), str(source), '-o', str(binary)], env=env, check=True)
    subprocess.run([str(binary)], env=env, check=True)
