enum { TEXTURE_BATCH_RECORDING, TEXTURE_BATCH_SEALED, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED };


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
static void texture_use_batch_settle(TextureUseBatch *batch, uint32_t state) {
    if (state == TEXTURE_BATCH_ABANDONED) texture_use_nodes_cancel(batch->head);
    else {
        // This proof belongs to this exact handed part. It must not advance the guest scene fence or run its
        // deferred writeback, report, event or visibility callbacks.
        if (batch->effect_part) __atomic_store_n(&batch->effect_part->completed, 1, __ATOMIC_RELEASE);
        RcLifetimeCompletion done = {0};
        texture_material_require(rc_lifetime_completion_add(&done, TEXTURE_MATERIAL_GRAPHICS_DOMAIN, batch->queue_point));
        for (TextureUseNode *p = batch->head; p;) {
            TextureUseNode *next = p->next;
            texture_use_unlink(p);
            texture_material_require(texture_material_use_submit(&p->use, batch->upload_submitted, &done));
            texture_material_require(texture_material_use_complete(&p->use, texture_uses.upload_completed, &done));
            free(p);
            texture_uses.nodes--;
            p = next;
        }
    }
    texture_uses.sealed_material_nodes -= batch->material_nodes;
    texture_native_uses_release(batch);
    free(batch);
    texture_uses.batches--;
}

static void texture_use_completed_locked(void) {
    while (texture_uses.sealed_head) {
        TextureUseBatch *batch = texture_uses.sealed_head;
        const uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
        if (state != TEXTURE_BATCH_ABANDONED &&
            (state != TEXTURE_BATCH_HANDED || batch->fence > texture_uses.completed)) break;
        texture_uses.sealed_head = batch->next;
        texture_use_batch_settle(batch, state);
    }
    if (!texture_uses.sealed_head) texture_uses.sealed_tail = NULL;
}
void vk_texture_uses_complete(uint64_t fence, uint64_t upload_completed) {
    lock();
    if (fence > texture_uses.completed) texture_uses.completed = fence;
    if (upload_completed > texture_uses.upload_completed) texture_uses.upload_completed = upload_completed;
    texture_use_completed_locked();
    content_collect(64);
    unlock();
}
void vk_texture_uses_prefix_complete(uint64_t queue_point, uint64_t upload_completed) {
    if (!queue_point) return;
    lock();
    if (upload_completed > texture_uses.upload_completed) texture_uses.upload_completed = upload_completed;
    const uint32_t open = texture_uses.open_material_nodes;
    const uint32_t sealed = texture_uses.sealed_material_nodes;
    const uint32_t publications = texture_uses.nodes - open - sealed - texture_uses.present_material_nodes;
    const uint32_t native = texture_uses.native_nodes, output = texture_uses.output_nodes;
    if (publications > texture_uses.peak_publication_material) texture_uses.peak_publication_material = publications;
    TextureUseBatch **link = &texture_uses.sealed_head, *last = NULL;
    uint32_t parts = 0;
    while (*link) {
        TextureUseBatch *batch = *link;
        const uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
        if (state != TEXTURE_BATCH_HANDED || !batch->queue_point || batch->queue_point > queue_point) {
            last = batch;
            link = &batch->next;
            continue;
        }
        *link = batch->next;
        texture_use_batch_settle(batch, state);
        parts++;
    }
    texture_uses.sealed_tail = last;
    const uint64_t prefix = ++texture_uses.prefixes;
    const uint32_t retired = sealed - texture_uses.sealed_material_nodes;
    texture_uses.retired_parts += parts;
    texture_uses.retired_material_nodes += retired;
    if ((prefix <= 8 || !(prefix % 64)) && texture_uses.prefix_reports < 192) {
        const char *trace = cfg_get("NX2NAVI_RECORDING_PART_TRACE");
        if (trace && *trace == '1') {
            texture_uses.prefix_reports++;
            rt_log("resource-core recording-part retired prefix=%llu queue_point=%llu upload_completed=%llu "
                   "parts=%u parts_total=%llu material=%u material_total=%llu native=%u output=%u "
                   "open_material=%u sealed_material=%u publication_material=%u present_material=%u remaining_sealed_material=%u "
                   "peak_single=%u peak_open=%u peak_sealed=%u peak_publication=%u peak_batches=%u peak_native=%u peak_output=%u",
                   (unsigned long long)prefix, (unsigned long long)queue_point, (unsigned long long)upload_completed,
                   parts, (unsigned long long)texture_uses.retired_parts, retired,
                   (unsigned long long)texture_uses.retired_material_nodes, native - texture_uses.native_nodes,
                   output - texture_uses.output_nodes, open, sealed, publications, texture_uses.present_material_nodes, texture_uses.sealed_material_nodes,
                   texture_uses.peak_single_part, texture_uses.peak_open_material, texture_uses.peak_sealed_material,
                   texture_uses.peak_publication_material, texture_uses.peak_batches, texture_uses.peak_native,
                   texture_uses.peak_output);
        }
    }
    content_collect(64);
    unlock();
}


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
