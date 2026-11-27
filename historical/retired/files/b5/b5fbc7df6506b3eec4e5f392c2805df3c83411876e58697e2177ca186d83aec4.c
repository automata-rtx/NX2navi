#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include "registry.c"

static char log_text[8192];
static size_t log_length;
static unsigned log_lines;

void plat_mutex_lock(PlatMutex *mutex) {
    assert(!mutex->p);
    mutex->p = mutex;
}
void plat_mutex_unlock(PlatMutex *mutex) {
    assert(mutex->p == mutex);
    mutex->p = NULL;
}
void plat_once(PlatOnce *once, void (*fn)(void *), void *arg) {
    if (!once->state) {
        once->state = 1;
        fn(arg);
    }
}
void rt_log(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(log_text + log_length, sizeof log_text - log_length, format, args);
    va_end(args);
    assert(n > 0 && (size_t)n + 1 < sizeof log_text - log_length);
    log_length += (size_t)n;
    log_text[log_length++] = '\n';
    log_text[log_length] = 0;
    log_lines++;
}


static __attribute__((noinline)) void pair(RcRegistry *r, uint64_t addr, uint64_t off, int readback) {
    RcRegistryWrite raw = {0}, mapped = {0};
    RcInterval exact = {addr, 7, {2, off, 100}};
    assert(rc_registry_hold_begin(r,(RcSourceRange){1,addr,100},RC_REGISTRY_IMAGE,&raw)==RC_REGISTRY_OK);
    assert(rc_registry_image_hold_bind(r,raw,9)==RC_REGISTRY_OK);
    assert(rc_registry_image_hold_begin_extents(r,9,&exact,1,&mapped)==RC_REGISTRY_OK);
    if (readback) {
        RcRegistryImageWriteExtent targets[] = {{exact,mapped},{{addr,0,{1,addr,100}},raw}};
        RcSourceRange visible = {1,addr+20,40};
        assert(rc_registry_image_hold_readback(r,9,targets,2,&visible,1)==RC_REGISTRY_OK);
    } else {
        assert(rc_registry_hold_release(r,raw,0)==RC_REGISTRY_OK);
        assert(rc_registry_image_hold_release_extents(r,&mapped,1,0)==RC_REGISTRY_OK);
    }
}
int main(void) {
    RcRegistry *r=rc_registry_create((RcRegistryConfig){8,8,4});
    assert(r);
    pair(r,1200,200,1);
    pair(r,1400,400,0);
    WriterCensusRow rows[8];
    uint32_t count=0;
    for (uint32_t i=1;i<=8;i++) if (r->writers[i].id) rows[count++]=census_row(r,i,0,0,0);
    assert(count==6);
    census_show_groups(rows,count);
    assert(log_lines && strstr(log_text,"mapping 7 readback gaps 2 full retirements 1 merged both 0 size min/max 0x14/0x64"));
    assert(strstr(log_text,"unique guest range raw 3 normalized 3 matched exact 3 same transition 3 ambiguous mapping 0 unknown projection records 0"));
    rc_registry_destroy(r);
    puts("foreign census distinguishes intact retirement from actual readback gaps and pairs their exact projected ranges");
}
