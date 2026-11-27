    if (copy->srcSubresource.aspectMask != copy->dstSubresource.aspectMask ||
        copy->srcSubresource.aspectMask != s->img->aspect ||
        copy->dstSubresource.aspectMask != d->img->aspect) return "aspect";
    if (s->img->image == d->img->image) return "same-image";
    if (s->img->type != VK_IMAGE_TYPE_2D || d->img->type != VK_IMAGE_TYPE_2D ||
        s->img->samples != 1 || d->img->samples != 1 || copy->extent.depth != 1 ||
        copy->srcSubresource.layerCount != 1 || copy->dstSubresource.layerCount != 1) return "native-shape";
    if (s->img->bound || d->img->bound || s->img->mirrored || d->img->mirrored ||
        !(s->img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(d->img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return "placement-or-usage";
    if (copy->srcSubresource.mipLevel || copy->dstSubresource.mipLevel ||
        copy->srcSubresource.baseArrayLayer || copy->dstSubresource.baseArrayLayer)
        return "unsupported-plane";
    if (!transfer_view_format(p->src, &p->sv, p->has_sv, s->img->format) ||
        !transfer_view_format(p->dst, &p->dv, p->has_dv, d->img->format)) return "view-reinterpretation";
    return NULL;
