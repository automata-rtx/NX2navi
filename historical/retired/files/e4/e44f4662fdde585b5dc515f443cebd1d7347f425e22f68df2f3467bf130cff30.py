"""Optional exact-offscreen sampler provenance hooks for both derivatives."""
from textwrap import indent


def inject(source, anchor, snippet):
    if source.count(anchor) != 1:
        raise ValueError(f"Missing single focused sampler seam: {anchor}")
    return source.replace(anchor, anchor + "\n" + indent(snippet.strip("\n"), "    "), 1)


def native_create(source):
    return inject(source,
        '    if (r != VK_SUCCESS) rt_fatal("vk: vkCreateSampler failed (%d)", (int)r);',
        r'''
if (getenv("NX2NAVI_PROBE_SAMPLER_PUBLICATION"))
    rt_log("sampler-native: create native=%p min=%d mag=%d mip=%d lod_min=%a lod_max=%a lod_bias=%a "
           "aniso_enable=%d max_aniso=%a unnormalized=%d compare=%d compare_op=%d wrap_s=%d wrap_t=%d "
           "wrap_r=%d border_color=%d border_r=%a border_g=%a border_b=%a border_a=%a reduction=%u "
           "mirror_clamp=%d custom_border=%d minmax=%d",
           (void *)s, (int)si.minFilter, (int)si.magFilter, (int)si.mipmapMode, si.minLod, si.maxLod,
           si.mipLodBias, (int)si.anisotropyEnable, si.maxAnisotropy, (int)si.unnormalizedCoordinates,
           (int)si.compareEnable, (int)si.compareOp, (int)si.addressModeU, (int)si.addressModeV,
           (int)si.addressModeW, (int)si.borderColor, d->border[0], d->border[1], d->border[2],
           d->border[3], (unsigned)d->reduction, sf.mirror_clamp_edge, sf.border_no_format, sf.minmax);
''')


def original_register(source):
    return inject(source,
        '    uint64_t incarnation = sampler_pool_observer_register_begin(pool, slot);',
        r'''
if (slot == 3 && getenv("NX2NAVI_PROBE_SAMPLER_PUBLICATION")) {
    const samp_par *p = &((const samp_t *)arg_p(c, 2))->p;
    rt_log("sampler-native: authored pool=%p cell=%d min=%u mag=%u lod_min=%a lod_max=%a lod_bias=%a "
           "aniso=%a compare=%u compare_op=%u wrap_s=%u wrap_t=%u wrap_r=%u border_r=%a border_g=%a "
           "border_b=%a border_a=%a reduction=%u lod_snap=%a",
           (const void *)pool, slot, (unsigned)p->minf, (unsigned)p->magf, p->lod_min, p->lod_max,
           p->lod_bias, p->aniso, (unsigned)p->cmp_mode, (unsigned)p->cmp_func, (unsigned)p->ws,
           (unsigned)p->wt, (unsigned)p->wr, p->border[0], p->border[1], p->border[2], p->border[3],
           (unsigned)p->reduction, p->lod_snap);
}
''')


def descriptor_write(source):
    return inject(source,
        'static void pool_write_to(VkDescriptorSet set, uint32_t binding, uint32_t id, VkImageView view, VkSampler samp) {',
        r'''
if (binding == 2 && id == 17 && getenv("NX2NAVI_PROBE_SAMPLER_PUBLICATION"))
    rt_log("sampler-native: image-descriptor set=%p binding=%u cell=%u view=%p image=%p",
           (void *)set, binding, id, (void *)view, (void *)PL.image[binding * VK_POOL_TEX + id]);
if (binding == VK_POOL_KINDS && id == 3 && getenv("NX2NAVI_PROBE_SAMPLER_PUBLICATION"))
    rt_log("sampler-native: compat-descriptor set=%p binding=%u cell=%u native=%p",
           (void *)set, binding, id, (void *)samp);
''')

