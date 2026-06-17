# ESP32_C5_WROOM_1_N8R8 빌드 가이드 (macOS)

ESP32-C5 (8MiB flash N8 + 8MiB Quad PSRAM R8) 용 MicroPython 펌웨어 빌드 절차.

> 아래 모든 단계는 [run.sh](run.sh) 로 자동화돼 있다. 처음부터 한 번에:
> `esp_idf_554 && ./run.sh all` (mpycross→build→erase→flash). 개별 명령은 `./run.sh help`.
> 이 문서는 그 내부 동작·함정을 설명한다.

## 요구사항

- **ESP-IDF v5.5.4** (MicroPython master 권장 v5.5.x, v6.0 미지원).
  이 머신에선 `esp_idf_554` 로 활성화 (`IDF_PATH=~/.espressif/v5.5.4/esp-idf`).
- macOS 호스트 컴파일러: Apple clang(`/usr/bin/clang`) 또는 Homebrew clang.

---

## 1. mpy-cross (호스트 도구) — ★IDF 환경 밖에서 빌드

mpy-cross 는 **맥에서 도는 호스트 프로그램**이다. ESP-IDF venv 안에서 빌드하면
호스트 `clang` 이 Apple `ld` 대신 LLVM `ld.lld` 를 잡아 다음 에러가 난다:

```
ld.lld: error: unknown argument '-dead_strip'
ld.lld: error: unknown emulation: ap      # '-Wl,-map' 을 '-m ap' 로 오해
```

(`mpy-cross/Makefile` 이 macOS 에서 Apple ld 전용 플래그 `-dead_strip`/`-map` 을 쓰는데
`ld.lld` 가 이를 모르기 때문.)

### 해결 — 둘 중 하나

```bash
# (a) IDF 환경을 끈 새 터미널/`deactivate` 상태에서:
cd micropython
make -C mpy-cross

# (b) IDF 환경 안이라도 Apple clang 을 강제(=Apple ld 사용):
cd micropython
make -C mpy-cross CC=/usr/bin/clang
```

`build/mpy-cross` 가 생기면 성공(`./mpy-cross/build/mpy-cross --version` 로 확인).

클린(재빌드/컴파일러 교체 시):

```bash
cd micropython
make -C mpy-cross clean        # mpy-cross/build/ 산출물 삭제
# 또는 동등하게: rm -rf mpy-cross/build
```

> ★잘못된 컴파일러(esp-clang→ld.lld)로 한 번 빌드해 깨진 오브젝트가 남았다면,
> 그냥 다시 `make` 해도 안 잡힐 수 있다. `make -C mpy-cross clean` 후 위 (a)/(b)
> 방법으로 Apple clang 으로 다시 빌드한다.
>
> ★중요: 펌웨어 빌드(`idf.py build`)는 IDF 환경 안에서 `make -C mpy-cross` 를 **다시
> 호출**한다(`py/mkrules.cmake`). 그러면 또 esp-clang→ld.lld 로 깨진다. 그래서 미리
> 빌드한 것만으로는 부족하고, 아래 2단계처럼 `MICROPY_MPYCROSS` 로 그 바이너리를
> 직접 지정해 **재빌드 자체를 건너뛴다**.

---

## 2. 펌웨어 빌드 (ESP-IDF v5.5.4)

```bash
esp_idf_554                       # IDF v5.5.4 활성화
cd micropython/ports/esp32

# 1단계에서 만든 호스트 mpy-cross 를 직접 지정 → idf.py 가 mpy-cross 를 재빌드하지 않음.
export MICROPY_MPYCROSS="$(cd ../.. && pwd)/mpy-cross/build/mpy-cross"

idf.py -D MICROPY_BOARD=ESP32_C5_WROOM_1_N8R8 reconfigure   # 환경변수 반영(최초 1회/변경 시)
idf.py -D MICROPY_BOARD=ESP32_C5_WROOM_1_N8R8 build
```

`MICROPY_MPYCROSS` 가 환경에 있으면 `py/mkrules.cmake` 가 mpy-cross 빌드 의존성을
만들지 않고 그 바이너리를 그대로 쓴다(makemanifest.py 도 동일). 이미 빌드 디렉터리가
이 변수 없이 configure 된 상태면 `reconfigure` 로 한 번 반영해야 한다.

산출물: `build/micropython.bin` (및 bootloader / partition-table bin).

> 최초 빌드 시 컴포넌트 매니저가 의존성을 받을 수 있다(네트워크 필요).

---

## 3. 플래시

```bash
idf.py -D MICROPY_BOARD=ESP32_C5_WROOM_1_N8R8 -p <PORT> flash monitor
# 예) -p /dev/cu.usbmodemXXXX   (모니터 종료: Ctrl-])
```

- C5 부트로더 오프셋은 **0x2000** (board.json `flash_offset`). idf.py 가 알아서 처리.
- esptool 로 직접 굽는다면 `build/flasher_args.json` 의 오프셋을 따른다.

### 플래시 전체 지우기(erase) + 확인

