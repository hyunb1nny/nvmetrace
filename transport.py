"""Framed transport for raw per-CPU tracefs pages."""

import json
import selectors
import os
import struct
import subprocess
from pathlib import Path
import time

MAGIC = b"NVMCMD1\n"
FRAME = struct.Struct("<cII")
LIMIT = 64 * 1024 * 1024


def frame(stream, kind, payload, cpu=0):
    stream.write(FRAME.pack(kind, cpu, len(payload)))
    stream.write(payload)


def metadata(stream, kind, data):
    frame(stream, kind, json.dumps(data).encode())
    stream.flush()


def exact(stream, size):
    data = stream.read(size)
    if len(data) != size:
        raise ValueError("incomplete capture stream")
    return data


def frames(stream):
    if exact(stream, len(MAGIC)) != MAGIC:
        raise ValueError("unknown capture stream")
    while True:
        kind, cpu, size = FRAME.unpack(exact(stream, FRAME.size))
        if size > LIMIT:
            raise ValueError("oversized capture frame")
        yield kind, cpu, exact(stream, size)
        if kind == b"E":
            break


def capture(instance, meta, prefix, pipe, stopped, seconds, snapshot):
    from contextlib import ExitStack

    with ExitStack() as stack:
        inputs = {}
        outputs = {}
        selector = stack.enter_context(selectors.PollSelector())
        manifest = None if pipe else stack.enter_context(open(prefix + "meta", "x"))
        deferred_files = snapshot and pipe is None
        for path in sorted((instance / "per_cpu").glob("cpu[0-9]*")):
            cpu = int(path.name[3:])
            meta["cpus"][str(cpu)] = dict(bytes=0)
            if deferred_files:
                continue
            fd = os.open(path / "trace_pipe_raw", os.O_RDONLY | os.O_NONBLOCK)
            stack.callback(os.close, fd)
            inputs[cpu] = fd
            selector.register(fd, selectors.EVENT_READ, cpu)
            if not pipe:
                outputs[cpu] = stack.enter_context(open(prefix + str(cpu), "xb"))
        if not meta["cpus"]:
            raise ValueError("tracefs has no CPU buffers")
        if pipe:
            pipe.write(MAGIC)
            metadata(pipe, b"H", meta)

        def drain(cpu):
            try:
                data = os.read(inputs[cpu], meta["page"])
            except BlockingIOError:
                return False
            if not data:
                return False
            if len(data) != meta["page"]:
                raise ValueError("short raw tracefs page")
            if pipe:
                frame(pipe, b"P", data, cpu)
            else:
                outputs[cpu].write(data)
            meta["cpus"][str(cpu)]["bytes"] += len(data)
            return True

        switch = instance / "tracing_on"
        switch.write_text("1")
        try:
            if snapshot:
                stopped.wait(seconds)
            else:
                end = time.monotonic() + seconds if seconds else None
                # Periodic nonblocking sweeps also release partial pages on quiet CPUs.
                sweep = time.monotonic()
                while not stopped.is_set():
                    now = time.monotonic()
                    if end is not None and now >= end:
                        break
                    if now >= sweep:
                        boundary = time.monotonic_ns()
                        idle = []
                        for cpu in inputs:
                            if not drain(cpu):
                                idle.append(cpu)
                        if pipe:
                            frame(
                                pipe,
                                b"W",
                                struct.pack("<Q", boundary)
                                + b"".join(struct.pack("<I", cpu) for cpu in idle),
                            )
                            pipe.flush()
                        sweep = now + 0.1
                    timeout = max(0, min(sweep, end or sweep) - time.monotonic())
                    for key, _ in selector.select(timeout):
                        drain(key.data)
        finally:
            switch.write_text("0")
        lost = 0
        for ident, info in meta["cpus"].items():
            cpu = int(ident)
            if deferred_files:
                dest = prefix + ident
                subprocess.run(
                    [
                        Path(__file__).with_name("nvmedrain"),
                        instance / f"per_cpu/cpu{cpu}/trace_pipe_raw",
                        dest,
                        str(meta["page"]),
                    ],
                    check=True,
                )
                info["bytes"] = os.stat(dest).st_size
            else:
                while drain(cpu):
                    pass
            stats = (instance / f"per_cpu/cpu{cpu}/stats").read_text()
            counts = dict(
                line.split(":", 1) for line in stats.splitlines() if ":" in line
            )
            lost += sum(
                int(counts[k]) for k in ("overrun", "commit overrun", "dropped events")
            )
            meta["cpus"][str(cpu)]["stats"] = stats
        meta["loss"] = lost
        if pipe:
            metadata(pipe, b"E", dict(loss=lost, cpus=meta["cpus"]))
        else:
            json.dump(meta, manifest)
        return lost
