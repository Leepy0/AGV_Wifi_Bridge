#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "bridge_util.h"
#include "uart_bridge.h"
#include "dsp_ota.h"
#include "esp_timer.h"
#include "agv_pass.h"

#define AGV_STX        0x02
#define AGV_ETX        0x03
#define AGV_J_WAIT_MS  100
#define AGV_M_WAIT_MS  400
#define AGV_FRAME_MAX  (BU_AGV_M_MAX + 2)

static SemaphoreHandle_t s_lock;        // BLE(setup 태스크) · USB 콘솔 동시 호출 직렬화
static SemaphoreHandle_t s_reply_sem;
static portMUX_TYPE      s_mux = portMUX_INITIALIZER_UNLOCKED;
static char              s_wait_type;   // 0 = 대기 없음
static char              s_wait_msg;
static uint8_t           s_reply[AGV_FRAME_MAX];
static size_t            s_reply_len;
static volatile uint32_t s_tx, s_rx, s_to, s_jdrop, s_lat, s_lat_max;   // BR-14 통계 · BR-13 지연(us)
static int64_t           s_mark_rx;     // BLE 줄 수신 시각 (setup 태스크 전용)
static TaskHandle_t      s_mark_task;
static int64_t           s_lat_t0;      // UART 송신 기다리는 J 의 시작 시각 (0 = 없음, s_mux)
static char              s_lat_msg;

void agv_pass_init(void)
{
    s_lock      = xSemaphoreCreateMutex();
    s_reply_sem = xSemaphoreCreateBinary();
}

static size_t put(char *out, size_t cap, const char *s)
{
    int n = snprintf(out, cap, "%s", s);
    return n < 0 ? 0 : ((size_t)n < cap ? (size_t)n : cap - 1);
}

void agv_pass_mark_rx(int64_t rx_us)
{
    s_mark_task = xTaskGetCurrentTaskHandle();
    s_mark_rx   = rx_us;
}

size_t agv_pass_exec(const char *body, char *out, size_t cap)
{
    int64_t rx_us = 0;
    if (xTaskGetCurrentTaskHandle() == s_mark_task) {   // 표시한 태스크(BLE)만 — USB 콘솔 경로는 지연 집계 제외
        rx_us     = s_mark_rx;
        s_mark_rx = 0;
    }
    if (dsp_ota_busy() || dsp_ota_staging() || uart_bridge_raw_active()) {
        return put(out, cap, "E busy\n");
    }
    size_t n = strlen(body);
    int chk = bu_agv_body_check(body, n);
    if (chk != BU_AGV_OK) {
        return put(out, cap, chk == BU_AGV_E_TYPE ? "E type\n" : "E len\n");
    }
    if (s_lock == NULL || xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return put(out, cap, "E busy\n");       // 다른 연결의 agv 가 응답 대기 중
    }
    uint8_t f[AGV_FRAME_MAX];
    f[0] = AGV_STX;
    memcpy(f + 1, body, n);
    f[n + 1] = AGV_ETX;

    xSemaphoreTake(s_reply_sem, 0);             // 묵은 신호 제거
    taskENTER_CRITICAL(&s_mux);
    s_wait_type = body[0];
    s_wait_msg  = body[2];
    s_lat_t0    = body[0] == 'J' ? rx_us : 0;   // 지연 = J 만, BLE 수신 → UART 송신 (agv_pass_tx_done 에서 끝)
    s_lat_msg   = body[2];
    taskEXIT_CRITICAL(&s_mux);

    size_t r;
    bool sent = uart_bridge_send_main(f, n + 2);
    if (sent) {
        s_tx++;
    }
    if (!sent) {
        taskENTER_CRITICAL(&s_mux);
        s_lat_t0 = 0;
        taskEXIT_CRITICAL(&s_mux);
        r = put(out, cap, "E txfull\n");
    } else if (xSemaphoreTake(s_reply_sem, pdMS_TO_TICKS(body[0] == 'J' ? AGV_J_WAIT_MS : AGV_M_WAIT_MS)) == pdTRUE &&
               bu_agv_reply_match(s_reply, s_reply_len, body[0], body[2])) {
        // s_reply 는 대기 해제 뒤 observe 가 다시 쓰지 않음 (s_wait_type = 0). 짝 재확인 = 직전 호출의 늦은 신호 거름
        s_rx++;
        int k = snprintf(out, cap, "R %.*s\n", (int)(s_reply_len - 2), (const char *)s_reply + 1);
        r = k < 0 ? 0 : ((size_t)k < cap ? (size_t)k : cap - 1);
    } else {
        s_to++;
        r = put(out, cap, "E timeout\n");
    }
    taskENTER_CRITICAL(&s_mux);
    s_wait_type = 0;                            // 이후 도착하는 늦은 응답은 폐기
    taskEXIT_CRITICAL(&s_mux);
    xSemaphoreGive(s_lock);
    return r;
}

void agv_pass_count_server_j(void)
{
    s_jdrop++;
}

void agv_pass_tx_done(const uint8_t *f, size_t len)
{
    if (len < 4 || f[0] != AGV_STX || f[1] != 'J') {
        return;
    }
    int64_t now = esp_timer_get_time();
    int64_t t0 = 0;
    taskENTER_CRITICAL(&s_mux);
    if (s_lat_t0 != 0 && f[3] == (uint8_t)s_lat_msg) {     // MsgID 대조 = 큐에 남은 앞 J 와 섞이지 않게
        t0 = s_lat_t0;
        s_lat_t0 = 0;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (t0 != 0) {
        s_lat = (uint32_t)(now - t0);
        if (s_lat > s_lat_max) s_lat_max = s_lat;
    }
}

size_t agv_pass_json(char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "{\"tx\":%lu,\"rx\":%lu,\"to\":%lu,\"jd\":%lu,\"lat\":%lu,\"latmax\":%lu}",
                     (unsigned long)s_tx, (unsigned long)s_rx, (unsigned long)s_to, (unsigned long)s_jdrop,
                     (unsigned long)s_lat, (unsigned long)s_lat_max);
    return n < 0 ? 0 : ((size_t)n < cap ? (size_t)n : cap - 1);
}

bool agv_pass_observe(const uint8_t *frame, size_t len)
{
    if (len < 2 || frame[0] != AGV_STX || (frame[1] != 'J' && frame[1] != 'M')) {
        return false;
    }
    bool hit = false;
    taskENTER_CRITICAL(&s_mux);
    if (s_wait_type && len <= sizeof(s_reply) && bu_agv_reply_match(frame, len, s_wait_type, s_wait_msg)) {
        memcpy(s_reply, frame, len);
        s_reply_len = len;
        s_wait_type = 0;
        hit = true;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (hit) {
        xSemaphoreGive(s_reply_sem);
    }
    return true;                                // J · M 은 짝 여부와 무관하게 서버로 올리지 않음
}
