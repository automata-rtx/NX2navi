import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {join} from 'node:path';
import {gunzipSync} from 'node:zlib';

for (const folder of process.argv.slice(2)) {
    const log = gunzipSync(readFileSync(join(folder, 'game.log.gz'))).toString();
    const receipt = JSON.parse(readFileSync(join(folder, 'run.json'), 'utf8'));
    const movement = log.match(/segment: 'movement-start' frames (\d+)-(\d+),[^\r\n]+/);
    assert(movement && receipt.timing_scored, `Missing scored movement in ${folder}`);
    const count = movement[0].match(/pipeline creates ([\d.]+) ms \((\d+), [\d.]+ MiB, longest ([\d.]+) ms\)/);
    const prewarm = log.match(/prewarm: (\d+) records [^\r\n]+?: (\d+) pipelines built, (\d+) left to build in the background, (\d+) failed, (\d+) already built, (\d+) dropped/);
    const lb = log.match(/stage library prebuild: (\d+) compute pipelines, of which (\d+) stay/);
    assert(prewarm && lb, `Missing startup evidence in ${folder}`);
    const checkpoints = [];
    let frame;
    for (const line of log.split(/\r?\n/)) {
        const current = line.match(/perf: frame (\d+):/);
        if (current) frame = Number(current[1]);
        if (!line.includes('pipeline-cache.bin hits at a save of')) continue;
        const kinds = {};
        for (const m of line.matchAll(/(pipelines|libraries|compute) (\d+) of (\d+) \(\d+%; avg ([\d.]+) ms from the file, ([\d.]+) ms otherwise\)/g)) {
            const hits = +m[2], total = +m[3];
            kinds[m[1]] = {hits, total, estimatedDriverMs: hits * +m[4] + (total - hits) * +m[5]};
        }
        checkpoints.push({previousReportedFrame: frame, ...kinds});
    }
    const demands = [...log.matchAll(/compute pipelines created at their first dispatch: (\d+)[^\r\n]+?(\d+) were dispatched/g)].at(-1);
    console.log(JSON.stringify({
        folder,
        movement: {frames: movement.slice(1, 3).map(Number),
            wrapperMs: Number(count?.[1] ?? 0), wrapperCount: Number(count?.[2] ?? 0), longestMs: Number(count?.[3] ?? 0)},
        graphicsWarm: {records: +prewarm[1], built: +prewarm[2], remaining: +prewarm[3], failed: +prewarm[4],
            alreadyBuilt: +prewarm[5], missingShader: +prewarm[6]},
        computeWarm: {scheduled: +lb[1], keptPrefix: +lb[2], cacheOnlyTail: +lb[1] - +lb[2],
            terminal: /stage library prebuild (?:done|stopped|ended for want of commit headroom):/.test(log)},
        computeOnFirstDispatch: Number(demands?.[1] ?? NaN),
        prebuiltComputePipelinesDispatched: Number(demands?.[2] ?? NaN),
        checkpoints,
    }, null, 2));
}
