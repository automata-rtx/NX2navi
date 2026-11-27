"""Retain the exact graphics preparation failure and nearby log for a matched save."""
import re

TERMINAL = re.compile(
    r"required graphics preparation failed: (?P<reason>.+?) "
    r"\(op (?P<opcode>\d+), submission (?P<submission>\d+), operation (?P<operation>\d+)\)"
)
DETAIL = re.compile(
    r"(?P<owner>\w+)/(?P<gate>[\w-]+)(?: program=(?P<program>\d+))? result=(?P<result>-?\d+) "
    r"stage-result=(?P<stage_result>-?\d+) detail=(?P<detail>-?\d+) "
    r"role=(?P<role>\d+) slot=(?P<slot>\d+) "
    r"range=\{mapping=(?P<mapping>\d+) backing=(?P<backing>\d+) offset=(?P<offset>0x[0-9a-f]+) size=(?P<size>0x[0-9a-f]+)\} "
    r"peer=\{mapping=(?P<peer_mapping>\d+) backing=(?P<peer_backing>\d+) "
    r"offset=(?P<peer_offset>0x[0-9a-f]+) size=(?P<peer_size>0x[0-9a-f]+)\}"
)

IMAGE_SELECTION = re.compile(
    r"required graphics image selection stage=(?P<stage>[\w-]+) registration=(?P<registration>\d+) "
    r"material=(?P<material>\d+) image=(?P<image>\S+) coverage gate=(?P<coverage_gate>\d+) "
    r"cause=(?P<cause>\d+) demand=(?P<demand>\d+) winner=(?P<winner>\w+) "
    r"hold=(?P<hold>\d+/\d+) output=(?P<output>\d+/\d+) blocker=(?P<blocker>\d+/\d+) "
    r"writer=(?P<writer_kind>\d+)/(?P<writer_state>\d+) guard=(?P<guard>\d+) "
    r"output=(?P<blocking_output>\d+/\d+) blocker-range=\{mapping=(?P<mapping>\d+) backing=(?P<backing>\d+) "
    r"offset=(?P<offset>0x[0-9a-f]+) size=(?P<size>0x[0-9a-f]+)\}"
)


TEXTURE_SOURCE = re.compile(
    r"required (?P<reason>texture source read was refused) \(pool (?P<pool>\d+), "
    r"slot (?P<slot>\d+), program (?P<program>\d+), "
    r"submission (?P<submission>\d+), operation (?P<operation>\d+)\)"
)
TEXTURE_REGISTRATION = re.compile(
    r"required texture registration slot (?P<slot>\d+) status (?P<status>\d+) "
    r"horizon (?P<horizon>\d+) current (?P<current>\d+)"
)

def texture_source_terminal(lines, index, found):
    info = found.groupdict()
    for key in ("pool", "slot", "program", "submission", "operation"):
        info[key] = int(info[key])
    info["line"] = index + 1
    info["opcode"] = None
    info["typed_receipt"] = None
    info["image_selection"] = None
    info["registration"] = None
    info["context"] = lines[max(index - 32, 0):index + 5]
    if index + 1 < len(lines):
        registration = TEXTURE_REGISTRATION.search(lines[index + 1])
        if registration and int(registration["slot"]) == info["slot"]:
            info["registration"] = {key: int(value) for key, value in registration.groupdict().items()}
    baseline_read = f'image baseline read {info["submission"]}/{2 * info["operation"]} '
    info["image_baseline"] = [line for line in lines[:index] if baseline_read in line]
    return info

def graphics_terminal(lines):
    for index, line in enumerate(lines):
        found = TERMINAL.search(line)
        if not found:
            source = TEXTURE_SOURCE.search(line)
            if source:
                return texture_source_terminal(lines, index, source)
            continue
        info = found.groupdict()
        for key in ("opcode", "submission", "operation"):
            info[key] = int(info[key])
        detail = DETAIL.fullmatch(info["reason"])
        info["typed_receipt"] = detail.groupdict() if detail else None
        info["line"] = index + 1
        info["context"] = lines[max(index-32,0):index+5]
        image_details = (IMAGE_SELECTION.search(line) for line in reversed(lines[max(0,index-8):index]))
        image_detail = next((item for item in image_details if item), None)
        info["image_selection"] = image_detail.groupdict() if image_detail else None
        baseline_read = f'image baseline read {info["submission"]}/{2 * info["operation"]} '
        info["image_baseline"] = [line for line in lines[:index] if baseline_read in line]
        if image_detail:
            writer_output = image_detail.group("blocking_output")
            info["related_writer"] = [line for line in lines[:index]
                if f"output {writer_output} " in line and "image producer" in line]

        return info
    return None
