#include <assert.h>
#include <stdio.h>
#include "vk_texture_alias_bytes.h"

const int rt_nvn_api_version[2] = {200, 0};
const char *cfg_get(const char *name) { (void)name; return NULL; }
int main(void) {
    const nvn_texdesc d = {.flags=0x8,.target=NVN_TEXTURE_TARGET_2D,.format=NVN_FORMAT_R11G11B10F,
                          .width=1280,.height=720,.depth=1,.levels=1};
    nvn_texlayout storage;
    nvn_tex_layout(&d,&storage);
    assert(storage.size==0x3c0000);
    const VkTexImage native = {.aspect=VK_IMAGE_ASPECT_COLOR_BIT,.levels=1,.layers=1,.width=1280,.height=720,.depth=1,
                               .format=VK_FORMAT_B10G11R11_UFLOAT_PACK32};
    const uint64_t base=UINT64_C(0x8000000000);
    const RcInterval mapping={.address=base,.mapping=1349,.range={1346,0,storage.size}};
    static RcInterval demands[8192];
    VkTextureAliasLayout layout;
    uint32_t count = 0;
    assert(texture_alias_layout(&d,&native,&layout));
    assert(texture_alias_clear_planes((VkImageSubresourceRange){.aspectMask=native.aspect,.levelCount=1,.layerCount=1}, &native,&layout));
    assert(texture_alias_demand(&d,&layout,&mapping,1,base,storage.size,demands,8192,&count));
    uint64_t hole = 0x349400, last = 0x34a000, bytes = 0, uncertain = 0, gaps=0;
    for (unsigned i=0;i<count;++i) {
        const RcSourceRange span=demands[i].range;
        const uint64_t end=span.offset+span.size;
        bytes+=span.size;
        if (i) { const RcSourceRange prior=demands[i-1].range; if (prior.offset+prior.size < span.offset) gaps++; }
        if (end > hole && span.offset < last) {
            printf("clear demand[%u] %#llx+%#llx intersects sample hole\n", i, (unsigned long long)span.offset,
                (unsigned long long)span.size);
            const uint64_t lo = span.offset > hole ? span.offset : hole, hi = end < last ? end : last;
            uncertain += hi-lo;
        }
    }
    printf("%u ranges, owned %#llx bytes, %llu padding gaps, actual prior clear overlaps sample hole %#llx/%#llx\n",
        count,(unsigned long long)bytes,(unsigned long long)gaps,(unsigned long long)uncertain,(unsigned long long)(last-hole));
    assert(bytes == (uint64_t)1280*720*4 && gaps);
}