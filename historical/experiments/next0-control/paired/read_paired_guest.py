"""Read bounded paired guest probe captures. All host times are nanoseconds."""

import argparse
from dataclasses import dataclass
import mmap
from pathlib import Path
import struct


LANES = ("owner", "worker", "named_worker", "owner_help")
STAGES = (
    "declare", "exec", "prefix", "retry", "retire", "draw_prep", "draw_reuse",
    "draw_bind", "worker_join", "group_front", "texture", "buffer", "pipeline",
    "pass", "submit", "wait", "draw_target", "draw_shader", "draw_pipeline",
    "draw_state", "draw_descriptor", "draw_pool",
    "registration", "signature", "draw_issue", "draw_resolve",
)
DRAW_KINDS = ("invalid", "arrays", "indexed", "indexed_indirect", "mesh", "mesh_indirect")
BINDING_FLAGS = ("memo_attempt", "memo_hit", "prepared_resolve", "prepared_hit", "live_resolve")
BOUNDARY_KINDS = (
    "invalid", "pass_begin", "pass_end", "host_submit", "present", "group_begin",
    "group_end", "host_submit_return", "present_return", "pass_split",
    "prefix_split", "parked", "group_ready", "rec_return", "unsupported",
)
ERROR_FLAGS = (
    "draw capacity", "submission capacity", "boundary capacity", "invalid capture configuration",
    "allocation failure", "duration overflow", "missing return hook", "invalid shape",
)
HEADER = struct.Struct("<8s12I4q")
SUBMIT = struct.Struct(f"<4QqQ4I{len(STAGES)}Q")
DRAW = struct.Struct(f"<3Q{18 + 2 * len(STAGES)}IQ2I")
BOUNDARY = struct.Struct("<2Q2I")


@dataclass(frozen=True, slots=True)
class Config:
    begin_us: int
    end_us: int
    slice_period_us: int
    slice_width_us: int
    draw_count: int
    submit_count: int
    boundary_count: int


@dataclass(frozen=True, slots=True)
class Submit:
    seq: int
    frame: int
    world_us: int
    begin_ns: int
    end_ns: int
    opcode_hash: int
    original_ops: int
    first_draw: int
    draw_count: int
    owner_ns: tuple[int, ...]


@dataclass(frozen=True, slots=True)
class Draw:
    id: int
    submit: int
    ordinal: int
    original_ordinal: int
    kind: int
    shape: int
    shader: int
    pass_id: int
    groups: int
    executions: tuple[int, ...]
    retries: tuple[int, ...]
    issues: tuple[int, ...]
    owner_ns: tuple[int, ...]
    worker_ns: tuple[int, ...]
    conflicts: int
    binding_identity: int
    binding_flags: int
    binding_conflicts: int


@dataclass(frozen=True, slots=True)
class Boundary:
    ns: int
    seq: int
    draw: int
    kind: int


