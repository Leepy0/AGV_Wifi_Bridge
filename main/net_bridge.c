#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_idf_version.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "ping/ping_sock.h"
#include "app_config.h"
#include "dsp_app_proto.h"
#include "timesync.h"
#include "proto.h"
#include "uart_bridge.h"
#include "net_bridge.h"
#include "ota.h"
#include "setup.h"
#include "cmd.h"
#include "dsp_ota.h"
#include "agv_pass.h"
#include "bridge_util.h"

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#define BR_WIFI_BW20 WIFI_BW20
#else
#define BR_WIFI_BW20 WIFI_BW_HT20
#endif

static const char *TAG = "net";

#define BIT_UP          BIT0
#define RX_TASK_PRIO    11
#define HB_TASK_PRIO    3
#define DSCP_EF_TOS     0xB8    // DSCP 46(EF) — 유선 구간 QoS 마킹 (AP/스위치 설정에 따라 효과)
#define RECONN_FAST_TRIES 5     // 연속 실패 이 횟수까지는 즉시 재접속, 이후 RECONN_SLOW_MS 간격
#define RECONN_SLOW_MS  1000
#define CMD_LINE_MAX    200

static EventGroupHandle_t s_evt;
static esp_netif_t *s_netif;
static int s_sock = -1;
static net_stat_t s_st;
// 타입별 순번 — 각 타입은 한 태스크에서만 송신하므로 잠금 불필요 (CFG_RESULT 는 요청 seq 반송)
static uint16_t s_seq_main, s_seq_rfid, s_seq_status, s_seq_ota, s_seq_dsp, s_seq_info, s_seq_time;
static esp_timer_handle_t s_reconn_timer;
static uint32_t s_fail_streak;          // 연속 접속 실패 횟수 (재접속 간격 조절용)
static bool s_disconnect_logged;        // 연결 복구 전까지 disconnect 경고는 1회만 출력
static volatile bool s_hold;            // STA 재접속 보류 (설정 AP 사용 중)

bool net_is_up(void)
{
    return s_evt != NULL && (xEventGroupGetBits(s_evt) & BIT_UP);
}

static bool send_pkt(uint32_t ip, uint16_t port, uint8_t type, uint16_t seq,
                     const uint8_t *payload, size_t len)
{
    uint8_t buf[BR_HDR_LEN + BR_PAYLOAD_MAX];

    // 오프라인이면 버퍼링하지 않고 폐기 — 지난 교통제어 패킷이 늦게 도착하는 것보다 메인보드 재전송이 안전
    if (!net_is_up()) {
        s_st.tx_offline++;
        return false;
    }
    size_t n = br_build(buf, sizeof(buf), type, g_cfg.agv_id, seq, payload, len);
    if (n == 0) {
        s_st.tx_err++;
        return false;
    }
    struct sockaddr_in to = {
        .sin_family      = AF_INET,
        .sin_port        = htons(port),
        .sin_addr.s_addr = ip,
    };
    if (sendto(s_sock, buf, n, 0, (struct sockaddr *)&to, sizeof(to)) < 0) {
        s_st.tx_err++;
        return false;
    }
    s_st.tx_pkts++;
    return true;
}

bool net_send_main(const uint8_t *data, size_t len)
{
    // 오프라인이어도 순번은 증가 → 서버에서 seq 누락으로 손실 구간 확인 가능
    return send_pkt(g_cfg.server_ip, g_cfg.server_port, BR_T_MAIN_UP, s_seq_main++, data, len);
}

bool net_send_rfid(const uint8_t *data, size_t len)
{
    if (g_cfg.rfid_dst_ip == 0) {
        return false;
    }
    return send_pkt(g_cfg.rfid_dst_ip, g_cfg.rfid_dst_port, BR_T_RFID, s_seq_rfid++, data, len);
}

bool net_send_ota_result(const uint8_t *data, size_t len)
{
    return send_pkt(g_cfg.server_ip, g_cfg.server_port, BR_T_OTA_RESULT, s_seq_ota++, data, len);
}

bool net_send_time_req(const uint8_t *data, size_t len)
{
    return send_pkt(g_cfg.server_ip, g_cfg.server_port, BR_T_TIME_REQ, s_seq_time++, data, len);
}

bool net_send_dsp_result(const uint8_t *data, size_t len)
{
    return send_pkt(g_cfg.server_ip, g_cfg.server_port, BR_T_DSP_OTA_RESULT, s_seq_dsp++, data, len);
}

