"""Retain the exact graphics preparation failure and nearby log for a matched save."""
import re

TERMINAL = re.compile(
    r"required graphics preparation failed: (?P<reason>.+?) "
    r"\(op (?P<opcode>\d+), submission (?P<submission>\d+), operation (?P<operation>\d+)\)"
)
DETAIL = re.compile(
    r"(?P<owner>\w+)/(?P<gate>[\w-]+) result=(?P<result>-?\d+) "
    r"stage-result=(?P<stage_result>-?\d+) detail=(?P<detail>-?\d+) "
    r"role=(?P<role>\d+) slot=(?P<slot>\d+) "
    r"range=\{mapping=(?P<mapping>\d+) backing=(?P<backing>\d+) offset=(?P<offset>0x[0-9a-f]+) size=(?P<size>0x[0-9a-f]+)\} "
    r"peer=\{mapping=(?P<peer_mapping>\d+) backing=(?P<peer_backing>\d+) "
    r"offset=(?P<peer_offset>0x[0-9a-f]+) size=(?P<peer_size>0x[0-9a-f]+)\}"
)

def graphics_terminal(lines):
    for index, line in enumerate(lines):
        found = TERMINAL.search(line)
        if not found:
            continue
        info = found.groupdict()
        for key in ("opcode", "submission", "operation"):
            info[key] = int(info[key])
        detail = DETAIL.fullmatch(info["reason"])
        info["typed_receipt"] = detail.groupdict() if detail else None
        info["line"] = index + 1
        info["context"] = lines[max(index-8,0):index+4]
        return info
    return None
