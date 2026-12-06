#pragma once
// 브리지 공통 소형 유틸 (헤더 전용 — ESP-IDF 없이 호스트 gcc 로 시험: tests/bridge_util)
//  - OTA URL 호스트 확인 (결정 11: 호스트가 설정된 서버 IP 일 때만 받음)
//  - heartbeat 주기 hb_ms 허용 범위 (결정 14: 0 = 끔, 100~2000ms)
//  - 설정 로그인 연속 실패 계수 (결정 10: 같은 연결에서 5회 연속 실패 시 끊음)
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#define BU_HB_MS_MIN        100
#define BU_HB_MS_MAX        2000     // 서버 대기 시간(오프라인 5초·확정 15초)이 1초 주기를 전제
#define BU_LOGIN_MAX_FAILS  5

// heartbeat 주기 허용값: 0(끔, 디버그용) 또는 100~2000ms
static inline bool bu_hb_ms_valid(uint32_t v)
{
    return v == 0 || (v >= BU_HB_MS_MIN && v <= BU_HB_MS_MAX);
}

// 10진 dotted-quad (s[0..n)) → 네트워크 바이트 순서. 앞자리 0(예: 010)은 8진 해석 차이가 있어 거부
static inline bool bu_parse_ipv4(const char *s, size_t n, uint32_t *out_be)
{
    uint8_t o[4];
    size_t i = 0;
    for (int k = 0; k < 4; k++) {
        if (k > 0) {
            if (i >= n || s[i] != '.') return false;
            i++;
        }
        size_t start = i;
        unsigned v = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9' && i - start < 3) {
            v = v * 10 + (unsigned)(s[i] - '0');
            i++;
        }
        size_t len = i - start;
        if (len == 0 || v > 255 || (len > 1 && s[start] == '0')) return false;
        o[k] = (uint8_t)v;
    }
    if (i != n) return false;
    memcpy(out_be, o, 4);       // 메모리 순서 = 네트워크 바이트 순서 (in_addr.s_addr 과 같음)
    return true;
}

// s 가 소문자 접두어 pre 로 시작하는지 (대소문자 무시 — URL 스킴은 대소문자를 가리지 않음)
static inline bool bu_prefix_ci(const char *s, const char *pre)
{
    for (; *pre; s++, pre++) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != *pre) return false;
    }
    return true;
}

// URL 이 http(s)://<서버 IP>[:포트][/...] 꼴이고 호스트가 server_ip_be(네트워크 바이트 순서)와 같은지.
// 호스트 부분은 숫자·점·콜론만 허용 — 사용자 정보(a@b), 호스트 이름, IPv6, 역슬래시 등 파서마다 해석이 다른 꼴은 모두 거부
static inline bool bu_url_host_is(const char *url, uint32_t server_ip_be)
{
    const char *p;
    if (url == NULL || server_ip_be == 0) return false;
    if (bu_prefix_ci(url, "http://")) {
        p = url + 7;
    } else if (bu_prefix_ci(url, "https://")) {
        p = url + 8;
    } else {
        return false;
    }
    size_t a = 0;               // authority 길이
    while (p[a] != '\0' && p[a] != '/' && p[a] != '?' && p[a] != '#') {
        char c = p[a];
        if (!((c >= '0' && c <= '9') || c == '.' || c == ':')) return false;
        a++;
    }
    const char *colon = memchr(p, ':', a);
    size_t hl = colon ? (size_t)(colon - p) : a;
    if (colon) {
        size_t pl = a - hl - 1;
        unsigned port = 0;
        if (pl == 0 || pl > 5) return false;
        for (size_t i = 0; i < pl; i++) {
            char c = colon[1 + i];
            if (c < '0' || c > '9') return false;
            port = port * 10 + (unsigned)(c - '0');
        }
        if (port == 0 || port > 65535) return false;
    }
    uint32_t ip;
    return bu_parse_ipv4(p, hl, &ip) && ip == server_ip_be;
}

// ───── 서버 시각 동기 (TIME 패킷 payload 해석) ─────
#define BU_UNIX_MS_MIN  1700000000000LL     // 2023-11 — 이보다 이른 값은 서버 시계가 틀린 것으로 보고 쓰지 않음
#define BU_TIME_RTT_MAX 10000               // 왕복 지연이 이보다 길면 오래된 응답으로 보고 버림 (ms)

