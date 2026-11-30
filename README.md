# nvmetrace

[한국어](README.ko.md)

`nvmetrace` captures Linux PCIe NVMe driver events for one or more generic namespace devices such as `/dev/ng0n1`. `nvmeparse` merges events across CPUs, matches command setup and completion, and decodes FDP Placement IDs. Both tools are written in C.

## Comparing tracing tools

`nvmetrace` uses the same NVMe driver tracepoints available through tracefs. The table compares how each workflow captures and analyzes events.

| Feature | Direct ftrace / tracefs | blktrace / blkparse | nvmetrace / nvmeparse |
|---|---|---|---|
| Observed layer | User-selected NVMe, block, io_uring, or scheduler events | Block-layer bio and request events such as queue, merge, issue, and completion | NVMe driver events `nvme_setup_cmd` and `nvme_complete_rq` |
| Capture path | Per-CPU ring buffers exposed as text through `trace` and `trace_pipe` or raw pages through `trace_pipe_raw` | Per-CPU relay buffers, drained to files or a pipe by `blktrace` | Raw pages from a dedicated tracefs instance, written to per-CPU files or streamed. `--snapshot` drains after tracing stops |
| Passthrough and FDP | Decode FDP fields from raw NVMe setup CDW10–15 in analysis code | Observe block events on the passthrough path. The block records have limited visibility into PLID | Observe `io_uring_cmd` requests at the driver and display PLID on placement-directed Writes and their matched completions |
| Admin commands | Select QID 0 with an NVMe event filter | Block-device tracing has limited visibility into controller-wide Admin traffic | Capture QID 0 by default. Exclude it with `--no-admin` or select it in analysis with `--qid 0` |
| Latency | Define the interval using the selected events and identifiers | Measure block queue time and issue-to-completion time, accounting for merges and splits | Match controller, QID, and CID to measure driver setup-to-completion in ns. Doorbell-to-CQE timing requires separate instrumentation |

Gen6 tracing overhead remains unmeasured for these workflows. Compare fio IOPS and P99 latency with the same workload, checking event types, event counts, and loss for each run.