// 장치 정보 (관리 서버 목록용): 설정·버전·메인보드 버전·스테이징 상태.
// ip 는 브리지의 실제 Wi-Fi 주소이며, 게이트웨이는 ACS agvOpCtrl 과 이 주소를 비교해 연결 여부를 판정한다.
// 이 필드는 JSON INFO payload 안에만 추가되며 바이너리 패킷 헤더/기존 OTA 프로토콜은 변경하지 않는다.
static void send_info(const struct sockaddr_in *to)
{
    static char js[BR_PAYLOAD_MAX];     // net_rx 태스크 전용
    esp_netif_ip_info_t ip = {0};
    uint8_t mac[6] = {0};
    esp_netif_get_ip_info(s_netif, &ip);
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    int n = snprintf(js, sizeof(js),
                     "{\"agv\":%u,\"mac\":\"" MACSTR "\",\"ip\":\"" IPSTR "\",\"fw\":\"%s\",\"part\":\"%s\",\"ota\":\"%s\","
                     "\"cfg\":\"%s\",\"setup\":%d,\"up\":%lld,",
                     g_cfg.agv_id, MAC2STR(mac), IP2STR(&ip.ip), esp_app_get_description()->version,
                     ota_running_partition(), ota_state_str(), cfg_state_str(), setup_active(),
                     (long long)(esp_timer_get_time() / 1000000));
    if (n > 0 && (size_t)n < sizeof(js)) {
        n += dsp_ota_status_json(js + n, sizeof(js) - n);
        n += snprintf(js + n, sizeof(js) - n, "}");
    }
    if (n > 0 && (size_t)n < sizeof(js)) {
        send_pkt(to->sin_addr.s_addr, ntohs(to->sin_port), BR_T_INFO, s_seq_info++, (const uint8_t *)js, (size_t)n);
    }
}

static void reconn_timer_cb(void *arg)
{
    if (!s_hold) {
        esp_wifi_connect();
    }
}

void net_sta_hold(bool hold)
{
    if (hold == s_hold) {
        return;
    }
    s_hold = hold;
    if (hold) {
        if (s_reconn_timer) {
            esp_timer_stop(s_reconn_timer);
        }
        if (!net_is_up()) {
            esp_wifi_disconnect();      // 진행 중인 접속 시도(스캔) 중단
        }
        ESP_LOGI(TAG, "reconnect on hold (setup AP in use)");
    } else if (!net_is_up()) {
        s_fail_streak = 0;
        esp_wifi_connect();
    }
}

// 고정 IP: DHCP 를 연결 전에 한 번 멈춰 두면 연결 시 esp_netif 가 이 값으로 GOT_IP 를 발생시킴
static esp_err_t set_static_ip(void)
{
    esp_err_t err = esp_netif_dhcpc_stop(s_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return err;
    }
    esp_netif_ip_info_t ip = {0};
    ip.ip.addr      = g_cfg.static_ip;
    ip.netmask.addr = g_cfg.netmask;
    ip.gw.addr      = g_cfg.gateway;
    return esp_netif_set_ip_info(s_netif, &ip);
}

// 수동 DNS 가 설정된 경우에만 덮어씀. 0은 DHCP/자동 DNS를 그대로 사용한다.
static void apply_dns_config(void)
{
    const struct {
        esp_netif_dns_type_t type;
        uint32_t ip;
        const char *name;
    } entries[] = {
        { ESP_NETIF_DNS_MAIN,   g_cfg.dns_primary,   "primary" },
        { ESP_NETIF_DNS_BACKUP, g_cfg.dns_secondary, "secondary" },
    };

    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        if (entries[i].ip == 0) {
            continue;
        }
        esp_netif_dns_info_t dns = {0};
        dns.ip.type = IPADDR_TYPE_V4;
        dns.ip.u_addr.ip4.addr = entries[i].ip;
        esp_err_t err = esp_netif_set_dns_info(s_netif, entries[i].type, &dns);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "set %s DNS failed: %s", entries[i].name, esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "%s DNS set to " IPSTR, entries[i].name, IP2STR(&dns.ip.u_addr.ip4));
        }
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *e = data;
        ESP_LOGI(TAG, "associated ch=%d bssid=" MACSTR, e->channel, MAC2STR(e->bssid));
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = data;
        xEventGroupClearBits(s_evt, BIT_UP);
        s_st.disconnects++;
        s_st.last_reason = e->reason;
        if (!s_disconnect_logged) {
            ESP_LOGW(TAG, "disconnected reason=%d rssi=%d (further disconnect logs suppressed until Wi-Fi reconnects)",
                     e->reason, e->rssi);
            s_disconnect_logged = true;
        }
        // 로밍(BTM/FT) 중에는 드라이버가 직접 재접속하므로 개입하지 않음. 설정 AP 사용 중에는 보류
        if (e->reason != WIFI_REASON_ROAMING && !s_hold) {
            // 처음 몇 번은 즉시 재접속(이동 중 AP 이탈 대응), 계속 실패하면(AP 꺼짐·비밀번호 오류) 간격을 둠
            if (++s_fail_streak <= RECONN_FAST_TRIES) {
                esp_wifi_connect();
            } else if (s_reconn_timer) {
                esp_timer_start_once(s_reconn_timer, RECONN_SLOW_MS * 1000);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        apply_dns_config();            // DHCP가 DNS를 설정한 뒤 수동 지정값을 우선 적용
        s_fail_streak = 0;
        s_disconnect_logged = false;   // 연결 복구 후 다음 장애는 다시 1회 기록
        timesync_on_wifi_up();         // 서버에 시각을 묻는다 (재연결 때도 — 그동안 시계가 흘렀을 수 있다)
        xEventGroupSetBits(s_evt, BIT_UP);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        ESP_LOGW(TAG, "lost ip");
        xEventGroupClearBits(s_evt, BIT_UP);
    }
}

