#include <stdint.h>
#include <assert.h>
typedef struct {
    uint64_t part, pool, authored, selection, physical, sampler;
    uint32_t index, kinds;
} VkExecNamedWorkerPublication;
static int group_chunks(uint32_t n) { return n >= 8 ? 2 : 1; }
int vk_exec_named_worker_coverage_enabled;
static _Thread_local struct {
    VkExecNamedWorkerPublication issue, current;
    uint64_t groups, candidates, draws, issued, pending, prefixes, unstable, missing, ready_draws;
    uint64_t spans, span_draws, groupable, longest, cut_edges, select_edges, physical_edges, sampler_edges, kind_edges;
    uint64_t variable_groupable;
    uint32_t length, variable_length;
    int observing, issues, issue_pending, issue_prefix;
} named_worker_coverage;

void vk_exec_named_worker_observe(VkExecNamedWorkerPublication publication, int pending, int prefix) {
    if (!named_worker_coverage.observing) return;
    named_worker_coverage.issue = publication;
    named_worker_coverage.issues++;
    named_worker_coverage.issue_pending |= pending;
    named_worker_coverage.issue_prefix |= prefix;
}

static void named_worker_span_end(void) {
    uint32_t n = named_worker_coverage.length;
    if (!n) return;
    named_worker_coverage.spans++;
    named_worker_coverage.span_draws += n;
    if (group_chunks(n) >= 2) named_worker_coverage.groupable += n;
    if (n > named_worker_coverage.longest) named_worker_coverage.longest = n;
    named_worker_coverage.length = 0;
}

static void named_worker_group_end(void) {
    named_worker_span_end();
    if (group_chunks(named_worker_coverage.variable_length) >= 2)
        named_worker_coverage.variable_groupable += named_worker_coverage.variable_length;
    named_worker_coverage.variable_length = 0;
}

static void named_worker_draw_end(int candidate) {
    int n = named_worker_coverage.issues;
    named_worker_coverage.observing = 0;
    named_worker_coverage.issued += n != 0;
    if (!candidate) return;
    if (n != 1 || named_worker_coverage.issue_pending || named_worker_coverage.issue_prefix) {
        named_worker_coverage.missing += n == 0;
        named_worker_coverage.unstable += n > 1;
        named_worker_coverage.pending += named_worker_coverage.issue_pending;
        named_worker_coverage.prefixes += named_worker_coverage.issue_prefix;
        named_worker_group_end();
        return;
    }
    VkExecNamedWorkerPublication a = named_worker_coverage.current, b = named_worker_coverage.issue;
    if (named_worker_coverage.length) {
        int cut = a.pool != b.pool || a.authored != b.authored;
        int selected = a.selection != b.selection;
        int physical = a.physical != b.physical || a.part != b.part || a.index != b.index;
        int sampler = a.sampler != b.sampler;
        int kind = a.kinds != b.kinds;
        named_worker_coverage.cut_edges += cut;
        named_worker_coverage.select_edges += selected;
        named_worker_coverage.physical_edges += physical;
        named_worker_coverage.sampler_edges += sampler;
        named_worker_coverage.kind_edges += kind;
        if (cut || selected || physical || sampler || kind) named_worker_span_end();
    }
    named_worker_coverage.current = b;
    named_worker_coverage.length++;
    named_worker_coverage.variable_length++;
    named_worker_coverage.ready_draws++;
}


static void note(VkExecNamedWorkerPublication pub, int ev) {
  named_worker_coverage.observing = 1;
  named_worker_coverage.issues = named_worker_coverage.issue_pending = named_worker_coverage.issue_prefix = 0;
  if (ev != 3) vk_exec_named_worker_observe(pub, ev == 1, ev == 2);
  if (ev == 4) vk_exec_named_worker_observe(pub, 0, 0);
  named_worker_draw_end(1);
}
int main(void) {
 VkExecNamedWorkerPublication pub = {.pool=1,.authored=2,.selection=3,.physical=4,.sampler=5,.part=6,.index=7,.kinds=1};
 for (unsigned i=0; i<9; i++) note(pub, 0);
 pub.physical++;
 for (unsigned i=0; i<3; i++) note(pub, 0);
 note(pub, 2);
 for (unsigned i=0; i<6; i++) note(pub, 0);
 pub.selection++;
 for (unsigned i=0; i<5; i++) note(pub, 0);
 named_worker_group_end();
 note(pub, 1); note(pub, 3); note(pub, 4);
 assert(named_worker_coverage.ready_draws == 23);
 assert(named_worker_coverage.groupable == 9);
 assert(named_worker_coverage.variable_groupable == 23);
 assert(named_worker_coverage.physical_edges == 1 && named_worker_coverage.select_edges == 1);
 assert(named_worker_coverage.pending == 1 && named_worker_coverage.prefixes == 1);
 assert(named_worker_coverage.missing == 1 && named_worker_coverage.unstable == 1);
 return 0;
}
