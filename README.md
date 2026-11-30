# nvmetrace

Linux PCIe NVMe 단일 컨트롤러의 generic namespace를 대상으로 한 연속 수집기와 독립 분석기. 두 실행 파일은 C로 작성했다. 빌드에는 Linux 헤더, C 컴파일러와 json-c 개발 패키지(Debian/Ubuntu의 `libjson-c-dev`)가 필요하다. 수집에는 마운트된 tracefs와 NVMe tracepoint가 필요하다. 분석기는 little-endian Linux capture를 읽는다. 빌드한 디렉터리에서 실행한다.

## 빌드 및 호환성 확인

    make
    make check  # 합성 데이터 회귀 테스트에만 Python 3 사용
    sudo ./nvmetrace -d /dev/ng0n1 --check

## 수집 및 분석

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