static esp_err_t wifi_init(void)
{
    s_netif = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(s_netif, ESP_FAIL, TAG, "sta netif");
    if (g_cfg.static_ip != 0) {
        ESP_RETURN_ON_ERROR(set_static_ip(), TAG, "static ip");
    }
    if (g_cfg.static_ip != 0) {
        apply_dns_config();            // 고정 IP에서는 Wi-Fi 시작 전에 적용
    }

    const esp_timer_create_args_t ta = { .callback = reconn_timer_cb, .name = "reconn" };
    ESP_RETURN_ON_ERROR(esp_timer_create(&ta, &s_reconn_timer), TAG, "reconn timer");

    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&ic), TAG, "wifi init");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "wifi evt");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL), TAG, "ip evt");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_event, NULL), TAG, "ip evt");

    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, g_cfg.ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, g_cfg.pass, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = g_cfg.pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;       // 전 채널 스캔 후
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;   // 가장 강한 AP 에 접속
    wc.sta.rm_enabled  = 1;                           // 802.11k
    wc.sta.btm_enabled = 1;                           // 802.11v (AP 주도 로밍)
    wc.sta.ft_enabled  = 1;                           // 802.11r (빠른 재인증)

    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "storage");  // 설정은 앱 NVS 로만 관리
    setup_prepare_wifi();   // 설정 모드 이름 결정, SoftAP 사용 시 AP 설정 등록 (평소에는 STA 전용)
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wc), TAG, "config");
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_country_code("KR", true));   // 채널 1~13
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");

    // 절전 해제 — 기본값(MIN_MODEM)은 하향 패킷이 DTIM 주기만큼(수백 ms) 지연됨
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "ps");
    // 혼잡한 2.4GHz 에서 20MHz 폭이 더 안정적
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_bandwidth(WIFI_IF_STA, BR_WIFI_BW20));
    // AP 비콘이 3초간 없으면 끊김 처리 (기본 6초) — 이동 중 AP 이탈을 빨리 감지해 재접속
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_inactive_time(WIFI_IF_STA, 3));

    ESP_LOGI(TAG, "connecting to \"%s\" ...", g_cfg.ssid);
    return esp_wifi_connect();
}

