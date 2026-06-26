#!/usr/bin/env bash
#
# ESP32_C5_WROOM_1_N8R8 빌드/플래시 올인원 스크립트 (macOS) — BUILD.md 자동화.
#
# 이 스크립트가 ESP-IDF 를 자동 활성화한다(idf.py/esptool 호출마다 활성화된
# 서브셸에서 실행). 미리 `esp_idf_554` 안 해도 된다. mpy-cross 는 Apple clang 을
# 강제하므로 IDF 와 무관하게 빌드된다.
#
# 옵션 — 환경변수 또는 `--플래그` 둘 다 가능(플래그가 우선):
#   PORT          | --port <P>          시리얼 포트 [기본: 자동 탐지]
#   BAUD          | --baud <N>          esptool read 보레이트 [기본 460800] ※USB-JTAG 무시
#   IDF_VER       | --idf-ver <V>       ESP-IDF 버전 [기본 5.5.4]
#   ESPRESSIF_DIR | --espressif-dir <D> espressif 설치 경로 [기본 ~/.espressif]
#   IDF_ACTIVATE  | --idf-activate <F>  활성화 스크립트 전체 경로
#                 [기본 $ESPRESSIF_DIR/tools/activate_idf_v$IDF_VER.sh]
#
# ── 사용자 명령 (보통 이것만 쓰면 됨) ──────────────────────────
#   ./run.sh build    # mpy-cross(필요시) + 펌웨어 빌드          [둘 다]
#   ./run.sh clean    # 펌웨어 build/ 전체 + mpy-cross 정리      [둘 다]
#   ./run.sh flash    # 빌드된 펌웨어를 보드에 플래시
#   ./run.sh all      # 처음부터: mpy-cross → 빌드 → erase → flash
#
# ── 세부 명령 (필요할 때만) ────────────────────────────────────
#   build:mpycross    # 호스트 mpy-cross 만 빌드 (Apple clang 강제)
#   build:fw          # 펌웨어만 빌드 (mpy-cross 있다고 가정)
#   build:cfg         # idf.py reconfigure (sdkconfig/MICROPY_MPYCROSS 변경 반영)
#   clean:fw          # idf.py clean (앱 산출물만, 빠름)
#   clean:full        # idf.py fullclean (build/ 전체)
#   clean:mpycross    # mpy-cross 산출물만 정리
#   flash:erase       # esptool 로 플래시 전체 지우기 (스텁 ON)
#   flash:monitor     # idf.py monitor (종료: Ctrl-])
#   flash:id          # esptool flash_id (연결/용량: "Detected flash size")
#   flash:check       # 8MiB 덤프해 전부 0xFF 인지 검사 (느림)
#
# 예) ./run.sh all --idf-ver 5.5.4        ./run.sh flash --port /dev/cu.usbmodemXXXX
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BOARD="$(basename "$SCRIPT_DIR")"                      # ESP32_C5_WROOM_1_N8R8
ESP32_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"           # micropython/ports/esp32
MPY_ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"      # micropython
MPYCROSS_BIN="$MPY_ROOT/mpy-cross/build/mpy-cross"

CHIP="esp32c5"
PORT="${PORT:-}"            # 비우면 자동 탐지 (idf.py/esptool 가 포트 스캔)
BAUD="${BAUD:-460800}"

# IDF 활성화 경로 — 전부 옵션으로 덮어쓸 수 있다. 기본은 홈(~/.espressif).
IDF_VER="${IDF_VER:-5.5.4}"
ESPRESSIF_DIR="${ESPRESSIF_DIR:-$HOME/.espressif}"
IDF_ACTIVATE="${IDF_ACTIVATE:-}"   # 비면 옵션 파싱 후 파생 (ESPRESSIF_DIR + IDF_VER)
PORTARG=""                          # 옵션 파싱 후 PORT 로 채움

require_activate() {
    [ -f "$IDF_ACTIVATE" ] && return 0
    echo "✗ IDF 활성화 스크립트 없음: $IDF_ACTIVATE" >&2
    echo "  IDF_VER / ESPRESSIF_DIR / IDF_ACTIVATE 로 지정하세요. 설치된 버전:" >&2
    ls "$ESPRESSIF_DIR/tools/"activate_idf_v*.sh 2>/dev/null \
        | sed -E 's#.*/activate_idf_v(.*)\.sh#    IDF_VER=\1#' >&2 || true
    exit 1
}

