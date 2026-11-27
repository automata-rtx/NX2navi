
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { const char *def; } CfgMeta;
#define cfg_get_now getenv
static const CfgMeta *cfg_meta(const char *name) { (void)name; return NULL; }
__attribute__((noreturn)) static void rt_fatal(const char *text, const char *name) { fprintf(stderr,text,name); exit(70); }
static const char *cfg_value_now(const char *name) {
    const char *e = cfg_get_now(name);
    if (e && *e) return e;
    const CfgMeta *m = cfg_meta(name);
    if (!m) rt_fatal("cfg: %s has no row in the settings table", name);
    return m->def;
}


#define cfg_value cfg_value_now
int cfg_bool(const char *name) { return strcmp(cfg_value(name), "0") != 0; }
int vk_exec_span_trace_enabled(void) {
    static int option;
    int on = __atomic_load_n(&option, __ATOMIC_RELAXED);
    if (!on) {
        const char *value = getenv("NX2NAVI_EXEC_SPAN_TRACE");
        on = value && value[0] == '1' && !value[1] ? 2 : 1;
        __atomic_store_n(&option, on, __ATOMIC_RELAXED);
    }
    return on == 2;
}
int main(void) {
    assert(vk_exec_span_trace_enabled());
    assert(!cfg_bool("NX2NAVI_ROUTE_CADENCE_GPU"));
    assert(!cfg_bool("NX2NAVI_ROUTE_CADENCE_WORK"));
    puts("Exact cfg and probe resolved span=1, cadence GPU=0 and work=0.");
}
