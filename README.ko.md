# nvmetrace

[English](README.md)
Linux PCIe NVMe 컨트롤러의 generic namespace를 대상으로 한 연속 수집기와 독립 분석기. 두 실행 파일은 C로 작성했다. 빌드에는 Linux 헤더, C 컴파일러와 json-c 개발 패키지(Debian/Ubuntu의 `libjson-c-dev`)가 필요하다. 수집에는 마운트된 tracefs와 NVMe tracepoint가 필요하다. 분석기는 little-endian Linux capture를 읽는다. 빌드한 디렉터리에서 실행한다.

## 추적 방식 비교

`nvmetrace`는 tracefs의 NVMe 드라이버 이벤트를 사용한다. tracefs에서 같은 이벤트를 직접 켜도 같은 시점을 관측할 수 있다. 아래 표는 이벤트 선택부터 수집 후 분석까지의 차이를 보여준다.

| 비교 항목 | ftrace / tracefs 직접 사용 | blktrace / blkparse | nvmetrace / nvmeparse |
|---|---|---|---|
| 관측 계층 | 사용자가 NVMe, block, io_uring, 스케줄러 등의 이벤트를 선택 | 블록 계층에서 bio와 request의 queue, merge, issue, complete 등을 추적 | NVMe 드라이버의 `nvme_setup_cmd`와 `nvme_complete_rq`를 추적 |
| 수집 경로 | CPU별 링 버퍼에서 `trace`·`trace_pipe`로 텍스트를 읽거나 `trace_pipe_raw`로 바이너리 페이지를 읽음 | 커널이 CPU별 relay 버퍼에 블록 이벤트를 기록하고 `blktrace`가 파일 또는 파이프로 전달 | 전용 tracefs 인스턴스에서 CPU별 raw 페이지를 저장하거나 스트리밍. `--snapshot`은 수집 종료 후 버퍼를 읽음 |
| Passthrough와 FDP | NVMe setup 이벤트의 raw CDW10~15를 읽어 분석 코드에서 FDP 필드를 해석 | passthrough가 거치는 블록 이벤트를 관측. 일반 블록 레코드만으로 PLID를 일관되게 확인하기 어려움 | `io_uring_cmd`로 제출한 명령을 드라이버에서 관측하고 배치 지시가 있는 Write와 매칭된 completion에 PLID를 표시 |
| Admin 명령 | NVMe 이벤트에 `qid == 0` 필터를 적용해 Admin 큐 선택 | 블록 장치 단위로 수집하므로 컨트롤러 Admin 큐 전체를 관측하기 어려움 | 기본 수집에 QID 0 포함. 수집 시 `--no-admin`으로 제외하거나 분석 시 `--qid 0`으로 선택 |
| 지연 분석 | 선택한 이벤트의 타임스탬프와 식별자로 분석 구간을 정의 | 블록 요청이 큐에서 기다린 시간과 issue→complete 구간을 분석. 병합·분할 시 요청 관계를 고려 | 컨트롤러·QID·CID로 매칭해 호스트 드라이버의 setup→complete를 ns로 출력. 실제 doorbell→CQE 측정에는 별도 계측이 필요 |

Gen6 환경에서 세 방식의 오버헤드 순위는 아직 실측하지 않았다. 비교할 때는 같은 fio 워크로드에서 기록한 이벤트 종류·개수와 유실 여부를 확인한 뒤 IOPS와 fio P99를 대조한다.

