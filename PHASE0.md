# Phase 0 기술 결정

작업공간에 별도 명세 파일이 없어 대화에 제공된 계획을 기준으로 삼았다.

* Linux v6.12에서 nvme_setup_cmd는 command_id를 설정한 뒤 trace_nvme_setup_cmd를 호출한다. trace.h는 ctrl_id, qid, cid, nsid, opcode와 원본 CDW 24바이트를 내보낸다. complete에는 nsid가 없다. I/O 큐는 분석할 때 NSID를 선택한다. Admin 큐는 기본으로 함께 기록하며 수집 시 `--no-admin`으로 제외한다. 같은 장치의 일반 I/O도 관측된다. [core.c](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/core.c) · [trace.h](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/trace.h)
* SamsungDS f620df6의 두 monitor는 BPF hash와 ringbuf_reserve를 사용한다. uring monitor의 command 선언에 있는 cdw13은 submission 출력에 복사되지 않는다. 따라서 기본 수집기는 독립 구현하고 기존 monitor는 비교 대상으로 유지한다. kvio 분석기 전체의 동등성은 미검증이다. [TP](https://github.com/SamsungDS/ebpf-syscall/blob/f620df63614e494a13f5102cfe5a82202d7fafc8/nvme_tp_monitor.bpf.c) · [uring](https://github.com/SamsungDS/ebpf-syscall/blob/f620df63614e494a13f5102cfe5a82202d7fafc8/nvme_uring_cmd_monitor.bpf.c)
* trace.c의 tracing_buffers 파일 연산은 raw page 읽기를 제공한다. 커널의 per-CPU buffer에 저장하고 disable 후 읽는 방식을 첫 기준점으로 선택했다. perf record의 perf_mmap__push 경로와 blktrace의 relay_reserve 경로는 전송 비용이 달라 동일 workload 실측이 필요하다. [trace.c](https://github.com/torvalds/linux/blob/v6.12/kernel/trace/trace.c) · [perf](https://github.com/torvalds/linux/blob/v6.12/tools/perf/builtin-record.c) · [blktrace](https://github.com/torvalds/linux/blob/v6.12/kernel/trace/blktrace.c) · [relay](https://github.com/torvalds/linux/blob/v6.12/kernel/relay.c)
* FAST 2024의 passthru 연구는 io_uring을 통한 NVMe 경로 선택의 근거다. 드라이버 setup~complete를 latency 경계로 사용한다. CHEOPS 수치 및 다른 논문의 재현은 수행하지 않았다. [FAST 2024](https://www.usenix.org/conference/fast24/presentation/joshi)

Gen6 판정에는 동일한 fio job, CPU/IRQ affinity, 큐 깊이, FDP 분포와 수집 구간을 고정하고 baseline과 후보 순서를 교대로 반복한다. strict 무손실과 fio command 수 대조를 먼저 통과시킨 뒤 paired IOPS 감소율과 fio P99 증가율을 비교한다. snapshot 3%, streaming 5%, P99 5%는 합격 기준이다.
