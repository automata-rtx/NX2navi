import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {join} from 'node:path';
import {gunzipSync} from 'node:zlib';

const folder = process.argv[2];
assert(folder, 'Supply the archived WIP23 nx-field run directory.');
const {candidate} = JSON.parse(readFileSync(join(folder, 'streamline-comparison.json'), 'utf8'));
assert.equal(candidate.scene, 'field');
const [first, last] = candidate.reuse.frames;
assert(first >= candidate.frames[0] && last <= candidate.frames[1]);
const counters = new Map();
for (const line of gunzipSync(readFileSync(join(folder, 'game.log.gz'))).toString('utf8').split('\n')) {
    const match = line.match(/resource-core (address grouping|reuse totals|texture-indirect) frame=(\d+) /);
    if (!match || (+match[2] !== first && +match[2] !== last)) continue;
    const values = Object.fromEntries([...line.matchAll(/(\w+)=(\d+)/g)].map((m) => [m[1], +m[2]]));
    counters.set(`${match[1]}:${match[2]}`, values);
}

function delta(type) {
    const start = counters.get(`${type}:${first}`);
    const end = counters.get(`${type}:${last}`);
    assert(start && end, `Missing ${type} endpoint`);
    return Object.fromEntries(Object.keys(start).map((key) => [key, end[key] - start[key]]));
}

const group = delta('address grouping');
const address = delta('reuse totals');
const root = delta('texture-indirect');
assert.equal(group.shared_proofs, address.shared_choices);
const otherRetained = address.address_reused - group.full_proofs - group.shared_proofs;
assert(otherRetained >= 0);
const frames = last - first;
console.log(JSON.stringify({
    firstBoundary: first,
    lastBoundary: last,
    intervalFrames: frames,
    address,
    group,
    otherRetained,
    addressWatchMsPerPresent: address.address_ns / frames / 1e6,
    indirectAdmissions: root.cumulative_admitted,
    indirectRootClones: root.root_copies,
    minExistingRootReuse: root.cumulative_admitted - root.root_copies,
    namedPlanMsPerPresentWholeMovement: candidate.work_per_app_frame.named_plan_ns,
    namedInstallMsPerPresentWholeMovement: candidate.work_per_app_frame.named_install_ns,
}, null, 2));