[Linux ftrace 문서](https://docs.kernel.org/trace/ftrace.html) · [Linux v6.12 blktrace 구현](https://github.com/torvalds/linux/blob/v6.12/kernel/trace/blktrace.c) · [Linux v6.12 NVMe 이벤트 정의](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/trace.h)

## 빌드 및 호환성 확인

    make
    make check  # 합성 데이터 회귀 테스트에만 Python 3 사용
    sudo ./nvmetrace -d /dev/ng0n1 --check

## 수집 및 분석

기본 수집 범위는 선택한 컨트롤러에서 setup·complete tracepoint를 통과하는 Admin 큐(QID 0)와 I/O 큐다. Admin 명령은 컨트롤러 범위로 표시한다. I/O 큐만 기록하려면 수집기에 `--no-admin`을 붙인다. 이미 수집한 파일에서 Admin 큐만 보려면 `./nvmeparse -i run --qid 0`을 사용한다. 같은 namespace의 일반 I/O도 관측된다.

기본 파일 수집은 Ctrl-C로 종료한다. 수집한 prefix를 분석기에 전달한다.

    sudo ./nvmetrace -d /dev/ng0n1 -o live
    ./nvmeparse -i live

파이프로 실시간 분석하거나 snapshot을 저장한 뒤 검증할 수 있다.

    set -o pipefail
    sudo ./nvmetrace -d /dev/ng0n1 -w 10 -o - | ./nvmeparse -i -
    sudo ./nvmetrace -d /dev/ng0n1 -w 10 -b 4 -n 4096 --snapshot --strict -o run
    ./nvmeparse -i run --verify --strict
    ./nvmeparse -i run --format csv -o commands.csv

기본 출력에서 배치 지시가 있는 Write와 매칭된 completion의 PLID를 자동으로 표시한다.

기본은 CPU별 파일 연속 기록이며 -w 생략 시 Ctrl-C 또는 SIGTERM까지 수집한다. -b 기본 512 KiB, -n 기본 4개로 CPU당 요청량은 2 MiB다. 커널의 sub-buffer 크기 조절이 불가능하면 커널 기본 페이지 크기에 맞춰 -b를 지정한다. 파이프는 자체 바이너리 포맷으로 페이지를 전달하고 분석기가 CPU별 시간순서를 병합한다. 소비자가 느리면 ring overrun이 발생할 수 있다. 파이프 양 끝의 실패 상태를 확인하려면 Bash에서 set -o pipefail을 사용한다.

별도 터미널에서 평가 workload를 실행한다. 전체 command 검증에는 수집 시작 후 workload를 시작하고 모든 completion 뒤에 수집을 종료한다. -b × -n KiB는 CPU당 요청 용량이다. 위 snapshot 예시 설정은 CPU당 16 MiB이며 ring의 가장 바쁜 CPU가 보존 시간을 결정한다. 비어 있는 새 prefix를 사용한다. 중단 신호는 snapshot 종료 및 저장을 요청한다. 수집 중 시스템 강제 종료 시 메모리 데이터는 소실된다.

## 출력과 검증 범위

`run.nvmetrace.meta`에는 저장 시점의 이벤트 레이아웃, page header, CPU별 통계, 파일 크기가 있다. run.nvmetrace.N은 해당 CPU의 원본 페이지다. --strict는 수집기에서 커널 유실, 분석기에서 유실·빈 setup·미매칭·CID 충돌에도 실패한다. 단측 action 필터는 이벤트 확인용이다. unmatched completion의 NSID는 알 수 없어 표시 시 비워 둔다. outstanding 및 unmatched 진단은 컨트롤러 범위다. reset marker가 없어 reset 경계를 보장하지 못하며, 손실된 capture의 latency는 신뢰할 수 없다.

setup_complete_ns는 호스트 드라이버에서 관측한 구간이다. PLID는 NVM Write의 DTYPE=2에서만 DSPEC을 읽는다. NLB 출력은 실제 논리 블록 개수다. P99 성능 목표, Gen6 FDP 실기, perf/BPF/relay 비교, queue-depth와 grouped latency는 후속 단계다.

## blkparse 스타일 출력

    ./nvmeparse -D traces -i run -d run.bin -O
    ./nvmeparse -i run.bin -f '%T.%t %a qid=%{qid} cid=%{cid}\n' -F 'C,%a latency_ns=%{setup_complete_ns} status=%e\n'

`-D`는 분석기에서 상대 입력 경로의 기준 디렉터리를, 수집기에서는 상대 출력 prefix의 기준 디렉터리를 지정한다. `-`는 파이프를 의미한다. `-d`는 모든 setup·complete의 원본 tracepoint payload와 CPU, 타임스탬프, 디코딩용 메타데이터, 유실 수를 시간순으로 묶는다. `--qid`와 텍스트 포맷은 분석 출력을 제어한다. 바이너리는 nvmeparse 전용이며 파일이나 표준 입력으로 다시 읽을 수 있다. `-O`는 텍스트 행을, `-q`는 종료 통계를 숨긴다.

`-f`는 전체 행 포맷이고 `-F 'S,FORMAT'`, `-F 'C,FORMAT'`은 해당 action에 우선한다. 사용자 지정 포맷에서는 줄바꿈을 `\n`으로 직접 지정한다. `%T.%t`는 첫 이벤트 기준 시각, `%c`는 CPU, `%u`는 매칭된 completion 지연(µs), `%e`는 NVMe completion status다. `%{slba}`와 `%{nlb}`의 단위는 장치의 논리 블록이다. 지원 필드와 이스케이프는 `nvmeparse --help`에 표시한다. 기존 CSV 사용법은 `--format csv`다.

### 병합 파일 형식

8바이트 magic `NVMDMP1\n` 뒤로 프레임이 이어진다. 각 프레임은 종류 1바이트, CPU 번호와 payload 길이 각 4바이트(little-endian), payload 순서다. H는 캡처 레이아웃 JSON, R은 절대 trace-clock ns(u64)와 원본 이벤트 바이트, E는 레코드 수와 커널 유실 수(u64 두 개)를 담는다. 재생 시 E를 확인하여 잘린 파일을 검출한다.

## blktrace / blkparse 기능 대응

| 작업 | NVMe 명령 예시 | 동작 범위 |
|---|---|---|
| 다중 장치 수집 | `nvmetrace -d /dev/ng0n1 -d /dev/ng1n1 -o run` | 한 tracefs 인스턴스와 공통 시계로 기록한다. 장치 목록 파일은 `-I FILE`, tracefs 또는 debugfs 위치는 `-r DIR`로 지정한다. |
| 다중 입력 병합 | `nvmeparse -i run0 -i run1 -d combined.bin -O` | 서로 다른 컨트롤러의 raw prefix에 대해 부팅 ID, mono 시계, 페이지 크기와 이벤트 레이아웃을 대조한 뒤 시간순으로 병합한다. 독립 실행의 PID·CID와 시각을 잘못 합치는 것을 방지한다. 단일 입력에서는 기존 prefix, 병합 파일, stdin을 지원한다. |
| 시간·이벤트 선택 | `nvmeparse run -w 1.25:3 -a complete -a write -t` | 첫 이벤트 기준 [1.25초, 3초)의 쓰기 완료를 표시하고 선택한 매칭의 평균·최대 지연을 ns로 출력한다. 시간창 앞의 setup도 매칭에 사용한다. `-w END`는 0초부터다. |
| 액션 마스크 | `nvmetrace -d /dev/ng0n1 -A 3` | 두 CLI에서 NVMe 비트 1은 setup, 2는 complete다. 이름은 `-a`로 반복 지정한다. read/write/flush/discard는 분석기에서 매칭된 opcode로 선택한다. discard는 Dataset Management의 Deallocate 비트를 확인한다. |
| 태스크 통계 | `nvmeparse run -s`, `nvmeparse run -S w` | setup 당시 실행 중인 TID로 읽기·쓰기·완료를 집계한다. completion의 IRQ/worker TID는 별도다. q/r/w/c는 건수, Q/R/W/C는 바이트, N은 캐시된 이름 정렬이다. `--summary`와 `--verify`는 전체 진단만 출력한다. |
| 이름과 포맷 | `nvmetrace --task-names -d /dev/ng0n1`, `nvmeparse run --hash-by-name -s` | 명시한 경우 시작 시 커널 saved_cmdlines 캐시를 포함한다. 이름은 시점에 따라 누락되거나 오래될 수 있다. 같은 이름을 묶고 이름이 없는 키는 TID로 유지한다. `%p`는 이벤트 TID, `%{setup_pid}`는 매칭된 setup TID다. |
| 장치·용량 | `nvmeparse run -f '%D %d %S %n %N\n'` | sysfs에서 확인한 블록 장치 번호와 namespace별 논리 블록 크기를 사용한다. S/n은 512바이트 섹터 단위다. 구형 캡처에서 모든 대상의 논리 블록 크기를 아는 경우 `--lba-size 4096`처럼 지정한다. |
| 실행 진단 | `nvmeparse -v --verify --strict -i run` | CID 충돌·미매칭의 ctrl/QID/CID를 stderr에 출력한다. 두 도구의 `-V`는 프로그램 버전이다. |
| 포맷 버전 | `nvmetrace --trace-version 2 -d /dev/ng0n1` | NVMe 메타데이터 v1은 단일 namespace, v2는 대상 목록을 담는다. 기본은 장치 수에 맞춰 선택한다. 분석기의 옵션은 예상 버전을 검증한다. |

시간·action 필터와 태스크 통계는 분석 출력에 적용한다. 무결성 검증과 바이너리 덤프는 전체 구간을 유지하므로 좁은 시간창에서도 유실을 확인할 수 있다. `-b COUNT`는 라이브 분석에서 시간순 출력이 가능한 행을 COUNT개마다 flush한다. `%z` 시각은 수집 시작 시 realtime/mono 차이를 바탕으로 한 근사값이며, 지연 계산에는 mono 시계를 사용한다.

### 네트워크 수집

    # 수신 호스트. -H에는 실제 로컬 수신 주소를 지정한다.
    ./nvmetrace -l -H 192.0.2.10 -p 8462 -o run.stream
    # 송신 호스트
    sudo ./nvmetrace -d /dev/ng0n1 -H 192.0.2.10 -p 8462 -w 10
    # 수신 호스트
    ./nvmeparse -i run.stream --verify --strict

수신기는 기본으로 loopback에 바인딩하고 연결 하나를 파일 또는 stdout으로 전달한다. 파일명과 경로는 수신 측에서 결정한다. TCP는 파이프와 같은 NVMe 프레임을 사용하며 인증·암호화는 제공하지 않는다. 수신 데이터의 완전성과 loss는 분석기의 trailer 검사에서 확인한다. 수신기는 splice를 사용하며 `-s`로 read/write를 선택한다. 송신기는 raw 페이지를 read/write로 전달한다.

### 계층과 프로토콜 차이

블록 계층의 queue/insert/issue, merge/split/remap, plug/unplug, cgroup, block PDU 및 커널 시퀀스 번호에는 NVMe setup/complete만으로 재구성할 수 없는 정보가 있다. `-t`는 호스트 드라이버 setup→complete 구간을 측정한다. `%P`는 setup의 원본 CDW10~15 바이트, `%d`는 opcode 기반 R/W/F를 표시한다. 레코드·액션 비트·TCP 프로토콜은 NVMe 전용이다. `-M`은 block notification 레코드가 없는 이 형식에서 출력에 영향을 주지 않는다. 캡처 종료는 Ctrl-C 또는 수집기 PID에 SIGTERM을 보내면 된다. 커널 blktrace 세션을 제거하는 `-k` 동작은 제공하지 않는다.

비교 기준은 [blktrace.c](https://git.kernel.org/pub/scm/linux/kernel/git/axboe/blktrace.git/tree/blktrace.c), [blkparse.c](https://git.kernel.org/pub/scm/linux/kernel/git/axboe/blktrace.git/tree/blkparse.c), [blkparse_fmt.c](https://git.kernel.org/pub/scm/linux/kernel/git/axboe/blktrace.git/tree/blkparse_fmt.c)이다.
