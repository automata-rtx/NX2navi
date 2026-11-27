"""Retain the exact graphics preparation failure and nearby log for a matched save."""
import re

TERMINAL = re.compile(
    r"required graphics preparation failed: (?P<reason>.+?) "
    r"\(op (?P<opcode>\d+), submission (?P<submission>\d+), operation (?P<operation>\d+)\)"
)
DETAIL = re.compile(
    r"(?P<owner>[\w-]+)/(?P<gate>[\w-]+)(?: program=(?P<program>\d+))? result=(?P<result>-?\d+) "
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

SAMPLED_SOURCE = re.compile(
    r"required graphics sampled source read=(?P<read>\d+/\d+) stage=(?P<stage>\d+) "
    r"member=(?P<member>\d+) logical=(?P<logical>\d+) status=(?P<status>-?\d+) "
    r"selection=(?P<selection>[\w-]+) recorded=(?P<recorded>[01]) cause-read=(?P<cause_read>\d+/\d+) "
    r"registry=(?P<registry>-?\d+) registration=(?P<registration>\d+) material=(?P<material>\d+) "
    r"image=(?P<image>\S+) address=(?P<address>0x[0-9a-f]+) bytes=(?P<bytes>0x[0-9a-f]+) "
    r"uploaded=(?P<uploaded>-?\d+) upload-retry=(?P<upload_retry>\d+)"
)
ATTACHMENT_LOAD = re.compile(
    r"required graphics attachment load read=(?P<read>\d+/\d+) stage=(?P<stage>[\w-]+) "
    r"slot=(?P<slot>\d+) seed=(?P<seed>[01]) native-checked=(?P<native_checked>[01]) "
    r"preserve=(?P<preserve>-?\d+) address=(?P<address>0x[0-9a-f]+) bytes=(?P<bytes>0x[0-9a-f]+) "
    r"guest-format=(?P<guest_format>\d+) native-format=(?P<native_format>\d+) "
    r"extent=(?P<width>\d+)x(?P<height>\d+) samples=(?P<samples>\d+) mip=(?P<mip>\d+) "
    r"layer=(?P<layer>\d+)/(?P<layers>\d+)"
)


INDEX_WIDENING = re.compile(
    r"required graphics index widening read=(?P<read>\d+/\d+) actual=(?P<actual>\d+/\d+) "
    r"stage=(?P<stage>[\w-]+) initial=(?P<initial_status>\d+)/(?P<initial_stage>[\w-]+) "
    r"ordered=(?P<ordered>[01]) import=(?P<import_used>[01]) "
    r"address=(?P<address>0x[0-9a-f]+) bytes=(?P<bytes>0x[0-9a-f]+) "
    r"buffer=(?P<buffer>\S+) offset=(?P<offset>0x[0-9a-f]+) class=(?P<class>\d+)"
)


def _failure_fact(pattern, lines, info, detail, sampled=False):
    if not detail:
        return None
    read = f'{info["submission"]}/{2 * info["operation"]}'
    for line in reversed(lines):
        match = pattern.search(line)
        if not match:
            continue
        fields = match.groupdict()
        if sampled:
            if (fields["read"], fields["stage"], fields["logical"]) == (
                    read, detail["role"], detail["slot"]):
                return fields
        elif detail["gate"] == "attachment" and fields["slot"] == detail["slot"] and (
                fields["read"] == read or fields["read"] == "0/0"):
            return fields
    return None


_READ_POSITION = re.compile(r"\bread[ =]+(\d+/\d+)\b")
_COMPAT_ISSUE = re.compile(
    r"required graphics compatibility issue "
    r"read=(?P<read>\d+/\d+) actual=(?P<actual>\d+/\d+) gate=(?P<gate>[\w-]+) stage=(?P<stage>[\w-]+) "
    r"prior-pipeline=(?P<prior_pipeline>[01]) pipeline=(?P<pipeline>\S+) revision=(?P<revision>\S+) "
    r"marker=(?P<marker>\d+) prior-pool=(?P<prior_pool>[01]) pool=(?P<pool>[01]) finite=(?P<finite>[01]) "
    r"pool-index=(?P<pool_index>\d+) pool-generation=(?P<pool_generation>\d+) pool-kinds=(?P<pool_kinds>\S+) "
    r"required-kinds=(?P<required_kinds>\S+) pool-read=(?P<pool_read>\d+/\d+) "
    r"prior-scratch=(?P<prior_scratch>[01]) scratch=(?P<scratch>[01]) scratch-merges=(?P<scratch_merges>\d+)"
)



def graphics_terminal_receipts(lines, markers, read, terminal_index=None):
    limit = len(lines) if terminal_index is None else terminal_index
    start = max(0, limit - 128)
    receipts = {name: [] for name in markers}
    for index in range(start, limit):
        line = lines[index]
        edge = _READ_POSITION.search(line)
        if not edge or edge[1] != read:
            continue
        for category, prefixes in markers.items():
            if any(f"vk: {prefix}" in line for prefix in prefixes):
                receipts[category].append({"line": index + 1, "read": read, "message": line})
    for receipt in receipts.get("compatibility_issue", ()):
        match = _COMPAT_ISSUE.search(receipt["message"])
        if match:
            receipt["state"] = match.groupdict()
    return receipts


def graphics_terminal(lines, markers=None):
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
        info["context"] = lines[max(index-32,0):index+5]
        prior = lines[max(0, index - 8):index]
        info["sampled_source"] = _failure_fact(
            SAMPLED_SOURCE, prior, info, info["typed_receipt"], sampled=True)
        info["attachment_load"] = _failure_fact(
            ATTACHMENT_LOAD, prior, info, info["typed_receipt"])
        info["index_widening"] = None
        if detail and detail["owner"] == "scratch" and detail["gate"] == "mapping":
            original_read = f'{info["submission"]}/{2 * info["operation"]}'
            sites = (INDEX_WIDENING.search(line) for line in reversed(prior))
            info["index_widening"] = next((node.groupdict() for node in sites
                if node and node["read"] == original_read), None)
        image_details = (IMAGE_SELECTION.search(line) for line in reversed(lines[max(0,index-8):index]))
        image_detail = next((item for item in image_details if item), None)
        info["image_selection"] = image_detail.groupdict() if image_detail else None
        baseline_read = f'image baseline read {info["submission"]}/{2 * info["operation"]} '
        info["image_baseline"] = [line for line in lines[:index] if baseline_read in line]
        if image_detail:
            writer_output = image_detail.group("blocking_output")
            info["related_writer"] = [line for line in lines[:index]
                if f"output {writer_output} " in line and "image producer" in line]

        if markers:
            read = f'{info["submission"]}/{2 * info["operation"]}'
            info["failure_receipts"] = graphics_terminal_receipts(lines, markers, read, index)
        return info
    return None
