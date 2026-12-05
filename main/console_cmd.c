#include <stdio.h>
#include <string.h>
#include "esp_console.h"
#include "esp_system.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "app_config.h"
#include "uart_bridge.h"
#include "net_bridge.h"
#include "ota.h"
#include "setup.h"
#include "dsp_ota.h"
#include "esp_app_desc.h"
#include "cmd.h"
#include "agv_pass.h"
#include "timesync.h"
#include "bridge_util.h"
#include "console_cmd.h"

static const char *TAG = "console";

static int cmd_cfg(int argc, char **argv)
{
    static char js[768];                // 콘솔 태스크 스택 절약 (명령은 한 번에 하나)
    if (argc == 2 && strcmp(argv[1], "json") == 0) {
        cmd_cfg_json(js, sizeof(js));
        puts(js);
        return 0;
    }
    cfg_print();
    return 0;
}

static int con_time(int argc, char **argv)
{
    char t[160];
    timesync_format(t, sizeof(t));
    fputs(t, stdout);
    return 0;
}

static int con_scan(int argc, char **argv)
{
    static char js[1024];               // 콘솔 태스크 스택 절약
    cmd_scan(js, sizeof(js));
    puts(js);
    return 0;
}

static int con_nettest(int argc, char **argv)
{
    static char txt[400];
    cmd_nettest(argc > 1 ? argv[1] : NULL, txt, sizeof(txt));
    fputs(txt, stdout);
    return 0;
}

static int cmd_discard(int argc, char **argv)
{
    cfg_discard();
    printf("discarded - edit copy now equals running config\n");
    return 0;
}

static int cmd_set(int argc, char **argv)
{
    if (argc != 3) {
        printf("usage: set <key> <value>\n"
               "keys : agv ssid pass(- = none) ip(dhcp) mask gw server server_port local_port\n"
               "       dns(auto or IPv4) dns2(auto or IPv4) rfid_dst(off / 255.255.255.255) rfid_port\n"
               "       main_baud rfid_baud hb_ms(0 = off, 100-2000)\n");
        return 1;
    }
    if (!cfg_set(argv[1], argv[2])) {
        printf("invalid key or value\n");
        return 1;
    }
    printf("ok - 'save' then 'reboot' to apply\n");
    return 0;
}

static int cmd_save(int argc, char **argv)
{
    esp_err_t err = cfg_save(false);
    if (err != ESP_OK) {
        printf("save failed: %s\n", esp_err_to_name(err));
        return 1;
    }
    printf("saved\n");
    return 0;
}

static int cmd_defaults(int argc, char **argv)
{
    esp_err_t err = cfg_erase();
    if (err != ESP_OK) {
        printf("erase failed: %s\n", esp_err_to_name(err));
        return 1;
    }
    printf("saved config erased - reboot to use build defaults\n");
    return 0;
}

static int cmd_reboot(int argc, char **argv)
{
    if (dsp_ota_busy()) {
        printf("busy: mainboard programming - reboot refused, retry when done\n");
        return 1;
    }
    esp_restart();
    return 0;
}

static void print_uart(const char *name, const uart_stat_t *s)
{
    printf("%s: rx_frm=%lu rx_B=%lu tx_frm=%lu tx_B=%lu ovf=%lu err=%lu long=%lu no_etx=%lu resync=%lu tx_drop=%lu\n", name,
           (unsigned long)s->rx_frames, (unsigned long)s->rx_bytes,
           (unsigned long)s->tx_frames, (unsigned long)s->tx_bytes,
           (unsigned long)s->overflow, (unsigned long)s->rx_err,
           (unsigned long)s->overlong, (unsigned long)s->no_etx,
           (unsigned long)s->resync, (unsigned long)s->tx_drop);
}

static int cmd_stat(int argc, char **argv)
{
    static char su[256];                // dsp 한 줄(pkg 포함) ~180 B
    if (argc == 2 && strcmp(argv[1], "json") == 0) {
        static char js[1024];           // dsp 객체에 pkg 가 붙어 최대 ~900 B (0.9.0~)
        net_format_status_json(js, sizeof(js));
        puts(js);
        return 0;
    }
    net_print_status();
    setup_format(su, sizeof(su));
    fputs(su, stdout);
    dsp_ota_format(su, sizeof(su));
    fputs(su, stdout);
    print_uart("main", uart_bridge_stat(PORT_MAIN));
    print_uart("rfid", uart_bridge_stat(PORT_RFID));
    printf("heap: %lu\n", (unsigned long)esp_get_free_heap_size());
    return 0;
}