# activate 스크립트의 idf.py/esptool.py 는 alias 라 자식 프로세스로 상속되지 않는다.
# 그래서 활성화된 서브셸에서 venv python 으로 직접 호출한다. bash -c 의 $0 를 "bash"
# 로 줘야 activate 의 is_sourced() 가 통과한다(아니면 "should be sourced"→exit 1).
run_idf() {
    require_activate
    # UHCI(UART DMA) USER_C_MODULE — 있으면 빌드에 포함(esp32c5wroom transport/uart_dma 가 사용).
    # 없으면 무시(미포함). 모듈이 펌웨어에 있으면 ESP 측 registry 가 uart_dma 를 선택 가능.
    local UM="$ESP32_DIR/usercmod/uhci/micropython.cmake"
    [ -f "$UM" ] || UM=""
    # shellcheck disable=SC2016
    ACT="$IDF_ACTIVATE" CWD="$ESP32_DIR" MPYX="$MPYCROSS_BIN" BRD="$BOARD" UM="$UM" \
    bash -c '
        . "$ACT" >/dev/null || { echo "✗ IDF 활성화 실패: $ACT" >&2; exit 1; }
        export MICROPY_MPYCROSS="$MPYX"
        cd "$CWD" || exit 1
        if [ -n "$UM" ]; then
            exec python "$IDF_PATH/tools/idf.py" -D MICROPY_BOARD="$BRD" -D USER_C_MODULES="$UM" "$@"
        fi
        exec python "$IDF_PATH/tools/idf.py" -D MICROPY_BOARD="$BRD" "$@"
    ' bash "$@"
}
run_esptool() {
    require_activate
    # shellcheck disable=SC2016
    ACT="$IDF_ACTIVATE" bash -c '
        . "$ACT" >/dev/null || { echo "✗ IDF 활성화 실패: $ACT" >&2; exit 1; }
        exec python -m esptool "$@"
    ' bash "$@"
}

fsize() { [ -f "$1" ] && du -h "$1" | awk '{print $1}' || echo "-"; }

# build 후 산출물 경로 + 역할 + 플래시 오프셋 안내.
print_build_output() {
    local b="$ESP32_DIR/build"
    echo ""
    echo "── 빌드 산출물 ($b) ──"
    printf '  %-38s %s\n' "micropython.bin ($(fsize "$b/micropython.bin"))"        "앱 펌웨어(MicroPython 인터프리터)  @0x10000 (factory)"
    printf '  %-38s %s\n' "bootloader/bootloader.bin"                              "2nd stage 부트로더                 @0x2000 (C5)"
    printf '  %-38s %s\n' "partition_table/partition-table.bin"                    "파티션 테이블                       @0x8000"
    printf '  %-38s %s\n' "flasher_args.json"                                      "각 bin 오프셋 SSOT (esptool 직접 구울 때 참고)"
    echo "  → 한 번에 굽기: ./run.sh flash   (idf.py 가 위 오프셋대로 기록)"
    echo "  → 파일시스템(LFS2)은 factory 뒤 ~5MiB 잔여 영역에 보드가 부팅 시 자동 생성"
}

# ── build 그룹 ──────────────────────────────────────────────
do_build_mpycross() {
    echo "▶ mpy-cross 빌드 (Apple clang 강제)"
    make -C "$MPY_ROOT/mpy-cross" CC=/usr/bin/clang
    echo "✔ $MPYCROSS_BIN"
}
ensure_mpycross() { [ -x "$MPYCROSS_BIN" ] || do_build_mpycross; }

do_build_fw() {
    echo "▶ 펌웨어 빌드 ($BOARD, IDF v$IDF_VER)"
    run_idf build
    echo "✔ 빌드 완료"
    print_build_output
}
do_reconfigure() { ensure_mpycross; echo "▶ reconfigure ($BOARD)"; run_idf reconfigure; }

# 사용자용: mpy-cross(필요시) + 펌웨어
do_build() { ensure_mpycross; do_build_fw; }

# ── clean 그룹 ──────────────────────────────────────────────
do_clean_fw()       { echo "▶ clean: idf.py clean (앱 산출물만)"; run_idf clean; }
do_clean_full()     { echo "▶ clean: idf.py fullclean (build/ 전체)"; run_idf fullclean; }
do_clean_mpycross() { echo "▶ clean: mpy-cross 정리"; make -C "$MPY_ROOT/mpy-cross" clean; }

# 사용자용: 펌웨어 build/ 전체 + mpy-cross 둘 다
do_clean() { do_clean_full; do_clean_mpycross; echo "✔ 전체 정리 완료"; }

