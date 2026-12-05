#include <string.h>
#include <stdio.h>
#include "esp_app_desc.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "app_config.h"
#include "net_bridge.h"
#include "ota.h"
#include "setup.h"
#include "dsp_ota.h"
#include "dsp_pkg.h"
#include "timesync.h"
#include "agv_pass.h"
#include "cmd.h"

static size_t clamp(int n, size_t cap)
{
    if (n < 0) {
        return 0;
    }
    return (size_t)n < cap ? (size_t)n : cap - 1;
}

// 'cfg json' — 장치 식별(fw·mac·name·part·ota) 뒤에 cfg_format_json 본문을 붙여 한 줄 JSON 으로
size_t cmd_cfg_json(char *out, size_t cap)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    int n = snprintf(out, cap, "{\"fw\":\"%s\",\"idf\":\"%s\",\"mac\":\"" MACSTR "\",\"name\":\"%s\",\"part\":\"%s\",\"ota\":\"%s\",",
                     esp_app_get_description()->version, esp_get_idf_version(), MAC2STR(mac), setup_name(),
                     ota_running_partition(), ota_state_str());
    if (n < 0 || (size_t)n >= cap) {
        return clamp(snprintf(out, cap, "{\"err\":\"overflow\"}"), cap);
    }
    size_t k = cfg_format_json(out + n, cap - n);
    if ((size_t)n + k >= cap) {
        // 잘린 JSON 은 앱이 파싱할 수 없으므로 오류 객체로 대신함
        return clamp(snprintf(out, cap, "{\"err\":\"overflow\"}"), cap);
    }
    return (size_t)n + k;
}

// scan · nettest 는 메인보드 굽기·스테이징 중에는 거부 — Wi-Fi 를 건드리거나 태스크를 오래 막으면 굽기가 끊길 수 있다
static bool diag_busy(char *out, size_t cap, const char *name, size_t *n)
{
    if (!dsp_ota_busy() && !dsp_ota_staging()) {
        return false;
    }
    *n = clamp(snprintf(out, cap, "busy: mainboard programming/staging - %s refused, retry when done\n", name), cap);
    return true;
}

// 'scan' — 보이는 AP 목록 JSON (2~3초 블로킹). AGV 정지 상태에서만 쓸 것: STA 연결 중 스캔은 중계 지연을 잠깐 늘린다
size_t cmd_scan(char *out, size_t cap)
{
    size_t n;
    return diag_busy(out, cap, "scan", &n) ? n : net_scan_json(out, cap);
}

// 'nettest [host]' — 서버(또는 host) ping 3회 · DNS 조회
size_t cmd_nettest(const char *host, char *out, size_t cap)
{
    size_t n;
    return diag_busy(out, cap, "nettest", &n) ? n : net_test(host, out, cap);
}

// 'dsp pkg json' — 한 줄 JSON + 줄바꿈. 굽기·스테이징 중에는 슬롯을 쓰는 중이라 거부
size_t cmd_pkg_json(char *out, size_t cap)
{
    if (dsp_ota_busy() || dsp_ota_staging()) {
        return clamp(snprintf(out, cap, "{\"err\":\"busy\"}\n"), cap);
    }
    size_t n = dsp_pkg_format_json(out, cap);
    if (n == 0 || n + 2 > cap) {
        return clamp(snprintf(out, cap, "{\"err\":\"overflow\"}\n"), cap);
    }
    out[n++] = '\n';
    out[n]   = '\0';
    return n;
}

// 10진수 숫자만 받는다 (빈 문자열·부호·공백·32비트 초과는 거부)
static bool parse_u32(const char *s, uint32_t *v)
{
    if (s == NULL || *s == '\0') {
        return false;
    }
    uint64_t x = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || (x = x * 10 + (uint64_t)(*s - '0')) > UINT32_MAX) {
            return false;
        }
    }
    *v = (uint32_t)x;
    return true;
}