// ota            : 상태 표시
// ota <url>      : 벤치용 수동 업데이트 (현장은 서버가 OTA_START 패킷으로 지시)
// ota confirm    : 롤백 대기 중인 펌웨어를 수동 확정
static int cmd_ota(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "confirm") == 0) {
        ota_confirm();
    } else if (argc == 2) {
        esp_err_t err = ota_start(argv[1]);
        if (err != ESP_OK) {
            // INVALID_ARG: URL 형식 또는 호스트가 설정된 서버 IP 가 아님 / INVALID_STATE: OTA·메인보드 작업 중
            printf("ota start failed: %s (url host must be the configured server IP; refused while mainboard is busy)\n",
                   esp_err_to_name(err));
            return 1;
        }
        printf("ota started - progress is sent to server, reboot on success\n");
        return 0;
    }
    printf("fw=%s part=%s state=%s\n", esp_app_get_description()->version, ota_running_partition(), ota_state_str());
    return 0;
}

// setup        : 무선 설정 모드 상태
// setup on|off : 설정 모드 열기/닫기 (휴대폰 BLE 터미널 앱으로 접속)
static int cmd_setup(int argc, char **argv)
{
    char buf[128];
    if (argc == 2) {
        setup_request(strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0);
    }
    setup_format(buf, sizeof(buf));
    fputs(buf, stdout);
    return 0;
}

// dsp          : 메인보드 펌웨어 상태 (앱/부트로더 버전, 스테이징)
// dsp ver      : 버전 다시 조회
// dsp apply    : 스테이징된 이미지 적용 (벤치용 — 현장은 서버 DSP_OTA_APPLY)
// dsp pkg      : 보관된 메인보드 패키지(.dsppkg) 슬롯 2개 상태
static int cmd_dsp(int argc, char **argv)
{
    static char buf[320];               // 콘솔 태스크 스택 절약
    static char big[1024];              // pkg read 한 줄(최대 ~726 B)
    if (argc >= 3 && strcmp(argv[1], "pkg") == 0) {
        if (strcmp(argv[2], "json") == 0 && argc == 3) {
            cmd_pkg_json(big, sizeof(big));
            fputs(big, stdout);
            return 0;
        }
        if (strcmp(argv[2], "read") == 0) {
            cmd_pkg_read(argc > 3 ? argv[3] : NULL, argc > 4 ? argv[4] : NULL, argc > 5 ? argv[5] : NULL, big, sizeof(big));
            fputs(big, stdout);
            return 0;
        }
    }
    if (argc == 2 && strcmp(argv[1], "pkg") == 0) {
        dsp_ota_pkg_format(buf, sizeof(buf));
        fputs(buf, stdout);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "ver") == 0) {
        dsp_ota_query_version();
        printf("version query sent\n");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "apply") == 0) {
        dsp_ota_apply("{}", 2);
        printf("apply requested - watch log / server DSP_OTA_RESULT\n");
        return 0;
    }
    dsp_ota_format(buf, sizeof(buf));
    fputs(buf, stdout);
    return 0;
}

// agv <본문> : 메인보드 J · M 프레임 통과 (BR-11). 콘솔이 공백으로 나눈 인자를 한 칸 공백으로 다시 이음 (M 의 BCC 앞 공백)
static int con_agv(int argc, char **argv)
{
    static char body[BU_AGV_M_MAX + 2];
    static char txt[BU_AGV_M_MAX + 8];
    size_t n = 0;
    body[0] = '\0';
    for (int i = 1; i < argc; i++) {
        int k = snprintf(body + n, sizeof(body) - n, i > 1 ? " %s" : "%s", argv[i]);
        if (k < 0 || (size_t)k >= sizeof(body) - n) {
            puts("E len");
            return 1;
        }
        n += (size_t)k;
    }
    agv_pass_exec(body, txt, sizeof(txt));
    fputs(txt, stdout);
    return 0;
}