[Linux ftrace documentation](https://docs.kernel.org/trace/ftrace.html) · [Linux v6.12 blktrace implementation](https://github.com/torvalds/linux/blob/v6.12/kernel/trace/blktrace.c) · [Linux v6.12 NVMe tracepoint definitions](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/trace.h)

## Build and check compatibility

Building requires Linux headers, a C compiler, and the json-c development package (`libjson-c-dev` on Debian and Ubuntu). Capture requires mounted tracefs and the NVMe tracepoints. The parser reads little-endian Linux captures.

```sh
make
make check  # Python 3 is required for the synthetic regression tests
sudo ./nvmetrace -d /dev/ng0n1 --check
```

## Capture and analyze

The collector records Admin (QID 0) and I/O setup and completion events on the selected controllers. The parser selects I/O by namespace and reports Admin commands at controller scope. Use `--no-admin` to capture I/O queues only or `./nvmeparse -i run --qid 0` to display captured Admin events. The same namespace can also produce events from regular block I/O.

Stop a continuous capture with Ctrl-C or SIGTERM. Supply `-w SECONDS` to stop automatically. Pass the same prefix to the parser.

```sh
sudo ./nvmetrace -d /dev/ng0n1 -o live
./nvmeparse -i live
```

Use a pipe for live analysis or save a snapshot for offline verification.

```bash
set -o pipefail
sudo ./nvmetrace -d /dev/ng0n1 -w 10 -o - | ./nvmeparse -i -
sudo ./nvmetrace -d /dev/ng0n1 -w 10 -b 4 -n 4096 --snapshot --strict -o run
./nvmeparse -i run --verify --strict
./nvmeparse -i run --format csv -o commands.csv
```

The requested buffer capacity is `-b × -n` KiB per CPU. The defaults are 512 KiB and four sub-buffers for 2 MiB per CPU. If the kernel fixes the sub-buffer size, set `-b` to the kernel page size in KiB. The snapshot example requests 16 MiB per CPU. The busiest CPU determines how long the capture fits in the buffers. A slow stream consumer can cause overruns. Bash's `pipefail` propagates failures from either end of the pipeline.

Run the workload separately. For end-to-end command verification, start the workload after capture begins and let its commands complete before stopping capture. Use a fresh prefix for each run. Graceful termination drains a snapshot to disk. Forced termination can lose buffered data.

## Output and verification

`run.nvmetrace.meta` contains event layouts, the page header layout, and per-CPU statistics and file sizes. `run.nvmetrace.N` holds the original trace pages for CPU N.

`--strict` reports kernel loss as a failure. In analysis it also checks for missing setup events, unmatched commands, and CID collisions. Use single-action captures to inspect individual events. An unmatched completion can have an empty NSID. Outstanding and unmatched counts cover the controller. Matching across a controller reset is uncertain because the capture has no reset marker. Loss can invalidate latency data.

`setup_complete_ns` measures the host driver interval. PLID is decoded automatically from DSPEC for NVM Write with DTYPE 2 and copied to the matched completion. NLB is the actual logical block count. Gen6 FDP measurements, perf/BPF/relay comparisons, queue depth, and grouped latency remain follow-up work.

## blkparse-style output

```sh
./nvmeparse -D traces -i run -d run.bin -O
./nvmeparse -i run.bin -f '%T.%t %a qid=%{qid} cid=%{cid}\n' -F 'C,%a latency_ns=%{setup_complete_ns} status=%e\n'
```

`-D` supplies the base directory for relative parser inputs or relative collector output prefixes. Use `-` for standard input or output where supported. Parser `-d` merges all raw setup and completion payloads in timestamp order and includes CPU IDs, decoding metadata, and loss counts. `--qid` and custom formats affect the analysis output. The native binary dump can be replayed with `nvmeparse` from a file or stdin. `-O` suppresses text rows and `-q` suppresses final statistics.

`-f` sets the general row format. `-F 'S,FORMAT'` and `-F 'C,FORMAT'` override it for setup and completion. Add `\n` for a line break. `%T.%t` is time relative to the first event, `%c` is CPU, `%u` is matched latency in µs, and `%e` is NVMe completion status. `%{slba}` and `%{nlb}` use logical blocks. See `nvmeparse --help` for the full format list or use `--format csv` for CSV.

### Merged binary format

An eight-byte `NVMDMP1\n` magic value precedes the frames. Each frame has a one-byte type, a four-byte CPU ID, a four-byte payload length, and the payload. Integers are little-endian. An H frame holds the capture layout as JSON. An R frame holds the absolute trace-clock timestamp in ns (u64) and the raw event bytes. An E frame holds the record count and kernel loss count (two u64 values). Replay checks the E frame to detect truncation.

## blktrace / blkparse feature mapping

| Task | Example | Behavior |
|---|---|---|
| Capture multiple devices | `nvmetrace -d /dev/ng0n1 -d /dev/ng1n1 -o run` | Uses one tracefs instance and clock. Use `-I FILE` for a device list and `-r DIR` for the tracefs or debugfs location. |
| Merge captures | `nvmeparse -i run0 -i run1 -d combined.bin -O` | Merges raw prefixes from distinct controllers after checking the boot ID, monotonic clock, page size, and event layouts. Single input also supports a merged file or stdin. |
| Filter by time and event | `nvmeparse run -w 1.25:3 -a complete -a write -t` | Displays Write completions in the half-open interval [1.25, 3) seconds relative to the first event. Earlier setups can still match. `-t` adds mean and maximum latency in ns. `-w END` starts at zero. |
| Select actions | `nvmetrace -d /dev/ng0n1 -A 3` | NVMe masks use bit 1 for setup and bit 2 for complete. Repeat `-a` to select by name. The parser also filters matched opcodes for read, write, flush, and discard. Discard checks the Dataset Management Deallocate bit. |
| Report task statistics | `nvmeparse run -s`, `nvmeparse run -S w` | Groups by setup-context TID. Completion can run in a separate IRQ or worker context. Sort keys q/r/w/c use counts, Q/R/W/C use bytes, and N uses cached names. `--summary` and `--verify` report overall diagnostics. |
| Group by name | `nvmetrace --task-names -d /dev/ng0n1`, `nvmeparse run --hash-by-name -s` | Saves the kernel's `saved_cmdlines` cache at capture start. Names can be missing or stale. Unknown names are grouped by TID. `%p` is the event TID and `%{setup_pid}` is the matched setup TID. |
| Display device and transfer size | `nvmeparse run -f '%D %d %S %n %N\n'` | Uses block-device numbers and namespace geometry from sysfs. `%S` and `%n` use 512-byte sectors. For older captures with a known common block size, use an override such as `--lba-size 4096`. |
| Diagnose a capture | `nvmeparse -v --verify --strict -i run` | Prints controller, QID, and CID for collisions and unmatched commands to stderr. `-V` prints either tool's version. |
| Select the metadata version | `nvmetrace --trace-version 2 -d /dev/ng0n1` | Native metadata v1 supports one namespace and v2 supports a target list. The collector chooses a version based on target count. The parser option validates the expected version. |

Time and action filters and task statistics affect analysis output. Verification and binary dumps cover the full capture. `-b COUNT` flushes live rows in batches once they can be emitted in timestamp order. `%z` estimates wall time from the realtime-to-monotonic offset sampled at capture start. Latency uses the monotonic clock.

### Network capture

```sh
# Receiver. Replace -H with its local address.
./nvmetrace -l -H 192.0.2.10 -p 8462 -o run.stream
# Sender
sudo ./nvmetrace -d /dev/ng0n1 -H 192.0.2.10 -p 8462 -w 10
# Receiver
./nvmeparse -i run.stream --verify --strict
```

The receiver binds to loopback by default and forwards one connection to a local file or stdout. TCP carries the same NVMe frames as the pipe and provides neither authentication nor encryption. The parser checks the trailer for completeness and loss. The receiver uses splice by default and read/write with `-s`. The sender transfers raw pages with read/write.

### Layer and protocol differences

Block queue, insert, issue, merge, split, remap, plug, and unplug events require block-layer data. The same applies to cgroup information, block payloads, and block sequence numbers. `-t` reports the NVMe driver setup-to-completion interval. `%P` shows the raw setup CDW10–15 bytes, and `%d` shows R/W/F based on opcode. Records, action bits, and TCP frames use the NVMe format. `-M` has no effect because that format carries command events only. To stop a capture, press Ctrl-C or send SIGTERM to its collector PID. The blktrace `-k` session-removal command is unsupported.

[blktrace.c](https://git.kernel.org/pub/scm/linux/kernel/git/axboe/blktrace.git/tree/blktrace.c) · [blkparse.c](https://git.kernel.org/pub/scm/linux/kernel/git/axboe/blktrace.git/tree/blkparse.c) · [blkparse_fmt.c](https://git.kernel.org/pub/scm/linux/kernel/git/axboe/blktrace.git/tree/blkparse_fmt.c)