# ── flash 그룹 ──────────────────────────────────────────────
do_flash() {
    echo "▶ 플래시 ($BOARD)"
    # shellcheck disable=SC2086
    run_idf $PORTARG flash
    echo "✔ 플래시 완료"
}
do_flash_erase() {
    echo "▶ 플래시 전체 지우기 (esptool, 스텁 ON)"
    # shellcheck disable=SC2086
    run_esptool --chip "$CHIP" $PORTARG erase_flash
    echo "✔ erase 완료"
}
do_flash_monitor() {
    # shellcheck disable=SC2086
    run_idf $PORTARG monitor
}
do_flash_id() {
    # shellcheck disable=SC2086
    run_esptool --chip "$CHIP" $PORTARG flash_id
}
do_flash_check() {
    local dump; dump="$(mktemp)"
    echo "▶ 8MiB 덤프 후 0xFF 검사 (시간 걸림)"
    # shellcheck disable=SC2086
    run_esptool --chip "$CHIP" $PORTARG -b "$BAUD" read_flash 0 0x800000 "$dump"
    python3 -c "import sys; d=open(sys.argv[1],'rb').read(); n=len(d); ff=d.count(0xff); \
print(f'크기 {n} bytes ({n//1024//1024}MiB)'); \
print('✔ 전부 0xFF — 완전히 지워짐' if ff==n else f'✗ 0xFF 아닌 바이트 {n-ff}개 남음')" "$dump"
    rm -f "$dump"
}

# ── all ─────────────────────────────────────────────────────
do_all() {
    echo "▶ ALL: mpy-cross → build → erase → flash"
    do_build_mpycross
    do_build_fw
    do_flash_erase
    do_flash
    echo "✔ ALL 완료"
}

usage() { sed -n '2,36p' "$0"; }

# ── 옵션(--) + 명령 파싱 ───────────────────────────────────
# 옵션은 명령 앞/뒤 어디 와도 된다. 환경변수가 기본, --플래그가 우선.
CMD=""
while [ $# -gt 0 ]; do
    case "$1" in
        --port)            [ $# -ge 2 ] || { echo "✗ --port 값 필요" >&2; exit 1; }; PORT="$2"; shift 2 ;;
        --port=*)          PORT="${1#*=}"; shift ;;
        --baud)            [ $# -ge 2 ] || { echo "✗ --baud 값 필요" >&2; exit 1; }; BAUD="$2"; shift 2 ;;
        --baud=*)          BAUD="${1#*=}"; shift ;;
        --idf-ver)         [ $# -ge 2 ] || { echo "✗ --idf-ver 값 필요" >&2; exit 1; }; IDF_VER="$2"; shift 2 ;;
        --idf-ver=*)       IDF_VER="${1#*=}"; shift ;;
        --espressif-dir)   [ $# -ge 2 ] || { echo "✗ --espressif-dir 값 필요" >&2; exit 1; }; ESPRESSIF_DIR="$2"; shift 2 ;;
        --espressif-dir=*) ESPRESSIF_DIR="${1#*=}"; shift ;;
        --idf-activate)    [ $# -ge 2 ] || { echo "✗ --idf-activate 값 필요" >&2; exit 1; }; IDF_ACTIVATE="$2"; shift 2 ;;
        --idf-activate=*)  IDF_ACTIVATE="${1#*=}"; shift ;;
        -h|--help)         CMD="help"; shift ;;
        --)                shift ;;
        --*)               echo "알 수 없는 옵션: $1" >&2; usage; exit 1 ;;
        *)  if [ -z "$CMD" ]; then CMD="$1"; shift
            else echo "여분 인자: $1" >&2; usage; exit 1; fi ;;
    esac
done

# 옵션 반영 후 파생값 계산.
IDF_ACTIVATE="${IDF_ACTIVATE:-$ESPRESSIF_DIR/tools/activate_idf_v${IDF_VER}.sh}"
[ -n "$PORT" ] && PORTARG="-p $PORT"

case "${CMD:-help}" in
    # 사용자 명령
    build)          do_build ;;
    clean)          do_clean ;;
    flash)          do_flash ;;
    all)            do_all ;;
    # 세부 명령
    build:mpycross) do_build_mpycross ;;
    build:fw)       do_build_fw ;;
    build:cfg)      do_reconfigure ;;
    clean:fw)       do_clean_fw ;;
    clean:full)     do_clean_full ;;
    clean:mpycross) do_clean_mpycross ;;
    flash:erase)    do_flash_erase ;;
    flash:monitor)  do_flash_monitor ;;
    flash:id)       do_flash_id ;;
    flash:check)    do_flash_check ;;
    help)           usage ;;
    *) echo "알 수 없는 명령: $CMD" >&2; usage; exit 1 ;;
esac