static esp_err_t sock_init(void)
{
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    ESP_RETURN_ON_FALSE(s_sock >= 0, ESP_FAIL, TAG, "socket");

    int on = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));   // RFID 브로드캐스트용
    int tos = DSCP_EF_TOS;
    setsockopt(s_sock, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));

    struct sockaddr_in a = {
        .sin_family      = AF_INET,
        .sin_port        = htons(g_cfg.local_port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(s_sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
        ESP_LOGE(TAG, "bind %u failed errno=%d", g_cfg.local_port, errno);
        close(s_sock);
        s_sock = -1;
        return ESP_FAIL;
    }
    return ESP_OK;
}

// 서버 원격 설정 — 콘솔과 같은 명령 (cmd.c). save 는 확인 대기로 저장:
// 재부팅 후 서버 통신이 없으면 이전 설정으로 자동 복구 (잘못된 SSID/IP 로 연결이 끊기는 것 방지)
static void handle_cfg_cmd(const struct sockaddr_in *src, uint16_t seq, const uint8_t *pl, size_t len)
{
    static char line[CMD_LINE_MAX];     // net_rx 태스크 전용
    static char out[BR_PAYLOAD_MAX];
    size_t n = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
    cmd_act_t act;

    memcpy(line, pl, n);
    line[n] = '\0';
    // 응답 끝 표시 ">" 줄 (BR-8) — 앱은 이것을 보고 응답이 끝났음을 안다. 자리 2바이트를 남기고 실행
    size_t m = cmd_exec(line, CMD_SRC_SERVER, out, sizeof(out) - 2, &act);
    memcpy(out + m, CMD_END_LINE, sizeof(CMD_END_LINE) - 1);
    m += sizeof(CMD_END_LINE) - 1;
    send_pkt(src->sin_addr.s_addr, ntohs(src->sin_port), BR_T_CFG_RESULT, seq, (const uint8_t *)out, m);
    if (act == CMD_ACT_REBOOT) {
        // 결과 패킷 송신 여유를 두고 설정 관리 태스크가 재부팅 (net_rx 를 막지 않음).
        // cmd_exec 확인 뒤에 메인보드 굽기가 시작됐으면 끝날 때까지 미룸
        setup_reboot(false);
    }
}

// 서버 → ESP 수신 처리
static void net_rx_task(void *arg)
{
    static uint8_t buf[BR_HDR_LEN + BR_PAYLOAD_MAX + 1];   // +1: 초과 길이 패킷 판별용
    static bool down_tail_stx;          // 직전 MAIN_DOWN 페이로드 끝이 STX (패킷 사이로 나뉜 STX | J 차단)
    static bu_tune_t down_tune;         // M 튜닝(TA · TK) 차단용 스트림 상태 (BR-15)
    struct sockaddr_in src;
    br_hdr_t h;
    const uint8_t *pl;

    for (;;) {
        socklen_t sl = sizeof(src);
        int n = recvfrom(s_sock, buf, sizeof(buf), 0, (struct sockaddr *)&src, &sl);
        if (n < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (!br_parse(buf, (size_t)n, &h, &pl)) {
            s_st.rx_bad++;
            continue;
        }
        if (src.sin_addr.s_addr != g_cfg.server_ip) {   // 설정된 서버 외 송신원 차단
            s_st.rx_foreign++;
            continue;
        }
        s_st.rx_pkts++;
        ota_confirm();      // 서버 하향 수신 = Wi-Fi·설정 정상 → 새 펌웨어 확정 (미확정 상태일 때만 동작)
        cfg_confirm();      // 원격 변경 설정도 같은 기준으로 확정

        switch (h.type) {
        case BR_T_MAIN_DOWN:
            if (h.agv_id != g_cfg.agv_id) {
                s_st.rx_foreign++;
                break;
            }
            bool blk_j = bu_agv_down_block(&down_tail_stx, pl, h.len);    // 서버발 J 차단 (BR-12, FT-22) — 조종은 현장 연결만
            bool blk_t = bu_agv_tune_block(&down_tune, pl, h.len);       // 서버발 M TA · TK 차단 (BR-15, FT-52). 두 상태 모두 항상 갱신
            if (blk_j) {
                agv_pass_count_server_j();
            }
            if (blk_j || blk_t) {
                break;
            }
            uart_bridge_send_main(pl, h.len);   // 실패 시 uart tx_drop 카운트
            if (g_monitor) {
                ESP_LOG_BUFFER_HEXDUMP("MAIN<", pl, h.len, ESP_LOG_INFO);
            }
            break;
        case BR_T_PING:
            // seq·payload 그대로 반송 → 서버에서 왕복 지연 계산
            send_pkt(src.sin_addr.s_addr, ntohs(src.sin_port), BR_T_PONG, h.seq, pl, h.len);
            break;
        case BR_T_OTA_START: {
            if (h.agv_id != g_cfg.agv_id) {
                s_st.rx_foreign++;
                break;
            }
            char url[257];
            if (h.len >= sizeof(url)) {
                url[0] = '\0';                 // 잘라 쓰지 않음 → ota_start 가 bad_url 로 거부·보고
            } else {
                memcpy(url, pl, h.len);
                url[h.len] = '\0';
            }
            ota_start(url);                     // 거부·실패 사유는 ota_start 가 직접 보고 (OTA_RESULT)
            break;
        }
        case BR_T_CFG_CMD:
            if (h.agv_id != g_cfg.agv_id) {
                s_st.rx_foreign++;
                break;
            }
            handle_cfg_cmd(&src, h.seq, pl, h.len);
            break;
        case BR_T_TIME:
            if (h.agv_id != g_cfg.agv_id) {
                s_st.rx_foreign++;
                break;
            }
            timesync_on_packet(pl, h.len);
            break;
        case BR_T_INFO_REQ:
            send_info(&src);
            break;
        case BR_T_DSP_OTA_START:
            if (h.agv_id != g_cfg.agv_id) {
                s_st.rx_foreign++;
                break;
            }
            dsp_ota_start((const char *)pl, h.len);
            break;
        case BR_T_DSP_OTA_APPLY:
            if (h.agv_id != g_cfg.agv_id) {
                s_st.rx_foreign++;
                break;
            }
            dsp_ota_apply((const char *)pl, h.len);
            break;
        default:
            s_st.rx_bad++;
            break;
        }
    }
}

// 주기 상태 보고 (서버에서 RSSI/로밍/오류 추이 기록용)
static void hb_task(void *arg)
{
    static char js[BR_PAYLOAD_MAX];     // hb 태스크 전용 (0.9.0: 패키지 필드 추가 — 최대 ~590 B, 스택 절약)
    const char *fw   = esp_app_get_description()->version;
    const char *part = ota_running_partition();
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);    // INFO 와 같은 STA MAC — 서버가 같은 호기 번호 충돌을 판정

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(g_cfg.hb_ms));
        if (!net_is_up()) {
            continue;
        }
        timesync_tick();        // 서버에 시각을 물을 때가 되면 TIME_REQ
        wifi_ap_record_t ap = {0};
        esp_wifi_sta_get_ap_info(&ap);
        const uart_stat_t *m = uart_bridge_stat(PORT_MAIN);
        const uart_stat_t *r = uart_bridge_stat(PORT_RFID);
        unsigned long u_err = m->overflow + m->rx_err + m->overlong + m->no_etx + m->tx_drop
                            + r->overflow + r->rx_err + r->overlong;

        int n = snprintf(js, sizeof(js),
                         "{\"fw\":\"%s\",\"mac\":\"" MACSTR "\",\"part\":\"%s\",\"ota\":\"%s\",\"up\":%lld,\"rssi\":%d,\"ch\":%u,\"bssid\":\"" MACSTR "\","
                         "\"disc\":%lu,\"reason\":%u,\"m_rx\":%lu,\"m_tx\":%lu,\"r_rx\":%lu,"
                         "\"u_err\":%lu,\"n_off\":%lu,\"n_err\":%lu,\"heap\":%lu,\"cfg\":\"%s\",\"setup\":%d,",
                         fw, MAC2STR(mac), part, ota_state_str(), (long long)(esp_timer_get_time() / 1000000), ap.rssi, ap.primary, MAC2STR(ap.bssid),
                         (unsigned long)s_st.disconnects, s_st.last_reason,
                         (unsigned long)m->rx_frames, (unsigned long)m->tx_frames, (unsigned long)r->rx_frames,
                         u_err, (unsigned long)s_st.tx_offline, (unsigned long)s_st.tx_err,
                         (unsigned long)esp_get_free_heap_size(), cfg_state_str(), setup_active());
        if (n > 0 && (size_t)n < sizeof(js)) {
            n += timesync_hb_fields(js + n, sizeof(js) - n);       // tsync(-1 = 미동기)·ts(맞춘 뒤)
            n += dsp_ota_status_json(js + n, sizeof(js) - n);
            n += snprintf(js + n, sizeof(js) - n, "}");
        }
        if (n > 0 && (size_t)n < sizeof(js)) {
            send_pkt(g_cfg.server_ip, g_cfg.server_port, BR_T_STATUS, s_seq_status++, (const uint8_t *)js, (size_t)n);
        }
    }
}