// JSON 한 줄에서 "key":정수 를 찾는다. payload 는 NUL 로 끝나지 않으므로 길이를 받는다. 못 찾거나 정수가 아니면 false
static inline bool bu_json_i64(const char *js, size_t len, const char *key, int64_t *out)
{
    char pat[16];
    size_t kl = strlen(key);
    if (kl + 4 > sizeof(pat)) return false;
    pat[0] = '"';
    memcpy(pat + 1, key, kl);
    pat[kl + 1] = '"';
    pat[kl + 2] = ':';
    size_t pl = kl + 3;
    for (size_t i = 0; i + pl <= len; i++) {
        if (memcmp(js + i, pat, pl) != 0) continue;
        size_t j = i + pl;
        while (j < len && js[j] == ' ') j++;
        bool neg = false;
        if (j < len && js[j] == '-') { neg = true; j++; }
        if (j >= len || js[j] < '0' || js[j] > '9') return false;
        int64_t v = 0;
        int digits = 0;
        for (; j < len && js[j] >= '0' && js[j] <= '9'; j++) {
            if (++digits > 18) return false;
            v = v * 10 + (js[j] - '0');
        }
        *out = neg ? -v : v;
        return true;
    }
    return false;
}

typedef struct {
    int64_t unix_ms;    // 맞출 시각 (UTC unix ms)
    int32_t rtt_ms;     // 왕복 지연 (서버가 먼저 보낸 경우 -1)
    bool    pushed;     // 서버가 먼저 보낸 {"t2"} 형태
} bu_time_t;

// 서버 TIME 패킷 → 맞출 시각. up_ms = 이 패킷을 받은 순간의 브리지 가동 ms, pending_t0 = 보낸 요청의 t0 (없으면 -1).
//  - 요청 응답 {"t0","t1","t2"}: t0 가 보낸 요청과 같아야 한다. rtt = (up_ms − t0) − (t2 − t1), 시각 = t2 + rtt/2 (NTP 한 번 교환).
//    ms 로 내림한 오차(−5..−1)는 0 으로 보고, 0..BU_TIME_RTT_MAX 밖이면 버린다
//  - 서버가 먼저 보낸 {"t2"}: 시각 = t2 (한 방향 지연만큼 늦음)
// t2 가 BU_UNIX_MS_MIN 보다 이르면(서버 시계가 1970 근처) 버린다
static inline bool bu_time_solve(const char *js, size_t len, int64_t up_ms, int64_t pending_t0, bu_time_t *out)
{
    int64_t t0, t1, t2;
    if (!bu_json_i64(js, len, "t2", &t2) || t2 < BU_UNIX_MS_MIN) return false;
    if (!bu_json_i64(js, len, "t0", &t0)) {
        out->unix_ms = t2;
        out->rtt_ms = -1;
        out->pushed = true;
        return true;
    }
    if (pending_t0 < 0 || t0 != pending_t0 || !bu_json_i64(js, len, "t1", &t1)) return false;
    int64_t rtt = (up_ms - t0) - (t2 - t1);
    if (rtt < 0 && rtt >= -5) rtt = 0;
    if (rtt < 0 || rtt > BU_TIME_RTT_MAX) return false;
    out->unix_ms = t2 + rtt / 2;
    out->rtt_ms = (int32_t)rtt;
    out->pushed = false;
    return true;
}

// RFC 4648 base64 (패딩 포함). dst 에 NUL 을 붙여 쓰고 NUL 제외 길이를 돌려준다.
// 4*ceil(n/3)+1 이 cap 보다 크면 아무것도 쓰지 않고 0 (n == 0 이면 빈 문자열, 0)
static inline size_t bu_base64(const uint8_t *src, size_t n, char *dst, size_t cap)
{
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t groups = n / 3 + (n % 3 != 0);
    if (cap == 0 || groups > (cap - 1) / 4) return 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1 < n) v |= (uint32_t)src[i + 1] << 8;
        if (i + 2 < n) v |= src[i + 2];
        dst[o++] = T[v >> 18];
        dst[o++] = T[(v >> 12) & 63];
        dst[o++] = i + 1 < n ? T[(v >> 6) & 63] : '=';
        dst[o++] = i + 2 < n ? T[v & 63] : '=';
    }
    dst[o] = '\0';
    return o;
}

// 같은 연결(session)에서의 로그인 연속 실패 계수
typedef struct {
    uint32_t session;
    uint8_t  fails;
} bu_login_guard_t;

// 실패 1회 기록. true = 연속 BU_LOGIN_MAX_FAILS 회 — 이 연결을 끊어야 함 (계수는 0 으로)
static inline bool bu_login_fail(bu_login_guard_t *g, uint32_t session)
{
    if (g->session != session) {
        g->session = session;
        g->fails = 0;
    }
    if (++g->fails >= BU_LOGIN_MAX_FAILS) {
        g->fails = 0;
        return true;
    }
    return false;
}

// 로그인 성공 → 계수 초기화
static inline void bu_login_ok(bu_login_guard_t *g, uint32_t session)
{
    g->session = session;
    g->fails = 0;
}