```bash
# ★esptool 직접 호출(스텁 ON 이 기본) — chip-erase 가능.
esptool.py --chip esp32c5 -p <PORT> erase_flash
esptool.py --chip esp32c5 erase_flash
```

> ★`idf.py erase-flash` 는 C5 에서 실패한다. C5 는 IDF v5.5.x 에서 아직 bringup
> 상태(`CONFIG_IDF_ENV_BRINGUP=y`)라 `CONFIG_ESPTOOLPY_NO_STUB=y` 가 켜지고, idf.py
> 가 esptool 을 `--no-stub` 로 돌린다. ROM 부트로더엔 `erase_flash` 가 없어서
> "ROM does not support function erase_flash" 로 죽는다. esptool 을 직접 부르면
> 스텁이 올라가 정상 동작한다(스텁=RAM 에 잠깐 올리는 고성능 플래시 도우미).
>
> ★서브명령 표기: esptool **v4.x 는 언더스코어**(`erase_flash`/`write_flash`/`flash_id`),
> v5.x 는 하이픈도 허용. `-p`(또는 `--port`)도 정확히 — `-port` 는 안 먹는다.

지워졌는지 확인(지워진 플래시는 전부 `0xFF`):

```bash
# (1) 칩 용량이 8MB 인지 — 출력의 "Detected flash size: 8MB" 확인
esptool.py --chip esp32c5 -p <PORT> flash_id
esptool.py --chip esp32c5 flash_id

# (2) 내용이 실제로 전부 0xFF 인지 — 8MiB 덤프 후 검사(-b 로 속도↑)
esptool.py --chip esp32c5 -p <PORT> -b 921600 read_flash 0 0x800000 flashdump.bin
esptool.py --chip esp32c5 -b 921600 read_flash 0 0x800000 flashdump.bin
python3 -c "d=open('flashdump.bin','rb').read(); n=len(d); ff=d.count(0xff); \
print(f'크기 {n} bytes ({n//1024//1024}MiB)'); \
print('✔ 전부 0xFF — 완전히 지워짐' if ff==n else f'✗ 0xFF 아닌 바이트 {n-ff}개 남음')"
```

`0x800000` = 8388608 = 8MiB. `erase_flash` 는 칩 크기와 무관하게 전체를 지운다.

---

## 4. 클린(clean) / 재빌드

빌드 산출물은 `ports/esp32/build/` 에 생긴다(plain `idf.py` 는 보드와 무관하게 `build`
디렉터리를 공유한다 — 아래 ★보드 전환 주의 참고).

```bash
cd micropython/ports/esp32

# (a) 앱만 정리 — 오브젝트/링크 산출물 삭제, CMake 구성·sdkconfig 은 유지(빠름)
idf.py -D MICROPY_BOARD=ESP32_C5_WROOM_1_N8R8 clean

# (b) 완전 정리 — build/ 전체(=CMake 캐시·sdkconfig 포함) 삭제
idf.py -D MICROPY_BOARD=ESP32_C5_WROOM_1_N8R8 fullclean
#   또는 동등하게:
rm -rf build
```

- `clean` 으로 안 잡히는 캐시(예: `sdkconfig.defaults`/cmake 변경 미반영, 컴포넌트
  매니저 의존성 꼬임)는 `fullclean` 으로 해결한다.
- `fullclean` 후 첫 빌드는 다시 configure 가 필요하므로 2단계처럼
  `MICROPY_MPYCROSS` 를 export 한 상태에서 `reconfigure` → `build` 순으로 진행한다.

```bash
export MICROPY_MPYCROSS="$(cd ../.. && pwd)/mpy-cross/build/mpy-cross"
idf.py -D MICROPY_BOARD=ESP32_C5_WROOM_1_N8R8 reconfigure
idf.py -D MICROPY_BOARD=ESP32_C5_WROOM_1_N8R8 build
```

> ★보드 전환 주의: 같은 `build/` 를 쓰는 다른 C5 보드(`ESP32_GENERIC_C5` 등)로
> 바꿔 빌드하려면 먼저 `fullclean`(또는 `rm -rf build`) 하거나, `-B build-<BOARD>`
> 로 보드별 빌드 디렉터리를 분리한다. 안 그러면 이전 보드의 sdkconfig 가 남아 섞인다.

---

## 보드 구성 요약

| 항목 | 값 | 근거 파일 |
|---|---|---|
| flash | 8MiB (N8) | [sdkconfig.board](sdkconfig.board) `CONFIG_ESPTOOLPY_FLASHSIZE_8MB` |
| PSRAM | 8MiB Quad (R8) | 공통 `sdkconfig.spiram_quad` (부팅 자동감지) |
| 파티션 | 펌웨어 3MiB + 잔여 ~5MiB 자동 vfs(LFS2) | [../../partitions-8MiBplus.csv](../../partitions-8MiBplus.csv) |
| 베이스 | ESP32_GENERIC_C5 + 8MB flash | [mpconfigboard.cmake](mpconfigboard.cmake) |

파일시스템은 명시적 vfs 파티션 없이 `ports/esp32/main.c` 가 마지막 파티션~flash 끝
잔여 공간을 자동으로 vfs 로 등록한다(4MiBplus 와 동일 방식).
