from pathlib import Path
import difflib,hashlib,sys
base=Path(sys.argv[1])
name='runtime/vk_texture.c'
path=base/name
raw=path.read_bytes();s=raw.decode('utf-8').replace('\r\n','\n');prior=s

def once(a,b):
 global s
 assert s.count(a)==1,(s.count(a),a[:130]);s=s.replace(a,b,1)

once('    uint64_t native_generation;\n    uint32_t count, sample_count;',
     '    uint64_t native_generation;\n    uint32_t count, sample_count;\n    uint8_t native_check;')
field='    RcRegistryPosition source_refusal_position;'
once(field,'    uint8_t source_observe_race;\n'+field)
once('''    if (mapped->native_generation == generation) return 1;
    if (vk_mem_canonical_source_qualify(mapped->lease, e->pub.addr, e->t.L.size) != RC_REGISTRY_OK ||
        vk_mem_gen() != generation) return 0;''','''    if (mapped->native_generation == generation) return 1;
    RcRegistryResult qualification = vk_mem_canonical_source_qualify(mapped->lease, e->pub.addr, e->t.L.size);
    if (qualification != RC_REGISTRY_OK) { mapped->native_check = (uint8_t)qualification; return 0; }
    if (vk_mem_gen() != generation) { mapped->native_check = UINT8_MAX; return 0; }''')
once('''    int current=mapped?mem_backing_current(mapped->lease) && source_mapping_domain_current(e) &&
        rc_registry_source_proofs_current(r,mapped->next,mapped->count,position):texture_authority_current(r,&authority,position);
    if (!current) {''','''    int race = 0;
    if (mapped && !mem_backing_current(mapped->lease)) race = 1;
    else if (mapped && !source_mapping_domain_current(e)) race = 2;
    else if (mapped ? !rc_registry_source_proofs_current(r,mapped->next,mapped->count,position) :
                      !texture_authority_current(r,&authority,position)) race = 3;
    if (race) {
        e->source_observe_race = (uint8_t)race;''')
a='    RcRegistryPosition query = e->source_refusal == SOURCE_REFUSAL_EFFECTS ? (RcRegistryPosition){0} : position;'
once(a,'''    if (e->source_refusal == SOURCE_REFUSAL_RACE) {
        const RcRegistryReadObservation *attempt = &mapping->next[0].ordered;
        rt_log("vk: source observation cutoff miss phase %u (host mapping/native domain/registry), native check %u "
               "(255 means unrelated or overlapping native generation change during qualification), "
               "origin %llu/%llu seal %llu/%llu registry id %llu revision %llu content %llu guard %llu",
               e->source_observe_race, e->source_observe_race == 2 ? mapping->native_check : 0,
               (unsigned long long)attempt->position.scene, (unsigned long long)attempt->position.ordinal,
               (unsigned long long)attempt->sealed_through.scene, (unsigned long long)attempt->sealed_through.ordinal,
               (unsigned long long)attempt->handle.id, (unsigned long long)attempt->revision,
               (unsigned long long)attempt->content_revision, (unsigned long long)attempt->guard);
    }
'''+a)
out=Path('build/private-source-observation-attribution')/sys.argv[2]
(out/name).parent.mkdir(parents=True,exist_ok=True)
new=s.replace('\n','\r\n' if b'\r\n' in raw else '\n').encode()
(out/name).write_bytes(new)
patch=''.join(difflib.unified_diff(prior.splitlines(keepends=True),s.splitlines(keepends=True),'a/'+name,'b/'+name)).encode()
(out/'reviewed.patch').write_bytes(patch)
for label,data in [('original',raw),('new',new),('patch',patch)]: print(label,hashlib.sha256(data).hexdigest())
