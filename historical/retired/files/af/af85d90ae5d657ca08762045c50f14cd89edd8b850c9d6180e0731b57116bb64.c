
#include <stdint.h>
#include <assert.h>
static int vk_exec_named_worker_coverage_enabled;
static int reports;
static void named_worker_report(void) { ++reports; }
static void named_worker_report_at_frame(int recorded, uint64_t frame) {
    if (!vk_exec_named_worker_coverage_enabled || !recorded) return;
    static _Thread_local uint64_t last;
    const uint64_t window = frame / 60;
    if (window == last) return;
    last = window;
    named_worker_report();
}
int main(void) {
    named_worker_report_at_frame(1,60);
    assert(!reports);
    vk_exec_named_worker_coverage_enabled = 1;
    named_worker_report_at_frame(0,60);
    named_worker_report_at_frame(1,59);
    assert(!reports);
    named_worker_report_at_frame(1,60);
    named_worker_report_at_frame(1,60);
    named_worker_report_at_frame(1,119);
    assert(reports == 1);
    named_worker_report_at_frame(1,120);
    assert(reports == 2);
    return 0;
}
