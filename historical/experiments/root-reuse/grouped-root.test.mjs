import assert from 'node:assert/strict';
import {GroupedProjection, reference} from './grouped-root.mjs';

const native = (address, name, extra = {}) => Object.freeze({
    address, image: name, owner: `hold-${name}`, allocation: 'alloc-1', range: `${address}-range`, placement: 'linear',
    serial: 'serial-1', direct: true, gpuOnly: true, resident: true, uploadReady: true, checkedEpoch: 1,
    namedSelected: true, retired: false, retry: false, ...extra,
});

const row = (address, registration, extra = {}) => Object.freeze({
    address, registration, watched: [address], selector: '2d', kindMask: 12, viewRecipe: registration % 3,
    isVirtual: false, retry: false, deadline: null, ...extra,
});

let test = fresh();

function fresh() {
    const table = new GroupedProjection();
    const providers = new Map();
    const blockedRanges = new Set();
    const deniedOwners = new Set();
    const unseenOwners = new Set();
    let oracle, ordinal = 0;
    let selections = 0;
    const world = {
        select(r) { ++selections; return providers.get(`${r.address}/${r.selector}`) ?? null; },
        views(r, p) { return p && !p.retired ? [`${p.image}/${p.placement}/${r.kindMask}/${r.viewRecipe}`] : ['typed-default']; },
        holdCurrent: (p) => !deniedOwners.has(p.owner),
        readAllowed: (range) => !blockedRanges.has(range),
        windowOwns: (_, p) => !unseenOwners.has(p.owner),
    };
    return {
        providers, blockedRanges, deniedOwners, unseenOwners,
        apply({addresses = [], authored = [], orderedDirty = [], cut = {}, sampler = 'sampler-1'} = {}) {
            const window = {
                authored: new Map(authored), addresses: new Set(addresses), orderedDirty: new Set(orderedDirty),
                cut: {scene: 1, ordinal: ++ordinal, previousOrdinal: ordinal - 1, complete: true, open: true, inTurn: true,
                    authority: 1, topology: 1, mapping: 1, protection: 1, textureEpoch: 1, ...cut},
                rootScope: ['pool-1', sampler, 'layout-1'],
            };
            oracle = reference(oracle, window, world);
            selections = 0;
            const result = table.apply(window, world);
            assert.deepEqual(result.publication.scope, oracle.publication.scope);
            assert.equal(result.publication.size, oracle.publication.size);
            for (let id = 0; id < 1300; id++) {
                assert.deepEqual(result.publication.read(id), oracle.publication.read(id));
                assert.equal(table.proofSerial(id), oracle.rows.get(id)?.provider?.serial);
            }
            return {...result, selections, referenceRows: oracle.examined};
        },
    };
}

const source = native('A', 'first');
test.providers.set('A/2d', source);
const initial = test.apply({authored: Array.from({length: 1281}, (_, slot) => [slot, row('A', slot + 1)])});
const a = initial.publication;
const before = a.read(5);
test.providers.set('A/2d', native('A', 'first', {serial: 'fresh-direct'}));
const retained = test.apply({addresses: ['A']});
assert.equal(retained.referenceRows, 1281);
assert.equal(retained.selections, 1);
assert.equal(retained.stats.retainedMembers, 1281);
assert.equal(retained.stats.repairedRows, 0);
assert.equal(retained.publication, a);
assert.notDeepEqual(a.read(5), a.read(6));
assert.throws(() => a.read(5).push('altered'), TypeError);

const dirty = test.apply({addresses: ['A'], orderedDirty: [15], authored: [[16, row('A', 3000, {viewRecipe: 97})]]});
assert.equal(dirty.selections, 3);
assert.equal(dirty.stats.repairedRows, 2);
assert.notDeepEqual(dirty.publication.read(16), a.read(16));
assert.deepEqual(a.read(5), before);
assert.notEqual(test.apply({sampler: 'sampler-2'}).publication, dirty.publication);

test.providers.set('A/2d', native('A', 'first', {serial: 'new-placement', allocation: 'new-allocation'}));
const moved = test.apply({addresses: ['A']});
assert.equal(moved.stats.retainedMembers, 0);
assert.equal(moved.stats.repairedRows, 1281);
assert.notEqual(moved.publication, a);

for (const [changes, gate] of [
    [{retired: true}], [{uploadReady: false}], [{retry: true}], [{gpuOnly: false}],
    [{checkedEpoch: 0}], [{namedSelected: false}], [{}, 'deniedOwners'], [{}, 'unseenOwners'], [{}, 'blockedRanges'],
]) {
    test = fresh();
    test.providers.set('A/2d', source);
    test.apply({authored: [[1, row('A', 1)], [2, row('A', 2)]]});
    test.providers.set('A/2d', native('A', 'first', {serial: 'changed', ...changes}));
    if (gate) test[gate].add(gate === 'blockedRanges' ? source.range : source.owner);
    const blocked = test.apply({addresses: ['A']});
    assert.equal(blocked.stats.retainedMembers, 0);
    assert.equal(blocked.stats.repairedRows, 2);
}

for (const cut of [{complete: false}, {inTurn: false}, {open: false}, {scene: 2}, {previousOrdinal: 0},
    {topology: 2}, {authority: 2}, {mapping: 2}, {protection: 2}]) {
    test = fresh();
    test.providers.set('A/2d', source);
    test.apply({authored: [[1, row('A', 1)], [2, row('A', 2)]]});
    assert(test.apply({addresses: ['A'], cut}).stats.full);
}

test = fresh();
test.providers.set('A/2d', source);
test.providers.set('A/cube', native('A', 'cube'));
test.apply({authored: [[0, row('A', 1)], [1, row('A', 2, {selector: 'cube'})], [2, row('A', 3, {isVirtual: true})],
    [3, row('A', 4, {watched: ['A', 'converted-range']})], [4, row('A', 5, {deadline: 99})]]});
const mixed = test.apply({addresses: ['A']});
assert.deepEqual(mixed.stats, {addressGroups: 2, retainedMembers: 2, repairedRows: 3, full: false});
assert.equal(test.apply({addresses: ['converted-range'], authored: [[4, null]]}).publication.size, 4);

// Exercise independent authorship and address churn with deterministic generated cases.
let rng = 17;
function random(limit) {
    rng = (Math.imul(rng, 1664525) + 1013904223) >>> 0;
    return rng % limit;
}
for (let index = 0; index < 160; index++) {
    const address = ['A', 'B', 'C'][random(3)];
    const selector = ['2d', 'cube'][random(2)];
    const id = random(29);
    test.providers.set(`${address}/${selector}`, native(address, `image-${random(5)}`, {serial: `serial-${index}`}));
    test.apply({addresses: [address], authored: [[id, random(7) === 0 ? null : row(address, 1000 + index, {selector})]],
        orderedDirty: [random(29)], cut: {complete: random(17) !== 0}});
}

console.log('Grouped root differential passed immutable typed slots, grouped renewals, writes, custody and ordered fallback.');