esp_err_t net_bridge_start(void)
{
    s_evt = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_evt, ESP_ERR_NO_MEM, TAG, "event group");
    // lwIP(tcpip 태스크)가 먼저 떠야 socket() 사용 가능
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");
    ESP_RETURN_ON_ERROR(sock_init(), TAG, "socket");
    ESP_RETURN_ON_ERROR(wifi_init(), TAG, "wifi");

    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(net_rx_task, "net_rx", 5120, NULL, RX_TASK_PRIO, NULL, 1) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "net_rx task");
    if (g_cfg.hb_ms > 0) {
        ESP_RETURN_ON_FALSE(xTaskCreate(hb_task, "hb", 4096, NULL, HB_TASK_PRIO, NULL) == pdPASS,
                            ESP_ERR_NO_MEM, TAG, "hb task");
    }
    return ESP_OK;
}

size_t net_format_status(char *buf, size_t cap)
{
    esp_netif_ip_info_t ip = {0};
    wifi_ap_record_t ap = {0};
    uint8_t mac[6] = {0};
    bool up = net_is_up();

    if (cap == 0) {
        return 0;
    }
    esp_read_mac(mac, ESP_MAC_WIFI_STA);    // 이 브리지의 STA MAC (INFO·heartbeat 의 mac 과 같음)
    if (s_netif) {
        esp_netif_get_ip_info(s_netif, &ip);
    }
    if (up) {
        esp_wifi_sta_get_ap_info(&ap);
    }
    int n = snprintf(buf, cap,
                     "wifi: %s mac=" MACSTR " ip=" IPSTR " rssi=%d ch=%u bssid=" MACSTR "\n"
                     "net : tx=%lu tx_err=%lu tx_offline=%lu rx=%lu rx_bad=%lu rx_foreign=%lu disc=%lu last_reason=%u\n",
                     up ? "UP" : "DOWN", MAC2STR(mac), IP2STR(&ip.ip), ap.rssi, ap.primary, MAC2STR(ap.bssid),
                     (unsigned long)s_st.tx_pkts, (unsigned long)s_st.tx_err, (unsigned long)s_st.tx_offline,
                     (unsigned long)s_st.rx_pkts, (unsigned long)s_st.rx_bad, (unsigned long)s_st.rx_foreign,
                     (unsigned long)s_st.disconnects, s_st.last_reason);
    return n < 0 ? 0 : ((size_t)n < cap ? (size_t)n : cap - 1);
}

