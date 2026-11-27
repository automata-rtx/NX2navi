"""Exercise the production recorded-use reducer with mixed exact queue dispositions."""
from hashlib import sha256
from pathlib import Path
import json
import os
import subprocess

HERE = Path(__file__).resolve().parent
source = HERE / "part-source/runtime/vk_texture_uses.h"
body = source.read_text(encoding="utf-8")
a = body.index("static void texture_use_batch_settle(")
b = body.index("void vk_texture_effect_parts_idle(", a)
reducer = body[a:b]
a = body.index("enum { TEXTURE_BATCH_RECORDING,")
b = body.index("typedef struct TextureUseNode", a)
states = body[a:b]
stub = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct { int ticket; } TextureMaterialUse;
typedef struct TextureUseNode { struct TextureUseNode *next; TextureMaterialUse use; } TextureUseNode;
typedef struct { uint32_t completed; } TextureEffectPart;
typedef struct TextureUseBatch {
    struct TextureUseBatch *next;
    TextureUseNode *head;
    TextureEffectPart *effect_part;
    uint64_t queue_point, fence, upload_submitted;
    uint32_t handover, material_nodes;
    uint32_t native, output, sampler, buffer, bit;
} TextureUseBatch;
typedef struct { uint64_t point; } RcLifetimeCompletion;
enum { TEXTURE_MATERIAL_GRAPHICS_DOMAIN=2 };
static struct {
    TextureUseBatch *sealed_head, *sealed_tail;
    uint64_t completed, upload_completed, prefixes, retired_parts, retired_material_nodes;
    uint32_t nodes, batches, publications, native_nodes, output_nodes;
    uint32_t open_material_nodes, sealed_material_nodes, present_material_nodes, peak_publication_material;
    uint32_t prefix_reports, peak_single_part, peak_open_material, peak_sealed_material, peak_batches, peak_native, peak_output;
} texture_uses;
static uint32_t completed_material, canceled_material, native, output, sampler, buffer, retired, collecting;
static uint64_t expected_upload_submitted, expected_upload_completed;
static int held;
static void lock(void) { assert(!held++); }
static void unlock(void) { assert(held-- == 1); }
static void rt_log(const char *format, ...) { (void)format; }
static const char *cfg_get(const char *key) { (void)key; return "0"; }
static int rc_lifetime_completion_add(RcLifetimeCompletion *c, unsigned domain, uint64_t point) {
    assert(domain==TEXTURE_MATERIAL_GRAPHICS_DOMAIN && point);
    c->point=point;
    return 0;
}
static void texture_material_require(int result) { assert(!result); }
static void texture_use_unlink(TextureUseNode *node) { assert(node->use.ticket > 0); }
static int texture_material_use_submit(TextureMaterialUse *use, uint64_t upload, const RcLifetimeCompletion *done) {
    assert(use->ticket && done->point && upload == expected_upload_submitted);
    return 0;
}
static int texture_material_use_complete(TextureMaterialUse *use, uint64_t upload, const RcLifetimeCompletion *done) {
    assert(use->ticket && upload == expected_upload_completed && done->point);
    completed_material |= 1u << use->ticket;
    return 0;
}
static void texture_use_nodes_cancel(TextureUseNode *node) {
    while(node) {
        TextureUseNode *next=node->next;
        canceled_material |= 1u << node->use.ticket;
        free(node);
        texture_uses.nodes--;
        node=next;
    }
}
static void texture_native_uses_release(TextureUseBatch *batch) {
    const int handed = batch->handover == TEXTURE_BATCH_HANDED;
    assert(!handed || batch->effect_part->completed);
    assert(!(retired & batch->bit));
    retired |= batch->bit;
    native += batch->native;
    output += batch->output;
    sampler += batch->sampler;
    buffer += batch->buffer;
    texture_uses.native_nodes -= batch->native;
    texture_uses.output_nodes -= batch->output;
}
static void content_collect(uint64_t limit) { assert(held==1 && limit==64); collecting++; }
'''
main = r'''
static TextureUseBatch *append(unsigned id, uint32_t state, uint64_t point, TextureEffectPart *effect) {
    TextureUseBatch *batch=calloc(1,sizeof(*batch));
    TextureUseNode *node=calloc(1,sizeof(*node));
    assert(batch && node);
    node->use.ticket=id;
    *batch=(TextureUseBatch){.head=node,.effect_part=effect,.queue_point=point,.fence=20,.upload_submitted=90,
        .handover=state,.material_nodes=1,.native=1,.output=1,.sampler=1,.buffer=1,.bit=1u<<id};
    if (texture_uses.sealed_tail) texture_uses.sealed_tail->next=batch;
    else texture_uses.sealed_head=batch;
    texture_uses.sealed_tail=batch;
    texture_uses.nodes++;
    texture_uses.batches++;
    texture_uses.sealed_material_nodes++;
    texture_uses.native_nodes++;
    texture_uses.output_nodes++;
    return batch;
}
int main(void) {
    TextureEffectPart effect[5]={0};
    // Publication/visible-readback custody and the open new part are outside the physical proof.
    texture_uses.nodes=8;
    texture_uses.open_material_nodes=3;
    texture_uses.present_material_nodes=1;
    TextureUseBatch *unknown=append(1,TEXTURE_BATCH_SEALED,0,&effect[1]);
    append(2,TEXTURE_BATCH_HANDED,11,&effect[2]);
    TextureUseBatch *later=append(3,TEXTURE_BATCH_HANDED,13,&effect[3]);
    TextureUseBatch *abandoned=append(4,TEXTURE_BATCH_ABANDONED,0,&effect[4]);

    expected_upload_submitted=90;
    expected_upload_completed=89;
    vk_texture_uses_prefix_complete(0,100);
    assert(!retired && !texture_uses.upload_completed);
    vk_texture_uses_prefix_complete(11,89);
    assert(retired==4 && completed_material==4 && !canceled_material);
    assert(native==1 && output==1 && sampler==1 && buffer==1);
    assert(effect[2].completed==1 && !effect[1].completed && !effect[3].completed && !effect[4].completed);
    assert(texture_uses.sealed_head==unknown && unknown->next==later && later->next==abandoned);
    assert(texture_uses.sealed_tail==abandoned && !texture_uses.completed);
    assert(texture_uses.nodes==11 && texture_uses.open_material_nodes==3 && texture_uses.sealed_material_nodes==3);
    assert(texture_uses.present_material_nodes==1 && texture_uses.peak_publication_material==4);
    assert(texture_uses.prefixes==1 && texture_uses.retired_parts==1 && texture_uses.retired_material_nodes==1);

    vk_texture_uses_prefix_complete(12,70);
    assert(texture_uses.upload_completed==89 && retired==4);
    expected_upload_completed=90;
    vk_texture_uses_prefix_complete(13,90);
    assert(retired==12 && effect[3].completed && unknown->next==abandoned && native==2 && buffer==2);
    assert(!texture_uses.completed && texture_uses.retired_parts==2 && texture_uses.retired_material_nodes==2);

    // Cancellation has real terminal proof regardless of upload sequence, with no physical completion receipt.
    unknown->handover=TEXTURE_BATCH_ABANDONED;
    vk_texture_uses_complete(20,90);
    assert(texture_uses.completed==20 && retired==30 && canceled_material==18 && completed_material==12);
    assert(!texture_uses.sealed_head && !texture_uses.sealed_tail && !texture_uses.sealed_material_nodes);
    assert(texture_uses.nodes==8 && texture_uses.open_material_nodes==3 && !texture_uses.batches);
    assert(texture_uses.retired_parts==2 && collecting==4);
    puts("production reducer: earlier exact prefix, open and newer separation, independent uploads, canceled tickets, delayed guest completion");
    return 0;
}
'''
out = HERE / "host-check"
out.mkdir(exist_ok=True)
test = out / "recording-parts.c"
test.write_text(states + stub + reducer + main, encoding="utf-8")
clang = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe")
exe = test.with_suffix(".exe")
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
subprocess.run([str(clang), "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", "-fsanitize-trap=undefined",
                "-g", "-O1", str(test), "-o", str(exe)], env=env, check=True)
result = subprocess.run([str(exe)], env=env, check=True, text=True, capture_output=True)
print(result.stdout.rstrip())
(out / "recording-parts.json").write_text(json.dumps({"source_sha256": sha256(source.read_bytes()).hexdigest(),
    "test_sha256": sha256(test.read_bytes()).hexdigest(), "stdout": result.stdout.strip()}, indent=2) + "\n", encoding="utf-8")

