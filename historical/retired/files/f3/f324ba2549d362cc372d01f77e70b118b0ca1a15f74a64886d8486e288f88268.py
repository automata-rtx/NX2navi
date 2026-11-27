"""Exercise synchronous uniform-binding inheritance at the held replay caller boundary."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from bind_recipe_check import function


def section(source, first, following):
    start = source.index(first)
    return source[start:source.index(following, start + len(first))]


def main():
    replay = (ROOT / 'runtime/vk_exec.c').read_text()
    draws = (ROOT / 'runtime/vk_exec_draw.c').read_text()
    declarations = section(replay, '#define CONT_MAX', '// ---- event order trace')
    held_storage = section(replay, 'static int evo_enabled(void)', '// ---- the gate:')
    held_recording = section(replay, 'int vk_exec_held_ready(void)', '// ---- looking ahead for pipelines')
    preflight = function(replay, 'vk_exec_snapshot_preflight')
    failed = function(replay, 'vk_exec_recording_failed')
    park = section(replay, '    vk_exec_draw_update_credit_adopt(ex, &bundle->scratch);',
                   '    RP_CALL(RP_GROUP_DRAIN')
    bind_ubo = function(draws, 'op_bind_ubo')

    fixture = r'''
#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk_exec.h"

#define RP_SCOPE(...)
#define RP_VALUE(...)
#define RP_END(...)
#define RP_CALL(id, expression) (expression)

static VkExec X;
static tex_t targets[4];
static unsigned seen_rt_pins;
static int x_ready = 1, recording_failed;
static struct { const uint64_t *handles; int live, n, i; } AH;
static struct { int on; } RR;
enum { RB_HELD };
enum { VK_BR_GROUP_BUFFER };
typedef struct DrawCtx {
    uint64_t prep_dirty[1], prep_ubo[8][18], bind_gen;
} DrawCtx;
static DrawCtx draw_context;
uint64_t vk_exec_submit_seq;
uint32_t vk_exec_brk;
int vk_exec_signalled;
_Thread_local uintptr_t gfx_submit_queue;

static unsigned failures;
static void check(int condition, const char *message) {
    if (condition) return;
    fprintf(stderr, "%s\n", message);
    failures++;
}
static void check_address(uint64_t actual, uint64_t expected, const char *message) {
    if (actual == expected) return;
    fprintf(stderr, "%s (expected 0x%llx, observed 0x%llx)\n", message,
            (unsigned long long)expected, (unsigned long long)actual);
    failures++;
}
void rt_log(const char *fmt, ...) { (void)fmt; }
_Noreturn void rt_fatal(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    abort();
}
const char *cfg_get(const char *name) { (void)name; return NULL; }
int rt_knob(const char *name, const char *def) {
    assert(strcmp(name, "HELD_SYNC") == 0 && strcmp(def, "1") == 0);
    return 1;
}
int gfx_replay_async(void) { return 0; }
void vk_exec_pass_end(VkExec *ex) { assert(ex == &X); }
static void resource_targets_forget(VkExec *ex) { assert(ex == &X); }
void vk_exec_barrier(VkExec *ex) { assert(ex == &X); }
void vk_exec_draw_state_adopted(VkExec *ex) { assert(ex == &X); }
void vk_exec_draw_new_cb(void) {}
void vk_exec_event_sync(int begin) { assert(begin); }
void vk_exec_draw_update_credit_adopt(VkExec *ex, VkDrawScratchCredit **credit) {
    assert(ex == &X && credit && !*credit);
}
void vk_mem_mirror_begin(void) {}
static void runs_break(int why) { (void)why; abort(); }

enum { PW_SPLIT };
static int split_draws, part_start, n_parts;
static uint64_t part_t0;
static void group_drain(VkExec *ex, int why) { assert(ex == &X && why == PW_SPLIT); }
int vk_exec_pool_registration_needs_prefix(uint64_t fence) {
    assert(fence == vk_exec_submit_seq);
    return 0;
}
void vk_exec_pool_registration_prefix_complete(uint64_t fence) { (void)fence; abort(); }
VkCommandBuffer vk_sync_split(void) { abort(); }
VkResult vk_device_wait_idle(void) { abort(); }
void vk_device_lost_check(VkResult result, const char *where) { (void)result; (void)where; abort(); }
uint64_t kern_now_ns(void) { return 0; }
uint64_t nvn_submit_count(void) { return vk_exec_submit_seq; }
void nvn_pins_sweep(uint64_t now, const tex_t *const *keep, int count) {
    assert(now == vk_exec_submit_seq && count >= 9 && !(count % 9));
    seen_rt_pins = 0;
    for (int k = 0; k < count; ++k)
        for (unsigned i = 0; i < sizeof targets / sizeof targets[0]; i++)
            if (keep[k] == &targets[i]) seen_rt_pins |= 1u << i;
}

struct VkTextureRegistrationScope { unsigned refs, publication; };
static unsigned registration_publication = 1;
static VkTextureRegistrationScope scopes[8];
VkTextureRegistrationScope *vk_texture_registration_scope_begin(void) {
    for (unsigned i = 0; i < sizeof scopes / sizeof scopes[0]; i++) {
        if (!scopes[i].refs) {
            scopes[i].refs = 1;
            scopes[i].publication = registration_publication;
            return &scopes[i];
        }
    }
    abort();
}
static VkTextureRegistrationScope *recording_continuation;
static VkTextureRegistrationScope *vk_texture_registration_record_begin(VkTextureRegistrationScope *scope,int resumed) {
    assert(resumed && !recording_continuation);
    recording_continuation=scope?scope:vk_texture_registration_scope_begin();
    return recording_continuation;
}
static void vk_texture_registration_record_end(VkTextureRegistrationScope *scope,int resumed) {
    assert(resumed && scope==recording_continuation);
    recording_continuation=NULL;
}
VkTextureRegistrationScope *vk_texture_registration_scope_retain(VkTextureRegistrationScope *scope) {
    if (scope) {
        assert(scope->refs);
        scope->refs++;
    }
    return scope;
}
void vk_texture_registration_scope_end(VkTextureRegistrationScope *scope) {
    if (scope) {
        assert(scope->refs);
        scope->refs--;
    }
}
VkTextureRegistrationScope *vk_exec_texture_registration_scope(void) { return X.registration_scope; }

static unsigned parks, followers, reparks;
void vk_exec_evt(char what, const void *event, uint32_t value) {
    (void)event;
    (void)value;
    parks += what == 'h';
    followers += what == 'p';
    reparks += what == 'w';
}
int vk_exec_event_met(const void *payload) {
    const p_wait_event *wait = payload;
    return *wait->val == wait->value;
}

enum { UBO_STAGE = 1, UBO_SLOT = 4, UBO_SIZE = 256, A = 0x1000, B = 0x2000, C = 0x3000, D = 0x4000 };
struct VkUsnapCapture { int reserved; };
static VkUsnapCapture reservation;
static unsigned seen_bindings, seen_commands;
static unsigned address_bit(uint64_t addr) {
    assert(addr >= A && addr <= D && addr % A == 0);
    return 1u << (addr / A);
}
VkResult vk_usnap_preflight(const VkUsnapInputs *inputs, VkUsnapCapture **capture, RcAdmissionVector *peak) {
    assert(!*capture && !reservation.reserved);
    *peak = (RcAdmissionVector){0};
    seen_commands = (unsigned)inputs->nhandles;
    seen_bindings = 0;
    for (size_t i = 0; i < inputs->ninherited; i++) {
        const p_bind_buf *binding = &inputs->inherited[i];
        if (binding->stage == UBO_STAGE && binding->index == UBO_SLOT && binding->addr) {
            assert(binding->size == UBO_SIZE);
            seen_bindings |= address_bit(binding->addr);
        }
    }
    if (inputs->nhandles || inputs->ninherited) {
        reservation.reserved = 1;
        *capture = &reservation;
    }
    return VK_SUCCESS;
}
void vk_usnap_begin(VkUsnapCapture **capture, int n, uint64_t fence) {
    (void)n;
    assert(fence == vk_exec_submit_seq);
    if (*capture) {
        assert(*capture == &reservation && reservation.reserved);
        reservation.reserved = 0;
        *capture = NULL;
    }
}

static struct { uint64_t handle; unsigned refs; } records_with_pins[3];
static unsigned pin_retains, pin_releases;
void *nvn_record_retain_pins(uint64_t handle) {
    assert(handle);
    for (unsigned i = 0; i < sizeof records_with_pins / sizeof records_with_pins[0]; i++)
        if (records_with_pins[i].handle == handle) {
            records_with_pins[i].refs++;
            pin_retains++;
            return &records_with_pins[i];
        }
    return NULL;
}
void nvn_record_release_pins(void *lease) {
    if (!lease) return;
    for (unsigned i = 0; i < sizeof records_with_pins / sizeof records_with_pins[0]; i++)
        if (lease == &records_with_pins[i]) {
            assert(records_with_pins[i].refs);
            records_with_pins[i].refs--;
            pin_releases++;
            return;
        }
    abort();
}

static const p_bind_buf *watched_allocation;
static unsigned watched_releases;
static void watch_parked_ubo(const p_bind_buf *saved, uint64_t addr) {
    assert(saved && !watched_allocation);
    const p_bind_buf *binding = &saved[UBO_STAGE * 18 + UBO_SLOT];
    assert(binding->addr == addr && binding->size == UBO_SIZE);
    watched_allocation = saved;
    watched_releases = 0;
}
static void watch_free(void *allocation) {
    if (allocation && allocation == watched_allocation) {
        watched_releases++;
        watched_allocation = NULL;
    }
    free(allocation);
}
''' + failed + declarations + bind_ubo + '\n#define free watch_free\n' + held_storage + held_recording + preflight + '\n#undef free\n' + r'''

static uint64_t draw_binding[3];
static const tex_t *draw_target[3];
static unsigned draw_registration[3];
static unsigned draws_seen;
static const op_hdr *walk(VkExec *ex, const op_hdr *h, int depth, uint64_t owner) {
    assert(ex == &X && depth == 0 && owner && evo_queue);
    for (; h->op != OP_END; h = nvn_op_next(h)) {
        const void *payload = nvn_op_payload(h);
        switch (h->op) {
        case OP_BEGIN:
            break;
        case OP_BIND_UBO:
            op_bind_ubo(ex, payload);
            break;
        case OP_SET_RT:
            ex->rt = *(const p_set_rt *)payload;
            break;
        case OP_WAIT_EVENT:
            if (!vk_exec_event_met(payload)) return h;
            break;
        case OP_DRAW: {
            const p_draw *draw = payload;
            assert(evo_in && draw->first >= 0 && (unsigned)draw->first == draws_seen && draws_seen < 3);
            assert(records_with_pins[draw->first == 2].refs == 1);
            assert(ex->registration_scope);
            draw_registration[draws_seen] = ex->registration_scope->publication;
            draw_target[draws_seen] = ex->rt.color[0];
            draw_binding[draws_seen++] = ex->ubo[UBO_STAGE][UBO_SLOT].addr;
            break;
        }
        default:
            abort();
        }
    }
    return NULL;
}

static void record(uintptr_t queue, const uint64_t *handles, int n) {
    VkExec *ex = &X;
    sweep_recording_pins(ex);
    gfx_submit_queue = queue;
    VkTextureRegistrationScope *scope = vk_texture_registration_scope_begin();
    ex->registration_scope = scope;
    uint64_t fence = ++vk_exec_submit_seq;
    ex->fence = fence;
    VkReplayCaptureBundle capture = {0}, *bundle = &capture;
    RcAdmissionVector peak;
    assert(vk_exec_snapshot_preflight(handles, n, &bundle->snapshot, &peak) == VK_SUCCESS);
''' + park + r'''
    assert(!stopped && !bundle->snapshot && !bundle->scratch && !reservation.reserved);
    assert(!evo_in && !evo_queue);
    assert(ex->registration_scope == scope);
    vk_texture_registration_scope_end(scope);
    ex->registration_scope = NULL;
}

typedef struct { op_hdr h; p_bind_buf bind; } Bind;
typedef struct { op_hdr h; p_set_rt target; } Target;
typedef struct { op_hdr h; p_wait_event wait; } Wait;
typedef struct { op_hdr h; p_draw draw; uint32_t pad; } Draw;
typedef struct { op_hdr begin; Bind binding; Target target; op_hdr end; } BindCommands;

#define BEGIN {OP_BEGIN, sizeof(op_hdr)}
#define END {OP_END, sizeof(op_hdr)}
#define BIND(addr) {{OP_BIND_UBO, sizeof(Bind)}, {UBO_STAGE, UBO_SLOT, (addr), UBO_SIZE}}
#define TARGET(i) {{OP_SET_RT, sizeof(Target)}, {.n=1, .color[0]=&targets[i]}}
#define WAIT(signal) {{OP_WAIT_EVENT, sizeof(Wait)}, {.val = &(signal), .value = 1}}
#define DRAW(id) {{OP_DRAW, sizeof(Draw)}, {.first = (id)}, 0}

int main(void) {
    enum { HELD_QUEUE = 1, OTHER_QUEUE };
    X.dc = &draw_context;
    volatile uint32_t first_signal = 0, second_signal = 0;
    const BindCommands initial = {BEGIN, BIND(A), TARGET(0), END};
    const BindCommands intervening = {BEGIN, BIND(B), TARGET(1), END};
    const BindCommands later = {BEGIN, BIND(D), TARGET(3), END};
    const struct {
        op_hdr begin;
        Wait first;
        Draw read_inherited;
        Bind change;
        Target change_target;
        Wait second;
        Draw read_repeated;
        op_hdr end;
    } head = {BEGIN, WAIT(first_signal), DRAW(0), BIND(C), TARGET(2), WAIT(second_signal), DRAW(1), END};
    const struct { op_hdr begin; Draw read_follower; op_hdr end; } follower = {BEGIN, DRAW(2), END};

    uint64_t handle = (uintptr_t)&initial;
    record(HELD_QUEUE, &handle, 1);
    assert(X.ubo[UBO_STAGE][UBO_SLOT].addr == A && !vk_exec_held());

    handle = (uintptr_t)&head;
    records_with_pins[0].handle = handle;
    record(HELD_QUEUE, &handle, 1);
    assert(vk_exec_held() == 1 && parks == 1 && !draws_seen);
    assert(evq[0].head->h[0] != handle && records_with_pins[0].refs == 1);
    watch_parked_ubo(evq[0].head->parked_ubo, A);

    handle = (uintptr_t)&intervening;
    record(OTHER_QUEUE, &handle, 1);
    assert(X.ubo[UBO_STAGE][UBO_SLOT].addr == B && vk_exec_held() == 1);

    handle = (uintptr_t)&follower;
    records_with_pins[1].handle = handle;
    record(HELD_QUEUE, &handle, 1);
    assert(vk_exec_held() == 2 && followers == 1 && !draws_seen);
    assert(seen_rt_pins == 0x3); // active B and parked initial A both participate in the sweep
    assert(!evq[0].head->next->parked_ubo && records_with_pins[1].refs == 1);
    assert(!evq[0].head->next->registration_scope && evq[0].head->next->registration_deferred);

    first_signal = 1;
    record(OTHER_QUEUE, NULL, 0);
    assert(vk_exec_held() == 2 && reparks == 1 && draws_seen == 1 && seen_commands == 2);
    assert(watched_releases == 1 && !watched_allocation && !evq[0].head->parked_ubo);
    assert(pin_retains == 2 && !pin_releases && records_with_pins[0].refs && records_with_pins[1].refs);
    check((seen_bindings & address_bit(A)) != 0, "Resume preflight omitted the binding from the first wait.");
    check((seen_bindings & address_bit(B)) != 0, "Resume preflight omitted the running stream's binding.");
    check_address(draw_binding[0], A, "First resumed draw selected a different address from the binding at the wait");
    check_address(X.ubo[UBO_STAGE][UBO_SLOT].addr, B, "First resume failed to restore the caller's binding");
    assert(draw_target[0] == &targets[0] && X.rt.color[0] == &targets[1]);

    handle = (uintptr_t)&later;
    record(OTHER_QUEUE, &handle, 1);
    assert(X.ubo[UBO_STAGE][UBO_SLOT].addr == D && vk_exec_held() == 2);
    assert(seen_rt_pins == 0x6); // active B and twice parked C

    registration_publication = 7;
    second_signal = 1;
    record(OTHER_QUEUE, NULL, 0);
    assert(!vk_exec_held() && !evq[0].head && !evq[0].tail && draws_seen == 3 && seen_commands == 2);
    assert(pin_releases == 2 && !records_with_pins[0].refs && !records_with_pins[1].refs);
    check((seen_bindings & address_bit(C)) != 0 && (seen_bindings & address_bit(D)) != 0,
          "Repeated resume preflight omitted a saved or running binding.");
    check_address(draw_binding[1], C, "Repeated wait lost the binding recorded before it");
    check_address(draw_binding[2], C, "Follower did not inherit the binding left by completed held work");
    assert(draw_registration[0] == 1 && draw_registration[1] == 7 && draw_registration[2] == 7);
    check_address(X.ubo[UBO_STAGE][UBO_SLOT].addr, D, "Second resume failed to restore the caller's binding");
    assert(draw_target[1] == &targets[2] && draw_target[2] == &targets[2] && X.rt.color[0] == &targets[3]);

    assert(!n_parts && !split_draws && !part_start && !part_t0);
    assert(evo_held == 2 && evo_resumed == 3 && evo_switches == 2 && !evo_forced);

    // Canceling before a signal frees the saved initial bindings and leaves the running stream alone.
    volatile uint32_t unsignaled = 0;
    const struct { op_hdr begin; Wait wait; op_hdr end; } canceled = {BEGIN, WAIT(unsignaled), END};
    handle = (uintptr_t)&canceled;
    records_with_pins[2].handle = handle;
    record(HELD_QUEUE, &handle, 1);
    assert(vk_exec_held() == 1 && parks == 2 && !vk_exec_held_ready());
    watch_parked_ubo(evq[0].head->parked_ubo, D);

    handle = (uintptr_t)&initial;
    record(OTHER_QUEUE, &handle, 1);
    assert(vk_exec_held() == 1 && !watched_releases && watched_allocation && records_with_pins[2].refs == 1);
    vk_exec_discard_held();
    assert(!vk_exec_held() && !evq[0].head && !evq[0].tail && draws_seen == 3);
    assert(watched_releases == 1 && !watched_allocation);
    assert(pin_retains == 3 && pin_releases == 3 && !records_with_pins[2].refs);
    check_address(X.ubo[UBO_STAGE][UBO_SLOT].addr, A, "Canceling held work changed the running binding");

    for (unsigned i = 0; i < sizeof scopes / sizeof scopes[0]; i++) assert(!scopes[i].refs);
    if (failures) return 1;
    puts("snapshot held state: preflight, repeated wait, follower, caller restoration and cancellation passed");
    return 0;
}
'''

    cc = os.environ.get('CC') or shutil.which('clang')
    if not cc:
        raise SystemExit('Clang is required (set CC)')
    toolchain = Path(shutil.which(cc) or cc).resolve()
    vma = Path(os.environ.get('VMA_INCLUDE', toolchain.parent.parent / 'include' / 'vma'))
    env = dict(os.environ, PATH=str(toolchain.parent) + os.pathsep + os.environ.get('PATH', ''))
    with tempfile.TemporaryDirectory(prefix='snapshot-held-state-') as directory:
        source = Path(directory) / 'check.c'
        executable = Path(directory) / ('check.exe' if os.name == 'nt' else 'check')
        source.write_text(fixture)
        subprocess.run([str(toolchain), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-fsanitize-trap=undefined',
                        '-I' + str(ROOT / 'runtime'), '-I' + str(vma), str(source), '-o', str(executable)],
                       env=env, check=True)
        return subprocess.run([str(executable)], env=env).returncode


if __name__ == '__main__':
    raise SystemExit(main())