// stat json — BR-1 형식 (앱·게이트웨이가 파싱). 넘치면 잘린 JSON 대신 {"err":"overflow"} 를 보냄 (호출 태스크 스택 사용)
size_t net_format_status_json(char *buf, size_t cap)
{
    esp_netif_ip_info_t ip = {0};
    wifi_ap_record_t ap = {0};
    uint8_t mac[6] = {0};
    bool up = net_is_up();
    const uart_stat_t *m = uart_bridge_stat(PORT_MAIN);
    const uart_stat_t *r = uart_bridge_stat(PORT_RFID);
    size_t n = 0;
    size_t d;
    bool ok = cap > 0;

    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (s_netif) {
        esp_netif_get_ip_info(s_netif, &ip);
    }
    if (up) {
        esp_wifi_sta_get_ap_info(&ap);
    }
#define JS(...) do { if (ok) { int k_ = snprintf(buf + n, cap - n, __VA_ARGS__); ok = k_ >= 0 && (size_t)k_ < cap - n; if (ok) n += (size_t)k_; } } while (0)
    JS("{\"fw\":\"%s\",\"part\":\"%s\",\"ota\":\"%s\",\"cfg\":\"%s\",\"up\":%lld,"
       "\"wifi\":{\"up\":%s,\"mac\":\"" MACSTR "\",\"ip\":\"" IPSTR "\",\"rssi\":%d,\"ch\":%u,\"bssid\":\"" MACSTR "\","
       "\"disc\":%lu,\"reason\":%u},"
       "\"net\":{\"tx\":%lu,\"tx_err\":%lu,\"tx_offline\":%lu,\"rx\":%lu,\"rx_bad\":%lu,\"rx_foreign\":%lu},"
       "\"setup\":{\"on\":%s,\"name\":\"%s\"},\"agv\":",
       esp_app_get_description()->version, ota_running_partition(), ota_state_str(), cfg_state_str(),
       (long long)(esp_timer_get_time() / 1000000),
       up ? "true" : "false", MAC2STR(mac), IP2STR(&ip.ip), ap.rssi, ap.primary, MAC2STR(ap.bssid),
       (unsigned long)s_st.disconnects, s_st.last_reason,
       (unsigned long)s_st.tx_pkts, (unsigned long)s_st.tx_err, (unsigned long)s_st.tx_offline,
       (unsigned long)s_st.rx_pkts, (unsigned long)s_st.rx_bad, (unsigned long)s_st.rx_foreign,
       setup_active() ? "true" : "false", setup_name());
    d = ok ? agv_pass_json(buf + n, cap - n) : 0;
    ok = ok && d > 0;
    n += d;
    JS(",\"dsp\":");
    d = ok ? dsp_ota_format_json(buf + n, cap - n) : 0;
    ok = ok && d > 0;
    n += d;
    JS(",\"time\":");
    d = ok ? timesync_json(buf + n, cap - n) : 0;
    ok = ok && d > 0;
    n += d;
    JS(",\"uart\":{\"main\":{\"rx_frm\":%lu,\"tx_frm\":%lu,\"err\":%lu,\"tx_drop\":%lu},"
       "\"rfid\":{\"rx_frm\":%lu,\"err\":%lu}},\"heap\":%lu}",
       (unsigned long)m->rx_frames, (unsigned long)m->tx_frames,
       (unsigned long)(m->overflow + m->rx_err + m->overlong + m->no_etx), (unsigned long)m->tx_drop,
       (unsigned long)r->rx_frames, (unsigned long)(r->overflow + r->rx_err + r->overlong),
       (unsigned long)esp_get_free_heap_size());
#undef JS
    if (!ok) {
        n = cap > 0 ? (size_t)snprintf(buf, cap, "{\"err\":\"overflow\"}") : 0;
        return n < cap ? n : (cap ? cap - 1 : 0);
    }
    return n;
}