class Trace:
    def __init__(self, path: str | Path):
        self.path = Path(path)
        with self.path.open("rb") as file:
            if file.seek(0, 2) < HEADER.size:
                raise ValueError("paired guest trace has a truncated header")
            self.data = mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ)
        try:
            self._read_header()
        except BaseException:
            self.data.close()
            raise

    def _read_header(self):
        (
            magic, version, header_size, draw_size, submit_size, boundary_size,
            flags, draws, submits, boundaries, lanes, stages, _padding,
            start, end, period, width,
        ) = HEADER.unpack_from(self.data)
        if (magic, version, header_size, draw_size, submit_size, boundary_size, lanes, stages) != (
            b"PGDRAW1\0", 1, HEADER.size, DRAW.size, SUBMIT.size, BOUNDARY.size, len(LANES), len(STAGES)
        ):
            raise ValueError("unsupported paired guest trace format")
        if flags:
            reasons = [name for i, name in enumerate(ERROR_FLAGS) if flags & (1 << i)]
            if flags >> len(ERROR_FLAGS):
                reasons.append("unknown flag")
            raise ValueError(f"incomplete paired guest trace ({', '.join(reasons)})")
        if not (0 <= start < end and 0 < width <= period):
            raise ValueError("invalid paired guest trace sampling window")
        self.config = Config(start, end, period, width, draws, submits, boundaries)
        self.draw_offset = header_size + submits * submit_size
        self.boundary_offset = self.draw_offset + draws * draw_size
        if len(self.data) != self.boundary_offset + boundaries * boundary_size:
            raise ValueError("paired guest trace size does not match the header")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.data.close()

    def submissions(self):
        for index in range(self.config.submit_count):
            a = SUBMIT.unpack_from(self.data, HEADER.size + index * SUBMIT.size)
            yield Submit(a[0], a[1], a[4], a[2], a[3], a[5], a[8], a[6], a[7], a[10:])

    def draw(self, draw_id: int):
        if not 1 <= draw_id <= self.config.draw_count:
            raise IndexError("paired guest draw ID is out of range")
        p = self.draw_offset + (draw_id - 1) * DRAW.size
        a = DRAW.unpack_from(self.data, p)
        cut = 19 + len(STAGES)
        return Draw(draw_id, a[3], a[4], a[-4], a[5], a[0], a[1], a[2], a[6],
                    a[7:11], a[11:15], a[15:19], a[19:cut], a[cut:-5], a[-5],
                    a[-3], a[-2], a[-1])

    def draws(self, submit: Submit):
        for draw_id in range(submit.first_draw, submit.first_draw + submit.draw_count):
            yield self.draw(draw_id)

    def raw_boundaries(self):
        for index in range(self.config.boundary_count):
            p = self.boundary_offset + index * BOUNDARY.size
            yield Boundary(*BOUNDARY.unpack_from(self.data, p))

    def boundaries(self):
        submissions = {row.seq: index for index, row in enumerate(self.submissions(), 1)}
        for boundary in self.raw_boundaries():
            submit = submissions.get(boundary.seq)
            if submit is None:
                continue
            # A held queue batch can be issued while a later draw is active. Its
            # fence is authoritative, but the current draw then belongs elsewhere.
            if boundary.draw and self.draw(boundary.draw).submit != submit:
                boundary = Boundary(boundary.ns, boundary.seq, 0, boundary.kind)
            yield boundary

    def verify(self):
        config = self.config
        if not config.submit_count or not config.draw_count:
            raise ValueError("paired guest trace did not capture a draw")
        expected_draw, previous_seq = 1, 0
        for index, submit in enumerate(self.submissions(), 1):
            if (submit.seq <= previous_seq or submit.first_draw != expected_draw or
                    submit.first_draw + submit.draw_count > config.draw_count + 1 or
                    not 0 < submit.begin_ns <= submit.end_ns or
                    not config.begin_us <= submit.world_us < config.end_us or
                    (submit.world_us - config.begin_us) % config.slice_period_us >= config.slice_width_us):
                raise ValueError(f"invalid original submission at trace index {index}")
            original_ordinal = 0
            for ordinal, draw in enumerate(self.draws(submit), 1):
                if (draw.submit != index or draw.ordinal != ordinal or
                        not 0 < draw.kind < len(DRAW_KINDS) or
                        not original_ordinal <= draw.original_ordinal <= submit.original_ops):
                    raise ValueError(f"invalid original draw at trace ID {draw.id}")
                original_ordinal = draw.original_ordinal
            expected_draw += submit.draw_count
            previous_seq = submit.seq
        if expected_draw != config.draw_count + 1:
            raise ValueError("original submissions do not cover the draw rows")
        for boundary in self.raw_boundaries():
            if (not boundary.ns or not boundary.seq or not 0 < boundary.kind < len(BOUNDARY_KINDS) or
                    not 0 <= boundary.draw <= config.draw_count):
                raise ValueError(f"invalid native boundary {boundary}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    args = parser.parse_args()
    with Trace(args.trace) as trace:
        trace.verify()
        print(trace.config)