static int cmd_log(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: log <none|error|warn|info|debug|verbose>\n"
               "sets the runtime log level for all components (not saved across reboot)\n");
        return 1;
    }

    esp_log_level_t level;
    if (strcmp(argv[1], "none") == 0) {
        level = ESP_LOG_NONE;
    } else if (strcmp(argv[1], "error") == 0) {
        level = ESP_LOG_ERROR;
    } else if (strcmp(argv[1], "warn") == 0 || strcmp(argv[1], "warning") == 0) {
        level = ESP_LOG_WARN;
    } else if (strcmp(argv[1], "info") == 0) {
        level = ESP_LOG_INFO;
    } else if (strcmp(argv[1], "debug") == 0) {
        level = ESP_LOG_DEBUG;
    } else if (strcmp(argv[1], "verbose") == 0) {
        level = ESP_LOG_VERBOSE;
    } else {
        printf("invalid level: %s\n", argv[1]);
        return 1;
    }

    esp_log_level_set("*", level);
    printf("runtime log level set to %s\n", argv[1]);
    return 0;
}

static int cmd_mon(int argc, char **argv)
{
    if (argc == 2) {
        g_monitor = (strcmp(argv[1], "1") == 0 || strcmp(argv[1], "on") == 0);
    }
    printf("monitor %s\n", g_monitor ? "on" : "off");
    return 0;
}

void console_start(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "bridge>";
    rc.max_cmdline_length = 160;
    rc.task_stack_size = 6144;      // dsp pkg read 가 콘솔 태스크 스택에 512 B 버퍼를 잡는다

    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
#if defined(CONFIG_ESP_CONSOLE_UART_DEFAULT) || defined(CONFIG_ESP_CONSOLE_UART_CUSTOM)
    esp_console_dev_uart_config_t hw = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    err = esp_console_new_repl_uart(&hw, &rc, &repl);
#elif defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG)
    esp_console_dev_usb_serial_jtag_config_t hw = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    err = esp_console_new_repl_usb_serial_jtag(&hw, &rc, &repl);
#endif
    if (err != ESP_OK) {
        // 콘솔 실패는 브리지 동작과 무관하므로 로그만 남김
        ESP_LOGE(TAG, "console init failed: %s", esp_err_to_name(err));
        return;
    }

    const esp_console_cmd_t cmds[] = {
        { .command = "cfg",      .help = "show config [json]",                  .func = cmd_cfg },
        { .command = "set",      .help = "set <key> <value> (run without args for keys)", .func = cmd_set },
        { .command = "save",     .help = "save config to NVS",                  .func = cmd_save },
        { .command = "discard",  .help = "undo unsaved set (edit copy = running config)", .func = cmd_discard },
        { .command = "defaults", .help = "erase saved config (build defaults on reboot)", .func = cmd_defaults },
        { .command = "reboot",   .help = "restart",                             .func = cmd_reboot },
        { .command = "stat",     .help = "wifi / network / uart counters [json]", .func = cmd_stat },
        { .command = "time",     .help = "server time sync status (UTC)", .func = con_time },
        { .command = "scan",     .help = "list visible 2.4GHz APs as JSON (2-3 s; use while the AGV is stopped)", .func = con_scan },
        { .command = "nettest",  .help = "nettest [host] : ping the server (or host) 3 times, resolve host name", .func = con_nettest },
        { .command = "mon",     .help = "mon <0|1> : hex dump every frame",    .func = cmd_mon },
        { .command = "log",      .help = "log <none|error|warn|info|debug|verbose> : runtime log level", .func = cmd_log },
        { .command = "ota",      .help = "ota [<url>|confirm] : firmware update / confirm", .func = cmd_ota },
        { .command = "setup",    .help = "setup [on|off] : wireless setup mode (phone BLE)", .func = cmd_setup },
        { .command = "agv",      .help = "agv <frame> : send J / M frame body (STX..BCC excl. STX) to main board, wait reply", .func = con_agv },
        { .command = "dsp",      .help = "dsp [ver|apply|pkg [json|read <slot> <off> <len>]] : main board firmware status / query / apply staged / stored packages", .func = cmd_dsp },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_console_cmd_register(&cmds[i]));
    }
    esp_console_register_help_command();
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_console_start_repl(repl));
}