// ───── 진단 명령 (scan / nettest) — 한 번에 하나만, 호출 태스크를 잠시 막는다 ─────
static bool s_diag_busy;

static bool diag_enter(void)
{
    return !__atomic_exchange_n(&s_diag_busy, true, __ATOMIC_ACQ_REL);
}

static void diag_leave(void)
{
    __atomic_store_n(&s_diag_busy, false, __ATOMIC_RELEASE);
}

static size_t put(char *buf, size_t cap, int n)
{
    return n < 0 ? 0 : ((size_t)n < cap ? (size_t)n : (cap ? cap - 1 : 0));
}

static const char *auth_str(wifi_auth_mode_t a)
{
    switch (a) {
    case WIFI_AUTH_OPEN:            return "open";
    case WIFI_AUTH_WEP:             return "wep";
    case WIFI_AUTH_WPA_PSK:         return "wpa";
    case WIFI_AUTH_WPA2_PSK:
    case WIFI_AUTH_WPA_WPA2_PSK:    return "wpa2";
    case WIFI_AUTH_WPA3_PSK:        return "wpa3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "wpa2_wpa3";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "ent";
    default:                        return "other";
    }
}

#define SCAN_MAX_REC  20            // 드라이버가 돌려줄 최대 개수
#define SCAN_MAX_OUT  15            // 응답에 싣는 최대 개수 (RSSI 내림차순)
static wifi_ap_record_t s_scan_rec[SCAN_MAX_REC];   // s_diag_busy 로 보호

// scan — 2.4GHz 전 채널 스캔(2~3초, 블로킹) 뒤 [{"ssid","rssi","ch","auth"},..] 한 줄 JSON.
// 응답이 payload 한도를 넘으면 뒤(약한 AP)부터 줄인다. STA 연결 중 스캔은 중계 지연을 잠깐 늘리므로 정지 상태에서만 쓴다
size_t net_scan_json(char *buf, size_t cap)
{
    size_t pos = 0;

    if (cap < 4) {
        return 0;
    }
    if (!diag_enter()) {
        return put(buf, cap, snprintf(buf, cap, "{\"err\":\"busy\"}"));
    }
    esp_err_t err = esp_wifi_scan_start(NULL, true);
    uint16_t n = SCAN_MAX_REC;
    if (err == ESP_OK) {
        err = esp_wifi_scan_get_ap_records(&n, s_scan_rec);     // 결과 목록 해제 겸용. ESP-IDF 가 RSSI 내림차순으로 정렬해 줌
    }
    if (err != ESP_OK) {
        diag_leave();
        return put(buf, cap, snprintf(buf, cap, "{\"err\":\"scan failed: %s\"}", esp_err_to_name(err)));
    }
    buf[pos++] = '[';
    int emitted = 0;
    for (uint16_t i = 0; i < n && emitted < SCAN_MAX_OUT; i++) {
        char ssid[200];
        if (s_scan_rec[i].ssid[0] == '\0') {
            continue;               // 숨김 AP
        }
        dap_json_escape(ssid, sizeof(ssid), (const char *)s_scan_rec[i].ssid);
        int k = snprintf(buf + pos, cap - pos, "%s{\"ssid\":\"%s\",\"rssi\":%d,\"ch\":%u,\"auth\":\"%s\"}",
                         emitted ? "," : "", ssid, s_scan_rec[i].rssi, s_scan_rec[i].primary, auth_str(s_scan_rec[i].authmode));
        if (k < 0 || pos + (size_t)k + 2 > cap) {
            break;                  // 다음 항목 + ']' 가 안 들어가면 여기까지
        }
        pos += (size_t)k;
        emitted++;
    }
    buf[pos++] = ']';
    buf[pos] = '\0';
    diag_leave();
    return pos;
}

