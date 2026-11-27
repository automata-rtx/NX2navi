from pathlib import Path
import sys
root=Path(sys.argv[1]); out=Path(sys.argv[2])

def edit(name,fn):
    src=(root/name).read_bytes(); s=src.decode('utf-8'); newline='\r\n' if b'\r\n' in src else '\n'; s=s.replace('\r\n','\n'); result=fn(s); assert s!=result, name
    dest=out/name; dest.parent.mkdir(parents=True,exist_ok=True); dest.write_bytes(result.replace('\n',newline).encode('utf-8'))

def once(s,a,b):
    assert s.count(a)==1, (s.count(a),a[:150]); return s.replace(a,b,1)

def wire(s):
    s=once(s,'uint8_t source_refusal, source_refusal_result;', 'uint8_t source_refusal, source_refusal_result, source_snapshot_mismatch;')
    s=once(s,'static int source_observe(Tex *e, const TextureSourceStamp *prior, TextureSourceObservation *out) {', 'static int source_observe_prior(Tex *e, const TextureSourceStamp *prior, TextureSourceObservation *out,\n                                const TextureSourceAuthority *capture) {')
    s=once(s,'    int prior_committed = prior && source_stamp_equal(prior,&e->source_stamp);','''    // A host stamp is a write-watch cutoff, not the identity of the registry observation. During copy
    // verification the fresh authority belongs to the captured bytes even if older material has the same stamp.
    int prior_committed = !capture && prior && source_stamp_equal(prior,&e->source_stamp);''')
    s=once(s,'    e->source_mapping_pins--;', '    if (!e->source_mapping_pins) return 0; // Compatibility capture cannot certify a newly selected native mapping.\n    e->source_mapping_pins--;')
    s=once(s,'    if (prior) {\n        if (prior_observed) prior_authority = e->source_authority;\n        if (prior_committed) prior_authority = rc_registry_source_access_content(source_access_anchor(e));\n    }','''    if (capture) prior_authority = *capture;
    else if (prior_committed) prior_authority = rc_registry_source_access_content(source_access_anchor(e));
    else if (prior_observed) prior_authority = e->source_authority;''')
    s=once(s,'        TextureSourceAuthority previous=prior_committed?rc_registry_source_access_content(&mapped->access[i]):mapped->observed[i];\n        if ((!prior_committed && !prior_observed) || !texture_authority_same(&previous,&mapped->next[i])) prior=NULL;', '''        TextureSourceAuthority previous = capture ? mapped->copied[i] :
            prior_committed ? rc_registry_source_access_content(&mapped->access[i]) : mapped->observed[i];
        if (!texture_authority_same(&previous, &mapped->next[i])) prior = NULL;''')
    s=once(s,'''static int source_permission_at(Tex *e, RcRegistryPosition position, RcRegistryReadObservation *out) {
    if (e->source_canonical)''','''static int source_observe(Tex *e, const TextureSourceStamp *prior, TextureSourceObservation *out) {
    return source_observe_prior(e, prior, out, NULL);
}

static int source_snapshot_verify(Tex *e, const TextureSourceStamp *before, const TextureSourceAuthority *proof) {
    enum { HOST_DIRTY = 1, SOURCE_MOVED = 2, MAPPING_CHANGED = 4, PROTECTION_CHANGED = 8,
           LINEAGE_CHANGED = 16, PROVIDER_CHANGED = 32 };
    TextureSourceObservation after;
    int state = source_observe_prior(e, before, &after, proof);
    // Release the pinned backing regardless of the post-copy outcome. The old proof must still cover
    // every actual source extent at this read; a new observation cannot certify bytes after a real write.
    int current = source_snapshot_current(e, proof);
    unsigned mismatch = 0;
    if (state != TEX_SOURCE_CLEAN) mismatch |= HOST_DIRTY;
    if (!current) mismatch |= SOURCE_MOVED;
    // The host serials may advance for other addresses. Retain the pre-copy cutoff after checking the
    // actual source range, including protection changes that would prevent publication under that cutoff.
    if (!mem_mapping_range_unchanged(e->pub.addr, e->t.L.size, before->mapping)) mismatch |= MAPPING_CHANGED;
    if (!mem_protection_range_unchanged(e->pub.addr, e->t.L.size, before->protection)) mismatch |= PROTECTION_CHANGED;
    if (after.stamp.lineage != before->lineage) mismatch |= LINEAGE_CHANGED;
    if (!content_image_eligible(e)) mismatch |= PROVIDER_CHANGED;
    e->source_snapshot_mismatch = (uint8_t)mismatch;
    return !mismatch;
}

static int source_permission_at(Tex *e, RcRegistryPosition position, RcRegistryReadObservation *out) {
    if (e->source_canonical)''')
    s=once(s,'''           e->uploaded, e->up_retry, (unsigned long long)e->pub.image);
    if (!mapping) return;''','''           e->uploaded, e->up_retry, (unsigned long long)e->pub.image);
    if (e->source_refusal == SOURCE_REFUSAL_SNAPSHOT_CHANGED)
        rt_log("vk: snapshot verification mismatch bits %#x (host/authority/mapping/protection/lineage/provider)",
               e->source_snapshot_mismatch);
    if (!mapping) return;''')
    return s

def content(s):
    return once(s,'''    TextureSourceObservation after;
    int state = source_observe(e, &obs.stamp, &after);
    int source_current=source_snapshot_current(e,&captured_authority);
    if (state != TEX_SOURCE_CLEAN ||
        !source_current || after.stamp.mapping != obs.stamp.mapping ||
        after.stamp.lineage != obs.stamp.lineage || after.stamp.protection != obs.stamp.protection ||
        !content_image_eligible(e)) {''','''    if (!source_snapshot_verify(e, &obs.stamp, &captured_authority)) {''')

edit('runtime/vk_texture.c',wire)
edit('runtime/vk_texture_content.h',content)