// ───── agv 통과 명령 (BR-11) — 본문 = 프레임의 STX 다음 ~ BCC (STX · ETX 제외) ─────
//  - 종류 J: 18자 고정 (20바이트 프레임)
//  - 종류 M: 15~79자 (페이로드 없는 ID · ST 15자, 페이로드 32바이트 상한 79자)
//  - 그 밖의 종류(ACS E W A N C 등)는 주입 차단
#define BU_AGV_J_LEN     18
#define BU_AGV_M_MIN     15
#define BU_AGV_M_MAX     79
#define BU_AGV_OK        0
#define BU_AGV_E_TYPE    1      // 첫 글자 J · M 아님, 또는 인쇄 문자(0x20~0x7E) 아닌 바이트
#define BU_AGV_E_LEN     2      // 종류별 길이 범위 밖

// 본문 s[0..n) 검사. 호기·BCC·CRC 는 DSP 가 검사 (호기 변경 직후에도 통과해야 함)
static inline int bu_agv_body_check(const char *s, size_t n)
{
    if (n == 0 || (s[0] != 'J' && s[0] != 'M')) return BU_AGV_E_TYPE;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < 0x20 || s[i] > 0x7E) return BU_AGV_E_TYPE;
    }
    if (s[0] == 'J' ? n != BU_AGV_J_LEN : (n < BU_AGV_M_MIN || n > BU_AGV_M_MAX)) return BU_AGV_E_LEN;
    return BU_AGV_OK;
}

// 서버 하향 페이로드에 J 프레임(STX 바로 뒤 'J')이 하나라도 있으면 true (BR-12, FT-22: J 만 차단, M · 그 밖은 통과)
static inline bool bu_agv_has_j(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 1 < n; i++) {
        if (p[i] == 0x02 && p[i + 1] == 'J') return true;
    }
    return false;
}

// 서버 하향 페이로드 차단 판정 (BR-12). 메인보드 파서는 바이트 스트림이라 패킷 사이로 나뉜 STX | J 도 한 프레임
//  - tail_stx = 직전 하향 페이로드 끝 바이트가 STX 였는지 (패킷 간 상태, 호출자가 보관)
//  - 차단 = 페이로드 안 STX+'J' 또는 (tail_stx && 첫 바이트 'J')
//  - 차단 여부와 무관하게 tail_stx 갱신, 빈 페이로드는 유지
static inline bool bu_agv_down_block(bool *tail_stx, const uint8_t *p, size_t n)
{
    if (n == 0) return false;
    bool block = bu_agv_has_j(p, n) || (*tail_stx && p[0] == 'J');
    *tail_stx = p[n - 1] == 0x02;
    return block;
}

// 서버 하향 'M' 튜닝 명령(CMD 가 TA · TK) 차단 (BR-15, FT-52). 바이트 스트림 상태기계 — 패킷 사이로 나뉘어도 처리
//  - 프레임: STX 'M' PAN MSG AGV(2) CMD(2) … → STX 기준 CMD 는 자리 6·7. TX 등 다른 M 은 통과
//  - CMD 가 끝난 바이트를 담은 패킷만 차단 (앞 패킷에 실린 앞부분은 이미 나간 뒤라 메인보드가 깨진 프레임으로 버림)
//  - st 는 호출자가 보관 (패킷 간 상태), 차단 여부와 무관하게 갱신
typedef struct {
    uint8_t pos;    // STX 이후 읽은 바이트 수 (0 = 프레임 밖)
    uint8_t c0;     // CMD 첫 글자
} bu_tune_t;

static inline bool bu_agv_tune_block(bu_tune_t *st, const uint8_t *p, size_t n)
{
    bool block = false;
    for (size_t i = 0; i < n; i++) {
        uint8_t b = p[i];
        if (b == 0x02) {
            st->pos = 1;
        } else if (st->pos > 0) {
            st->pos++;
            if (st->pos == 2 && b != 'M') {
                st->pos = 0;
            } else if (st->pos == 7) {
                st->c0 = b;
            } else if (st->pos == 8) {
                block |= st->c0 == 'T' && (b == 'A' || b == 'K');
                st->pos = 0;
            }
        }
    }
    return block;
}

// 메인보드 수신 프레임(STX..ETX)이 기다리는 응답인지: 같은 종류 + 같은 MsgID(자리 3) + 본문 검사 통과
static inline bool bu_agv_reply_match(const uint8_t *f, size_t len, char type, char msg)
{
    return len >= 4 && f[0] == 0x02 && f[len - 1] == 0x03 && f[1] == (uint8_t)type && f[3] == (uint8_t)msg &&
           bu_agv_body_check((const char *)f + 1, len - 2) == BU_AGV_OK;
}
