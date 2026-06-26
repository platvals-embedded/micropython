/*
 * uhci — MicroPython USER_C_MODULE: ESP32 UART DMA(UHCI) 백엔드.
 *
 * machine.UART 호환 API(read/write/any/irq)를 UHCI(UART DMA) 위에 제공해, ESP 쪽
 * transport/uart_dma.py(UartDma) 가 그대로 얹히게 한다(같은 uart_framing 와이어).
 * MicroPython 표준 UART 는 DMA 를 안 쓰므로(ISR+ring) 이 모듈로만 UART DMA 가 가능.
 *
 * 설계:
 *   - uart_param_config + uart_set_pin 으로 UART 구성(uart_driver_install 안 함 — UHCI 가
 *     같은 포트의 DMA 경로를 소유. machine.UART 와 같은 포트 동시 사용 불가).
 *   - uhci_new_controller(idle_eof=1) → 프레임(idle) 단위 RX. uhci_receive 로 DMA 버퍼 mount.
 *   - rx 콜백(ISR): 수신분을 C 바이트 ring 에 복사 + (EOF 면) re-arm 세마포어 give +
 *     user irq 를 mp_sched_schedule 로 깨움. uhci_receive/transmit 는 ISR-safe 아님 →
 *     re-arm 은 전용 rx 태스크(task context)에서 수행.
 *   - read(n): ring 에서 논블로킹 drain → bytes|None. write(buf): DMA TX(정렬 버퍼).
 *
 * ★ 런타임(DMA 타이밍/정렬/re-arm 윈도우/IRAM)은 보드 bring-up 에서 검증 필요. 컴파일은
 *   IDF 5.5.4 API 기준. uhci 모듈이 없으면 registry 가 uart_cpu 로 자동 폴백한다.
 */
#include "py/runtime.h"
#include "py/mphal.h"
#include "py/mperrno.h"

#include "driver/uhci.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <string.h>

/* 진단 출력은 mp_printf(&mp_plat_print, ...) 로 — MicroPython print() 와 같은 콘솔 채널이라
   IDF 로그레벨(CONFIG_LOG_DEFAULT_LEVEL=ERROR 라 ESP_LOGI 억제됨)과 무관하게 항상 보인다. */

#define UHCI_RING_SIZE   2048u            /* RX 소프트 소비링(STM32 circular ring 대응): DMA→여기 복사,
                                             read 가 소비. asyncio 소비 지연을 흡수하는 안전버퍼 */
#define UHCI_DMA_RX_SIZE 256u             /* per-transaction 착지버퍼(순환 아님 — 프레임마다 re-mount).
                                             idle_eof=프레임 1개/transaction, 최대 프레임 ~74B
                                             (COBS(70+CRC2)+0x00) 라 256 충분(구 1024 는 ~14배 과대) */
#define UHCI_TX_SIZE     256u             /* DMA 송신버퍼(프레임 ≤ CTRL_INLINE_MSG_MAX) */
#define UHCI_DMA_ALIGN   64u              /* 캐시라인 여유 정렬 */

typedef struct _uhci_uart_obj_t {
    mp_obj_base_t base;
    uhci_controller_handle_t ctrl;
    int uart_port;
    uint8_t *ring;                        /* UHCI_RING_SIZE */
    volatile uint32_t r_head, r_tail;     /* ISR 생산(tail), read 소비(head) */
    uint8_t *dma_rx;                       /* DMA-capable mount 버퍼 */
    uint8_t *tx_buf;                       /* DMA-capable 정렬 송신버퍼 */
    SemaphoreHandle_t rearm;               /* ISR → rx 태스크: EOF 후 re-arm */
    TaskHandle_t rx_task;
    mp_obj_t irq_cb;                       /* user irq (mp_sched 로 호출) 또는 MP_OBJ_NULL */
    volatile bool running;
    volatile bool task_done;               /* rx 태스크 종료 표시(deinit 가 join) */
    volatile uint32_t rx_evt, rx_bytes, tx_cnt;   /* 진단 카운터(stats()) */
} uhci_uart_obj_t;

const mp_obj_type_t uhci_uart_type;

