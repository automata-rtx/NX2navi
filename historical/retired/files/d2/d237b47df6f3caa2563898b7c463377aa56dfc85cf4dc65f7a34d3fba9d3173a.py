"""Mode24's expected physical sources, independent of the native pixel oracle."""
import re

_HEX = r"(?:0[xX])?[0-9A-Fa-f]+"
_SEED = re.compile(
    rf"raw-only donor seed completed VkBuffer ({_HEX}) allocation {_HEX} publication (\d+) incarnation (\d+) offset ({_HEX}) "
    r"bytes (\d+) scene (\d+) mapping (\d+) backing (\d+); old CPU upload poisoned, physical readback exact"
)
_IMAGES = re.compile(
    rf"identity-view ClearTexture actual VkImage ({_HEX}) regional T2T retained it, writers (\d+)/(\d+)/(\d+)/(\d+)"
)
_RAW = re.compile(
    r"alias raw fragment demand (\d+) baseline (\d+) read (\d+)/(\d+) output (\d+)/(\d+) "
    rf"VkBuffer ({_HEX}) allocation (\d+) incarnation (\d+) offset ({_HEX}) size ({_HEX}) "
    rf"mapping (\d+) backing (\d+) offset ({_HEX})"
)
_RAW_OFFSETS = (0x46B0, 0x46F0, 0x47B0, 0x47F0, 0x4EB0, 0x4EF0, 0x4FB0, 0x4FF0)


def raw_fragments(log):
    fragments = []
    for marker in _RAW.finditer(log):
        demand, baseline, read_scene, read_op, scene, ordinal = map(int, marker.groups()[:6])
        buffer, allocation, incarnation, offset, size, mapping, backing, backing_offset = marker.groups()[6:]
        fragments.append(dict(demand=demand, baseline=baseline, read=[read_scene, read_op], output=[scene, ordinal],
            buffer=int(buffer, 16), allocation=int(allocation), incarnation=int(incarnation), offset=int(offset, 16),
            size=int(size, 16), mapping=int(mapping), backing=int(backing), backing_offset=int(backing_offset, 16)))
    return fragments


def verify_mode24(log):
    seed_match = _SEED.search(log)
    image_match = _IMAGES.search(log)
    fragments = raw_fragments(log)
    evidence = dict(fragments=fragments, buffer_bytes=sum(fragment["size"] for fragment in fragments), valid=False)
    if not seed_match or not image_match:
        return evidence
    seed_buffer, publication, incarnation, seed_offset, seed_size, seed_scene, mapping, backing = seed_match.groups()
    image, *writers = image_match.groups()
    seed = dict(buffer=int(seed_buffer, 16), allocation=int(publication), incarnation=int(incarnation),
        offset=int(seed_offset, 16), size=int(seed_size), scene=int(seed_scene), mapping=int(mapping), backing=int(backing))
    evidence.update(seed=seed, image=int(image, 16), writers=list(map(int, writers)))
    evidence["valid"] = (
        (seed["offset"], seed["size"], seed["incarnation"]) == (0x3FF0, 4128, 0)
        and all(seed[key] for key in ("buffer", "allocation", "mapping", "backing"))
        and evidence["image"] != 0 and evidence["writers"] == [0, 0, 1, 2]
        and evidence["buffer_bytes"] == 128
        and tuple(sorted(fragment["offset"] for fragment in fragments)) == _RAW_OFFSETS
        and all(fragment["size"] == 16 and fragment["offset"] == fragment["backing_offset"] for fragment in fragments)
        and all(all(fragment[key] == seed[key] for key in ("buffer", "allocation", "incarnation", "mapping", "backing"))
                for fragment in fragments)
        and all(fragment["output"] == [seed["scene"], 5] and fragment["output"] < fragment["read"]
                for fragment in fragments)
        and len({tuple(fragment["read"]) for fragment in fragments}) == 1
    )
    return evidence


_PLACEMENT_SEED = re.compile(
    rf"placement raw first-LOAD seed scene (\d+) VkBuffer ({_HEX}) publication (\d+) incarnation (\d+) "
    rf"offset ({_HEX}) pixels (\d+); original host bytes poisoned"
)


def verify_mode25(log):
    rows = raw_fragments(log)
    match = _PLACEMENT_SEED.search(log)
    evidence = dict(fragments=rows, valid=False)
    if not match:
        return evidence
    scene, buffer, publication, incarnation, offset, pixels = match.groups()
    scene, buffer, publication, incarnation, offset, pixels = (
        int(scene), int(buffer, 16), int(publication), int(incarnation), int(offset, 16), int(pixels))
    fits = [row for row in rows if row["buffer"] == buffer and row["allocation"] == publication
            and row["incarnation"] == incarnation == 0 and row["output"] == [scene, 7]
            and row["output"] < row["read"] and row["offset"] == row["backing_offset"]
            and offset <= row["offset"] < offset + pixels and row["size"] > 0]
    for read in sorted({tuple(row["read"]) for row in fits}):
        at = offset
        for row in sorted((row for row in fits if tuple(row["read"]) == read), key=lambda row: row["offset"]):
            if row["offset"] != at:
                break
            at += row["size"]
        else:
            if at == offset + pixels and (offset, pixels) == (0x30000, 8192):
                evidence.update(valid=True, exact_seed_read=read, exact_seed_bytes=pixels)
                break
    return evidence
