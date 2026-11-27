// Headless model of the named address watcher. Guest slots remain shader indices.
// Inputs represent an immutable, complete producer cut held through this operation.

function same(a, b) {
    return a.length === b.length && a.every((value, index) => value === b[index]);
}

function providerKey(p) {
    return [p.image, p.owner, p.allocation, p.range, p.placement];
}

function activeNative(p) {
    return p && p.direct && p.gpuOnly && p.resident && p.uploadReady && !p.retired && !p.retry;
}

function groupKey(row) {
    const p = row.provider;
    if (!row.registration || !activeNative(p) || !row.viewsHeld || row.isVirtual || row.retry ||
        row.deadline !== null || row.watched.length !== 1 || row.watched[0] !== row.address ||
        p.address !== row.address) return null;

    // Includes the full selector and comparison facts. Views can differ by row, but were
    // individually validated at install and all retain this exact allocation owner.
    return JSON.stringify([row.selector, row.kindMask, ...providerKey(p), p.serial]);
}

function closes(previous, next) {
    return previous && next.complete && next.open && next.inTurn && next.previousOrdinal === previous.ordinal &&
        next.scene === previous.scene && next.ordinal > previous.ordinal && next.authority === previous.authority &&
        next.topology === previous.topology && next.mapping === previous.mapping && next.protection === previous.protection;
}

function resolve(world, row) {
    const provider = world.select(row);
    return {
        ...row,
        provider,
        views: Object.freeze([...world.views(row, provider)]),
        viewsHeld: activeNative(provider) && world.holdCurrent(provider),
    };
}

function rootsEqual(a, b) {
    return (!a || !b) ? a === b : a.registration === b.registration && same(a.views, b.views) &&
        ((!a.provider || !b.provider) ? a.provider === b.provider : same(providerKey(a.provider), providerKey(b.provider)));
}

function publication(rows, previous, rootScope, dirty = rows.keys()) {
    if (previous && same(rootScope, previous.scope) && rows.size === previous.size &&
        [...dirty].every((id) => previous.matches(id, rows.get(id)))) return previous;
    const snapshot = new Map(rows);
    return Object.freeze({
        size: snapshot.size,
        scope: Object.freeze([...rootScope]),
        matches: (id, row) => rootsEqual(row, snapshot.get(id)),
        read: (slot) => snapshot.get(slot)?.views ?? [],
    });
}

// The reference enumerates installed rows for each complete affected set.
export function reference(previous, window, world) {
    const rows = new Map(previous?.rows);
    const all = !closes(previous?.cut, window.cut);
    for (const [id, row] of window.authored) {
        if (row) rows.set(id, row);
        else rows.delete(id);
    }
    const dirty = new Set(window.authored.keys());
    for (const [id, row] of rows) {
        if (all || window.orderedDirty.has(id) || row.watched.some((address) => window.addresses.has(address)))
            dirty.add(id);
    }
    for (const id of dirty) if (rows.has(id)) rows.set(id, resolve(world, rows.get(id)));
    return {rows, cut: window.cut, publication: publication(rows, previous?.publication, window.rootScope, dirty),
        examined: dirty.size};
}

export class GroupedProjection {
    #rows = new Map();
    #addresses = new Map();
    #memberships = new Map();
    #cut;
    #publication;

    #remove(id) {
        for (const member of this.#memberships.get(id) ?? []) {
            member.bucket.delete(id);
            if (member.key !== null && member.bucket.size === 0) member.index.groups.delete(member.key);
            if (!member.index.rows.size && !member.index.groups.size) this.#addresses.delete(member.address);
        }
        this.#memberships.delete(id);
        this.#rows.delete(id);
    }

    #add(id, row) {
        this.#rows.set(id, row);
        const key = groupKey(row);
        const memberships = [];
        for (const address of new Set(row.watched)) {
            if (!this.#addresses.has(address)) this.#addresses.set(address, {groups: new Map(), rows: new Set()});
            const index = this.#addresses.get(address);
            if (key === null) {
                index.rows.add(id);
                memberships.push({bucket: index.rows, index, address, key});
            } else {
                if (!index.groups.has(key)) index.groups.set(key, {rows: new Set(), stamp: row.provider.serial});
                const group = index.groups.get(key);
                group.rows.add(id);
                memberships.push({bucket: group.rows, index, address, key, group});
            }
        }
        this.#memberships.set(id, memberships);
    }

    #canKeep(group, world, cut, address) {
        const row = this.#rows.get(group.rows.values().next().value);
        const provider = world.select(row);
        if (!activeNative(provider) || provider.checkedEpoch !== cut.textureEpoch || !provider.namedSelected ||
            !same(providerKey(provider), providerKey(row.provider)) ||
            !world.holdCurrent(provider) || !world.readAllowed(provider.range, cut) ||
            // Prevent a rekeyed authored row from being attached to an earlier incarnation.
            !world.windowOwns(address, provider, cut)) return false;
        if (group.stamp !== provider.serial) group.stamp = provider.serial;
        return true;
    }

    proofSerial(id) {
        return this.#memberships.get(id)?.[0]?.group?.stamp ?? this.#rows.get(id)?.provider?.serial;
    }

    apply(window, world) {
        const stats = {addressGroups: 0, retainedMembers: 0, repairedRows: 0, full: false};
        const dirty = new Set(window.orderedDirty);
        if (!closes(this.#cut, window.cut)) {
            stats.full = true;
            for (const id of this.#rows.keys()) dirty.add(id);
        } else {
            for (const address of window.addresses) {
                const index = this.#addresses.get(address);
                if (!index) continue;
                for (const id of index.rows) dirty.add(id);
                for (const group of index.groups.values()) {
                    ++stats.addressGroups;
                    if (this.#canKeep(group, world, window.cut, address)) {
                        stats.retainedMembers += group.rows.size;
                    } else {
                        for (const id of group.rows) dirty.add(id);
                    }
                }
            }
        }
        // Authored and write/range/retry/frontier events are applied independently even when
        // address selection proved stable. In production these are the existing watch lanes.
        for (const id of window.authored.keys()) dirty.add(id);
        for (const id of dirty) {
            const row = window.authored.has(id) ? window.authored.get(id) : this.#rows.get(id);
            this.#remove(id);
            if (!row) continue;
            ++stats.repairedRows;
            this.#add(id, resolve(world, row));
        }
        this.#cut = window.cut;
        this.#publication = publication(this.#rows, this.#publication, window.rootScope, dirty);
        return {publication: this.#publication, stats};
    }
}