/* ── RX ring (SPSC: ISR=producer, read()=consumer) ─────────────────────────── */
static inline uint32_t ring_count(uhci_uart_obj_t *s) {
    return (s->r_tail - s->r_head);
}
static void ring_push(uhci_uart_obj_t *s, const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if ((s->r_tail - s->r_head) >= UHCI_RING_SIZE) {
            s->r_head++;                   /* overflow → drop-oldest */
        }
        s->ring[s->r_tail % UHCI_RING_SIZE] = p[i];
        s->r_tail++;
    }
}

/* ── UHCI rx 콜백 (ISR/GDMA) — 수신분 ring 복사 + EOF 시 re-arm + irq 깨움 ── */
static bool uhci_rx_cb(uhci_controller_handle_t ctrl, const uhci_rx_event_data_t *edata, void *user) {
    uhci_uart_obj_t *s = (uhci_uart_obj_t *)user;
    BaseType_t woken = pdFALSE;
    s->rx_evt++;                                       /* 진단(ISR 안전 — 단순 증가) */
    if (edata->recv_size) {
        s->rx_bytes += (uint32_t)edata->recv_size;
        ring_push(s, edata->data, (uint32_t)edata->recv_size);
    }
    if (edata->flags.totally_received) {
        xSemaphoreGiveFromISR(s->rearm, &woken);   /* rx 태스크가 re-mount */
    }
    if (s->irq_cb != MP_OBJ_NULL) {
        mp_sched_schedule(s->irq_cb, MP_OBJ_FROM_PTR(s));  /* asyncio 펌프 깨움 */
    }
    return woken == pdTRUE;
}

/* ── rx 태스크: EOF 마다 uhci_receive 재-mount (uhci_receive 는 ISR-safe 아님) ── */
static void uhci_rx_task(void *arg) {
    uhci_uart_obj_t *s = (uhci_uart_obj_t *)arg;
    (void)uhci_receive(s->ctrl, s->dma_rx, UHCI_DMA_RX_SIZE);   /* 초기 mount */
    while (s->running) {
        /* 100ms 타임아웃 — sem 을 놓쳐도 running 을 주기 점검(deinit 종료 보장). */
        if (xSemaphoreTake(s->rearm, pdMS_TO_TICKS(100)) == pdTRUE && s->running) {
            (void)uhci_receive(s->ctrl, s->dma_rx, UHCI_DMA_RX_SIZE);
        }
    }
    s->task_done = true;                                /* deinit 가 free 전에 이걸 기다린다 */
    vTaskDelete(NULL);
}

