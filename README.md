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