typedef struct {
    SemaphoreHandle_t done;
    uint32_t ok, ms;
} ping_ctx_t;
static ping_ctx_t s_ping;           // s_diag_busy 로 보호

static void ping_ok(esp_ping_handle_t h, void *arg)
{
    uint32_t t = 0;
    esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &t, sizeof(t));
    s_ping.ok++;
    s_ping.ms += t;
}

static void ping_timeout(esp_ping_handle_t h, void *arg) {}

static void ping_end(esp_ping_handle_t h, void *arg)
{
    xSemaphoreGive(s_ping.done);
}

#define PING_COUNT 3

// nettest [host] — 서버(또는 host)로 ICMP ping 3회. host 가 이름이면 DNS 조회 결과도.
// ping 이 막힌 망도 있으므로 0/3 이 곧 서버 불통은 아님
size_t net_test(const char *host, char *buf, size_t cap)
{
    char a[16];
    size_t n = 0;
    uint32_t ip = g_cfg.server_ip;

    if (!net_is_up()) {
        return put(buf, cap, snprintf(buf, cap, "wifi: DOWN - nettest needs a Wi-Fi connection\n"));
    }
    if (!diag_enter()) {
        return put(buf, cap, snprintf(buf, cap, "busy: another scan/nettest is running\n"));
    }
    if (host != NULL && *host != '\0') {
        struct in_addr ia;
        if (inet_aton(host, &ia)) {
            ip = ia.s_addr;
        } else {
            struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res = NULL;
            ip = 0;
            if (getaddrinfo(host, NULL, &hints, &res) == 0 && res != NULL) {
                ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
                freeaddrinfo(res);
            }
            struct in_addr found = { .s_addr = ip };
            n += put(buf + n, cap - n, ip ? snprintf(buf + n, cap - n, "dns: %s -> %s\n", host, inet_ntoa_r(found, a, sizeof(a)))
                                          : snprintf(buf + n, cap - n, "dns: fail\n"));
            if (ip == 0) {
                diag_leave();
                return n;
            }
        }
    }
    struct in_addr tgt = { .s_addr = ip };
    inet_ntoa_r(tgt, a, sizeof(a));

    if (s_ping.done == NULL) {
        s_ping.done = xSemaphoreCreateBinary();
    }
    s_ping.ok = s_ping.ms = 0;
    xSemaphoreTake(s_ping.done, 0);         // 이전 세션이 남긴 신호 제거

    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = PING_COUNT;
    cfg.interval_ms = 500;
    cfg.timeout_ms = 1000;
    ip_addr_set_ip4_u32(&cfg.target_addr, ip);
    esp_ping_callbacks_t cbs = { .on_ping_success = ping_ok, .on_ping_timeout = ping_timeout, .on_ping_end = ping_end };
    esp_ping_handle_t h = NULL;
    esp_err_t err = esp_ping_new_session(&cfg, &cbs, &h);
    if (err == ESP_OK) {
        err = esp_ping_start(h);
    }
    if (err != ESP_OK) {
        if (h) {
            esp_ping_delete_session(h);
        }
        diag_leave();
        return n + put(buf + n, cap - n, snprintf(buf + n, cap - n, "ping failed: %s\n", esp_err_to_name(err)));
    }
    // 3회 × (간격 0.5 + 시한 1) 에 여유. 끝나기 전에 시한이 지나면 세션을 멈춘다
    xSemaphoreTake(s_ping.done, pdMS_TO_TICKS(PING_COUNT * 1500 + 1500));
    esp_ping_stop(h);
    esp_ping_delete_session(h);
    if (s_ping.ok) {
        n += put(buf + n, cap - n, snprintf(buf + n, cap - n, "ping %s: %lu/%d ok, avg %lu ms\n", a,
                                            (unsigned long)s_ping.ok, PING_COUNT, (unsigned long)(s_ping.ms / s_ping.ok)));
    } else {
        n += put(buf + n, cap - n, snprintf(buf + n, cap - n, "ping %s: 0/%d ok\n"
                                            "note: no reply does not prove the server is down (ICMP may be filtered)\n", a, PING_COUNT));
    }
    diag_leave();
    return n;
}

void net_print_status(void)
{
    char buf[320];
    net_format_status(buf, sizeof(buf));
    fputs(buf, stdout);
}