/* ── 생성: uhci.Uart(uart_id, baud, tx=, rx=) ──────────────────────────────── */
static mp_obj_t uhci_uart_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *all_args) {
    enum { ARG_id, ARG_baud, ARG_tx, ARG_rx };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_id,   MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0} },
        { MP_QSTR_baud, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 115200} },
        { MP_QSTR_tx,   MP_ARG_KW_ONLY | MP_ARG_INT,  {.u_int = -1} },
        { MP_QSTR_rx,   MP_ARG_KW_ONLY | MP_ARG_INT,  {.u_int = -1} },
    };
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed), allowed, args);

    uhci_uart_obj_t *s = mp_obj_malloc_with_finaliser(uhci_uart_obj_t, &uhci_uart_type);
    s->uart_port = args[ARG_id].u_int;
    s->ctrl = NULL;
    s->r_head = s->r_tail = 0;
    s->irq_cb = MP_OBJ_NULL;
    s->running = true;
    s->rx_task = NULL;
    s->task_done = false;
    s->rx_evt = s->rx_bytes = s->tx_cnt = 0;

    /* UART 파라미터/핀 (driver_install 안 함 — UHCI 가 DMA 경로 소유) */
    uart_config_t uc = {
        .baud_rate = args[ARG_baud].u_int,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    check_esp_err(uart_param_config(s->uart_port, &uc));
    check_esp_err(uart_set_pin(s->uart_port, args[ARG_tx].u_int, args[ARG_rx].u_int,
                               UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    /* 버퍼: ring(일반), DMA rx/tx(DMA-capable 내부 RAM, 정렬) */
    s->ring   = m_new(uint8_t, UHCI_RING_SIZE);
    s->dma_rx = heap_caps_aligned_alloc(UHCI_DMA_ALIGN, UHCI_DMA_RX_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s->tx_buf = heap_caps_aligned_alloc(UHCI_DMA_ALIGN, UHCI_TX_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s->dma_rx || !s->tx_buf) {
        mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("uhci dma buffer alloc"));
    }
    s->rearm = xSemaphoreCreateBinary();

    uhci_controller_config_t cfg = {
        .uart_port = s->uart_port,
        .tx_trans_queue_depth = 4,
        .max_receive_internal_mem = UHCI_DMA_RX_SIZE,
        .max_transmit_size = UHCI_TX_SIZE,
        .dma_burst_size = 32,
        .rx_eof_flags.idle_eof = 1,        /* UART idle → 프레임 단위 RX 완료 */
    };
    check_esp_err(uhci_new_controller(&cfg, &s->ctrl));

    uhci_event_callbacks_t cbs = { .on_rx_trans_event = uhci_rx_cb, .on_tx_trans_done = NULL };
    check_esp_err(uhci_register_event_callbacks(s->ctrl, &cbs, s));

    xTaskCreate(uhci_rx_task, "uhci_rx", 3072, s, 12, &s->rx_task);
    mp_printf(&mp_plat_print, "[uhci] ready port=%d baud=%d tx=%d rx=%d\n",
              s->uart_port, args[ARG_baud].u_int, args[ARG_tx].u_int, args[ARG_rx].u_int);
    return MP_OBJ_FROM_PTR(s);
}

/* ── read(n) → bytes|None (논블로킹 drain) ─────────────────────────────────── */
static mp_obj_t uhci_uart_read(mp_obj_t self_in, mp_obj_t n_in) {
    uhci_uart_obj_t *s = MP_OBJ_TO_PTR(self_in);
    uint32_t want = mp_obj_get_int(n_in);
    uint32_t have = ring_count(s);
    uint32_t n = (want < have) ? want : have;
    if (n == 0) {
        return mp_const_none;              /* machine.UART.read 호환(없으면 None) */
    }
    vstr_t v; vstr_init_len(&v, n);
    for (uint32_t i = 0; i < n; i++) {
        ((byte *)v.buf)[i] = s->ring[s->r_head % UHCI_RING_SIZE];
        s->r_head++;
    }
    return mp_obj_new_bytes_from_vstr(&v);
}
static MP_DEFINE_CONST_FUN_OBJ_2(uhci_uart_read_obj, uhci_uart_read);

/* ── any() → ring 잔량 ──────────────────────────────────────────────────────── */
static mp_obj_t uhci_uart_any(mp_obj_t self_in) {
    uhci_uart_obj_t *s = MP_OBJ_TO_PTR(self_in);
    return mp_obj_new_int(ring_count(s));
}
static MP_DEFINE_CONST_FUN_OBJ_1(uhci_uart_any_obj, uhci_uart_any);

/* ── write(buf) → 전송 바이트수 (DMA, 정렬 버퍼). size 정렬 패딩=0x00(프레이밍 무해) ── */
static mp_obj_t uhci_uart_write(mp_obj_t self_in, mp_obj_t buf_in) {
    uhci_uart_obj_t *s = MP_OBJ_TO_PTR(self_in);
    mp_buffer_info_t bi;
    mp_get_buffer_raise(buf_in, &bi, MP_BUFFER_READ);
    if (bi.len == 0) {
        return mp_obj_new_int(0);
    }
    if (bi.len > UHCI_TX_SIZE) {
        mp_raise_ValueError(MP_ERROR_TEXT("uhci write too large"));
    }
    /* 이전 TX 완료 대기(버퍼 재사용 보호) → 복사 → 정렬 패딩(0x00) → DMA 송신.
       uhci_transmit 은 write_buffer 와 **write_size** 둘 다 int_mem_align(gdma 제약, 값 미상)의
       배수를 요구한다. 값을 모르므로 캐시라인 상한 UHCI_DMA_ALIGN(64)의 배수로 패딩하면 어떤
       int_mem_align(≤64)에도 안전하다. 패딩 0x00 은 수신측 FrameRx 가 빈 delimiter 로 무시(무해). */
    (void)uhci_wait_all_tx_transaction_done(s->ctrl, 50);
    memcpy(s->tx_buf, bi.buf, bi.len);
    size_t tx_len = (bi.len + (UHCI_DMA_ALIGN - 1u)) & ~((size_t)(UHCI_DMA_ALIGN - 1u));
    if (tx_len > UHCI_TX_SIZE) tx_len = UHCI_TX_SIZE;
    for (size_t i = bi.len; i < tx_len; i++) s->tx_buf[i] = 0x00;  /* 패딩=빈 delimiter(무해) */
    check_esp_err(uhci_transmit(s->ctrl, s->tx_buf, tx_len));
    s->tx_cnt++;
    return mp_obj_new_int(bi.len);
}
static MP_DEFINE_CONST_FUN_OBJ_2(uhci_uart_write_obj, uhci_uart_write);

/* ── stats() → {rx_evt, rx_bytes, tx_cnt, ring} (런타임 진단 — 로그가 부족할 때 REPL 쿼리) ── */
static mp_obj_t uhci_uart_stats(mp_obj_t self_in) {
    uhci_uart_obj_t *s = MP_OBJ_TO_PTR(self_in);
    mp_obj_t d = mp_obj_new_dict(4);
    mp_obj_dict_store(d, MP_ROM_QSTR(MP_QSTR_rx_evt),   mp_obj_new_int(s->rx_evt));
    mp_obj_dict_store(d, MP_ROM_QSTR(MP_QSTR_rx_bytes), mp_obj_new_int(s->rx_bytes));
    mp_obj_dict_store(d, MP_ROM_QSTR(MP_QSTR_tx_cnt),   mp_obj_new_int(s->tx_cnt));
    mp_obj_dict_store(d, MP_ROM_QSTR(MP_QSTR_ring),     mp_obj_new_int(ring_count(s)));
    return d;
}
static MP_DEFINE_CONST_FUN_OBJ_1(uhci_uart_stats_obj, uhci_uart_stats);

/* ── irq(cb) — RX 이벤트 시 cb 를 mp_sched 로 호출(asyncio 펌프 깨움). cb=None → 해제 ── */
static mp_obj_t uhci_uart_irq(mp_obj_t self_in, mp_obj_t cb_in) {
    uhci_uart_obj_t *s = MP_OBJ_TO_PTR(self_in);
    s->irq_cb = (cb_in == mp_const_none) ? MP_OBJ_NULL : cb_in;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(uhci_uart_irq_obj, uhci_uart_irq);

/* ── deinit() — 컨트롤러/태스크/버퍼 정리 ───────────────────────────────────── */
static mp_obj_t uhci_uart_deinit(mp_obj_t self_in) {
    uhci_uart_obj_t *s = MP_OBJ_TO_PTR(self_in);

    /* ★ 재생성 크래시 근본원인: rx_task 가 EOF 마다 uhci_receive 를 재-mount 해 RX FSM 이
       영구 armed(UHCI_RX_FSM_RUN). 이 상태의 uhci_del_controller 는 ESP_ERR_INVALID_STATE 로
       조기 리턴 → GDMA/HW/platform 슬롯/컨트롤러 메모리가 정리 안 된 채 남고, 우리는 그 위에서
       살아있는 GDMA 가 가리키는 dma_rx 를 free → use-after-free → 다음 make_new 가 ROM memcpy 중
       store-fault. 수정: (1) 먼저 rx_task 정지/조인해 새 mount 를 막고, (2) idle-EOF 로 RX FSM 이
       ENABLE 로 복귀하도록 del 을 재시도하여 ESP_OK 를 강제한 뒤, (3) 그제서야 버퍼를 free. */

    /* (1) rx 태스크 정지: 재-mount 금지 표시 → 깨움 → 종료(join). 이로써 더는 새 uhci_receive 가
           일어나지 않는다(uhci.c:96 의 `&& s->running` 가드가 false 를 본다). */
    s->running = false;
    if (s->rearm) xSemaphoreGive(s->rearm);
    if (s->rx_task) {
        for (int i = 0; i < 100 && !s->task_done; i++) mp_hal_delay_ms(2);  /* ≤200ms join */
        s->rx_task = NULL;
    }

    /* (2) 컨트롤러 삭제. RX 가 아직 armed(RUN)면 IDF 가 ESP_ERR_INVALID_STATE 를 반환한다.
           idle_eof 모드이므로 회선이 idle 이면 진행 중 트랜잭션이 idle-EOF 콜백을 한 번 타고
           RX FSM 이 ENABLE 로 복귀(IDF uhci.c:154-157) → del 통과. STM32 가 송신을 멈춘 상태여야
           idle 이 보장되므로, del 성공까지 짧게 재시도(≈최대 600ms)한다. del 이 GDMA RX/TX 채널을
           실제로 떼어내야 dma_rx 를 가리키던 디스크립터가 사라져 이후 free 가 안전해진다.
           ESP32-C5 는 SOC_UHCI_NUM==1 이라 del 성공이 재-new 가능의 전제조건이기도 하다. */
    if (s->ctrl) {
        esp_err_t derr = ESP_ERR_INVALID_STATE;
        for (int i = 0; i < 50; i++) {                 /* 50 × 12ms ≈ 600ms */
            derr = uhci_del_controller(s->ctrl);
            if (derr == ESP_OK) break;
            mp_hal_delay_ms(12);                       /* idle-EOF 가 RX FSM 을 ENABLE 로 되돌릴 시간 */
        }
        if (derr != ESP_OK) {
            /* del 이 끝내 실패: GDMA 가 아직 dma_rx 를 참조 중일 수 있어 free 하면 use-after-free.
               버퍼·세마포어를 의도적으로 누수시켜(컨트롤러는 그대로 점유) 크래시 대신 leak 을
               택한다. 보통 STM32 송신이 안 멈춰 회선 idle 이 안 온 경우이며, 호출측이 먼저 상대
               송신을 중단시켜야 한다. */
            mp_printf(&mp_plat_print, "[uhci] deinit WARN: del_controller=%d (RX still armed); leaking buffers\n", (int)derr);
            s->ctrl = NULL;            /* 핸들은 버린다(슬롯은 점유된 채로 남음) */
            s->irq_cb = MP_OBJ_NULL;
            return mp_const_none;
        }
        s->ctrl = NULL;
    }

    /* (3) del 이 GDMA 를 떼어낸 뒤에만 DMA 버퍼 free. 마지막으로 rearm 세마포어 해제(기존 누수). */
    if (s->dma_rx) { heap_caps_free(s->dma_rx); s->dma_rx = NULL; }
    if (s->tx_buf) { heap_caps_free(s->tx_buf); s->tx_buf = NULL; }
    if (s->rearm)  { vSemaphoreDelete(s->rearm); s->rearm = NULL; }
    s->irq_cb = MP_OBJ_NULL;
    mp_printf(&mp_plat_print, "[uhci] deinit rx_evt=%u rx_bytes=%u tx=%u\n",
              (unsigned)s->rx_evt, (unsigned)s->rx_bytes, (unsigned)s->tx_cnt);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(uhci_uart_deinit_obj, uhci_uart_deinit);

static const mp_rom_map_elem_t uhci_uart_locals_dict_table[] = {
    { MP_ROM_QSTR(MP_QSTR_read),    MP_ROM_PTR(&uhci_uart_read_obj) },
    { MP_ROM_QSTR(MP_QSTR_any),     MP_ROM_PTR(&uhci_uart_any_obj) },
    { MP_ROM_QSTR(MP_QSTR_write),   MP_ROM_PTR(&uhci_uart_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_stats),   MP_ROM_PTR(&uhci_uart_stats_obj) },
    { MP_ROM_QSTR(MP_QSTR_irq),     MP_ROM_PTR(&uhci_uart_irq_obj) },
    { MP_ROM_QSTR(MP_QSTR_deinit),  MP_ROM_PTR(&uhci_uart_deinit_obj) },
    { MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&uhci_uart_deinit_obj) },
};
static MP_DEFINE_CONST_DICT(uhci_uart_locals_dict, uhci_uart_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
    uhci_uart_type,
    MP_QSTR_Uart,
    MP_TYPE_FLAG_NONE,
    make_new, uhci_uart_make_new,
    locals_dict, &uhci_uart_locals_dict
);

static const mp_rom_map_elem_t uhci_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_uhci) },
    { MP_ROM_QSTR(MP_QSTR_Uart),     MP_ROM_PTR(&uhci_uart_type) },
};
static MP_DEFINE_CONST_DICT(uhci_module_globals, uhci_module_globals_table);

const mp_obj_module_t uhci_user_cmodule = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&uhci_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR_uhci, uhci_user_cmodule);