// 'dsp pkg read <slot> <off> <len>' — 한 줄(P/E) 응답. out 은 726 B 이상 필요
size_t cmd_pkg_read(const char *slot, const char *off, const char *len, char *out, size_t cap)
{
    uint32_t s, o, l;
    if (dsp_ota_busy() || dsp_ota_staging()) {
        return clamp(snprintf(out, cap, "E busy\n"), cap);
    }
    if (!parse_u32(slot, &s) || !parse_u32(off, &o) || !parse_u32(len, &l) || s > INT32_MAX) {
        return clamp(snprintf(out, cap, "E range\n"), cap);
    }
    size_t n = dsp_pkg_read_line((int)s, o, l, out, cap);
    // 0 은 칸 부족이다. range 로 답하면 앱이 패키지가 바뀐 줄 알고 받은 부분을 지운다
    return n ? n : clamp(snprintf(out, cap, "E flash\n"), cap);
}

size_t cmd_exec(char *line, cmd_src_t src, char *out, size_t cap, cmd_act_t *act)
{
    size_t n;

    *act = CMD_ACT_NONE;
    line[strcspn(line, "\r\n")] = '\0';
    for (n = strlen(line); n > 0 && line[n - 1] == ' '; n--) {
        line[n - 1] = '\0';
    }

    char *rest = NULL;
    char *cmd  = strtok_r(line, " ", &rest);
    if (cmd == NULL || strcmp(cmd, "cfg") == 0) {
        char *arg = cmd ? strtok_r(NULL, " ", &rest) : NULL;
        if (arg && strcmp(arg, "json") == 0) {
            return cmd_cfg_json(out, cap);
        }
        return cfg_format(out, cap);
    }
    if (strcmp(cmd, "set") == 0) {
        char *key = strtok_r(NULL, " ", &rest);
        char *val = rest ? rest + strspn(rest, " ") : NULL;    // 값은 줄 끝까지 (공백 있는 SSID 허용)
        if (key == NULL || val == NULL || *val == '\0') {
            return clamp(snprintf(out, cap, "usage: set <key> <value>\n"
                                  "keys : agv ssid pass(- = none) ip(dhcp) mask gw server server_port local_port\n"
                                  "       rfid_dst(off / 255.255.255.255) rfid_port main_baud rfid_baud hb_ms(0 = off, 100-2000)\n"), cap);
        }
        if (cfg_set(key, val)) {
            return clamp(snprintf(out, cap, "ok %s - 'save' then 'reboot' to apply\n", key), cap);
        }
        return clamp(snprintf(out, cap, "invalid key or value: %s\n", key), cap);
    }
    if (strcmp(cmd, "save") == 0) {
        esp_err_t err = cfg_save(src == CMD_SRC_SERVER);
        if (err != ESP_OK) {
            return clamp(snprintf(out, cap, "save failed: %s\n", esp_err_to_name(err)), cap);
        }
        return clamp(snprintf(out, cap, src == CMD_SRC_SERVER
                              ? "saved (trial) - 'reboot' to apply. After reboot the bridge needs a server packet within 180 s "
                                "or it restores the previous config (gateway 0.3.0+ pings automatically)\n"
                              : "saved - 'reboot' to apply\n"), cap);
    }
    if (strcmp(cmd, "discard") == 0) {
        cfg_discard();
        return clamp(snprintf(out, cap, "discarded - edit copy now equals running config\n"), cap);
    }
    if (strcmp(cmd, "defaults") == 0 && src == CMD_SRC_LOCAL) {
        esp_err_t err = cfg_erase();
        return clamp(err == ESP_OK
                     ? snprintf(out, cap, "saved config erased - 'reboot' to use build defaults\n")
                     : snprintf(out, cap, "erase failed: %s\n", esp_err_to_name(err)), cap);
    }
    if (strcmp(cmd, "reboot") == 0) {
        if (dsp_ota_busy()) {
            // 메인보드를 지운 뒤 재부팅하면 앱 없이 부트로더에 남는다 — 굽기가 끝난 뒤 다시
            return clamp(snprintf(out, cap, "busy: mainboard programming - reboot refused, retry when done\n"), cap);
        }
        *act = CMD_ACT_REBOOT;
        return clamp(snprintf(out, cap, "rebooting\n"), cap);
    }
    if (strcmp(cmd, "stat") == 0) {
        char *arg = strtok_r(NULL, " ", &rest);
        if (arg && strcmp(arg, "json") == 0) {
            return net_format_status_json(out, cap);
        }
        n = clamp(snprintf(out, cap, "fw=%s part=%s ota=%s cfg=%s\n", esp_app_get_description()->version,
                           ota_running_partition(), ota_state_str(), cfg_state_str()), cap);
        n += net_format_status(out + n, cap - n);
        n += setup_format(out + n, cap - n);
        n += dsp_ota_format(out + n, cap - n);
        n += timesync_format(out + n, cap - n);
        return n;
    }
    if (strcmp(cmd, "time") == 0) {
        return timesync_format(out, cap);
    }
    if (strcmp(cmd, "scan") == 0) {
        return cmd_scan(out, cap);
    }
    if (strcmp(cmd, "nettest") == 0) {
        return cmd_nettest(strtok_r(NULL, " ", &rest), out, cap);
    }
    if (strcmp(cmd, "setup") == 0) {
        char *arg = strtok_r(NULL, " ", &rest);
        if (arg) {
            setup_request(strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0);
        }
        return setup_format(out, cap);
    }
    if (strcmp(cmd, "dsp") == 0) {
        // dsp | dsp ver | dsp apply | dsp pkg   (스테이징은 서버 패킷으로만, pkg 는 읽기 전용)
        char *arg = strtok_r(NULL, " ", &rest);
        if (arg && strcmp(arg, "pkg") == 0) {
            // dsp pkg [json | read <slot> <off> <len>] — json·read 는 현장(BLE)·USB 만, UDP 는 읽기 전에 거부
            char *sub = strtok_r(NULL, " ", &rest);
            bool is_json = sub && strcmp(sub, "json") == 0;
            bool is_read = sub && strcmp(sub, "read") == 0;
            if ((is_json || is_read) && src != CMD_SRC_LOCAL) {
                return clamp(snprintf(out, cap, is_json ? "{\"err\":\"local_only\"}\n" : "E local_only\n"), cap);
            }
            if (is_json) {
                return cmd_pkg_json(out, cap);
            }
            if (is_read) {
                char *a = strtok_r(NULL, " ", &rest);
                char *b = strtok_r(NULL, " ", &rest);
                char *c = strtok_r(NULL, " ", &rest);
                return cmd_pkg_read(a, b, c, out, cap);
            }
            return dsp_ota_pkg_format(out, cap);
        }
        if (arg && strcmp(arg, "ver") == 0) {
            dsp_ota_query_version();
            return clamp(snprintf(out, cap, "version query sent - 'dsp' to see\n"), cap);
        }
        if (arg && strcmp(arg, "apply") == 0) {
            dsp_ota_apply("{}", 2);
            return clamp(snprintf(out, cap, "apply requested - progress goes to server (DSP_OTA_RESULT)\n"), cap);
        }
        return dsp_ota_format(out, cap);
    }
    if (strcmp(cmd, "agv") == 0) {
        // agv <본문> — 메인보드 J · M 프레임 통과 (BR-11). 현장(BLE · USB)만, M 본문의 공백까지 줄 끝 그대로
        if (src != CMD_SRC_LOCAL) {
            return clamp(snprintf(out, cap, "E local_only\n"), cap);
        }
        return agv_pass_exec(rest ? rest + strspn(rest, " ") : "", out, cap);
    }
    if (strcmp(cmd, "help") == 0) {
        return clamp(snprintf(out, cap, "cfg [json] | set <key> <value> | save | discard | reboot | stat [json] | time | scan | nettest [host] | setup [on|off] | dsp [ver|apply|pkg]%s\n",
                              src == CMD_SRC_LOCAL ? " | dsp pkg json | dsp pkg read <slot> <off> <len> | defaults | agv <frame>" : ""), cap);
    }
    return clamp(snprintf(out, cap, "unknown command '%s' - type help\n", cmd), cap);
}
