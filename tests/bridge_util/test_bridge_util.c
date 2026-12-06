// bridge_util.h 시험: OTA URL 호스트 확인(결정 11), hb_ms 범위(결정 14), 로그인 연속 실패(결정 10)
#include <string.h>
#include "bridge_util.h"
#include "test_common.h"

static uint32_t ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    uint8_t o[4] = { a, b, c, d };
    uint32_t v;
    memcpy(&v, o, 4);       // 네트워크 바이트 순서 (in_addr.s_addr 과 같음)
    return v;
}

static void test_hb_ms(void)
{
    CHECK(bu_hb_ms_valid(0));
    CHECK(bu_hb_ms_valid(100));
    CHECK(bu_hb_ms_valid(1000));
    CHECK(bu_hb_ms_valid(2000));
    CHECK(!bu_hb_ms_valid(1));
    CHECK(!bu_hb_ms_valid(99));
    CHECK(!bu_hb_ms_valid(2001));
    CHECK(!bu_hb_ms_valid(10000));
    CHECK(!bu_hb_ms_valid(60000));
}

static void test_parse_ipv4(void)
{
    uint32_t v;
    CHECK(bu_parse_ipv4("192.168.0.10", 12, &v) && v == ip(192, 168, 0, 10));
    CHECK(bu_parse_ipv4("0.0.0.0", 7, &v) && v == 0);
    CHECK(bu_parse_ipv4("255.255.255.255", 15, &v) && v == ip(255, 255, 255, 255));
    CHECK(!bu_parse_ipv4("256.1.1.1", 9, &v));
    CHECK(!bu_parse_ipv4("1.2.3", 5, &v));
    CHECK(!bu_parse_ipv4("1.2.3.4.5", 9, &v));
    CHECK(!bu_parse_ipv4("1.2.3.", 6, &v));
    CHECK(!bu_parse_ipv4("01.2.3.4", 8, &v));      // 8진 해석 차이
    CHECK(!bu_parse_ipv4("1..3.4", 6, &v));
    CHECK(!bu_parse_ipv4("1234.1.1.1", 10, &v));
    CHECK(!bu_parse_ipv4("", 0, &v));
    CHECK(bu_parse_ipv4("10.0.0.1xyz", 8, &v) && v == ip(10, 0, 0, 1));   // 길이 n 까지만 봄
}

static void test_url_host(void)
{
    const uint32_t srv = ip(192, 168, 0, 10);
    // 허용
    CHECK(bu_url_host_is("http://192.168.0.10/api/firmware/a.bin", srv));
    CHECK(bu_url_host_is("http://192.168.0.10:8080/api/firmware/a.bin", srv));
    CHECK(bu_url_host_is("https://192.168.0.10/x.bin", srv));
    CHECK(bu_url_host_is("http://192.168.0.10", srv));
    CHECK(bu_url_host_is("http://192.168.0.10?f=1", srv));
    CHECK(bu_url_host_is("http://192.168.0.10:65535/", srv));
    // 다른 호스트·이름
    CHECK(!bu_url_host_is("http://192.168.0.11/a.bin", srv));
    CHECK(!bu_url_host_is("http://10.0.0.5/a.bin", srv));
    CHECK(!bu_url_host_is("http://gateway.local/a.bin", srv));
    CHECK(!bu_url_host_is("http://github.com/a.bin", srv));
    // 파서마다 해석이 다른 꼴
    CHECK(!bu_url_host_is("http://192.168.0.10@10.0.0.5/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10:80@10.0.0.5/a.bin", srv));
    CHECK(!bu_url_host_is("http://user:pw@192.168.0.10/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10\\@10.0.0.5/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.000.010/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10./a.bin", srv));
    CHECK(!bu_url_host_is("http://[::1]/a.bin", srv));
    CHECK(!bu_url_host_is("http:///a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10:/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10:0/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10:65536/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10:123456/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10:80:90/a.bin", srv));
    CHECK(!bu_url_host_is("http://192.168.0.10%2f/a.bin", srv));
    // 스킴
    CHECK(bu_url_host_is("HTTP://192.168.0.10/a.bin", srv));
    CHECK(!bu_url_host_is("ftp://192.168.0.10/a.bin", srv));
    CHECK(!bu_url_host_is("file:///a.bin", srv));
    CHECK(!bu_url_host_is("httpx://192.168.0.10/a.bin", srv));
    CHECK(!bu_url_host_is("192.168.0.10/a.bin", srv));
    CHECK(!bu_url_host_is("", srv));
    CHECK(!bu_url_host_is(NULL, srv));
    // 서버 IP 미설정(0)이면 아무것도 받지 않음
    CHECK(!bu_url_host_is("http://0.0.0.0/a.bin", 0));
}

static void test_login_guard(void)
{
    bu_login_guard_t g = {0};
    // 같은 연결에서 4회까지는 유지, 5회째 끊음
    for (int i = 0; i < BU_LOGIN_MAX_FAILS - 1; i++) {
        CHECK(!bu_login_fail(&g, 1));
    }
    CHECK(bu_login_fail(&g, 1));
    // 끊은 뒤 계수 초기화
    CHECK(!bu_login_fail(&g, 1));
    // 성공하면 초기화
    bu_login_ok(&g, 1);
    for (int i = 0; i < BU_LOGIN_MAX_FAILS - 1; i++) {
        CHECK(!bu_login_fail(&g, 1));
    }
    CHECK(bu_login_fail(&g, 1));
    // 새 연결이면 새로 셈 (첫 연결 session=1, 초기 guard session=0)
    bu_login_guard_t h = {0};
    for (int i = 0; i < BU_LOGIN_MAX_FAILS - 1; i++) {
        CHECK(!bu_login_fail(&h, 1));
    }
    CHECK(!bu_login_fail(&h, 2));     // 다른 연결 → 1회째
    for (int i = 0; i < BU_LOGIN_MAX_FAILS - 2; i++) {
        CHECK(!bu_login_fail(&h, 2));
    }
    CHECK(bu_login_fail(&h, 2));
}

static bool solve(const char *js, int64_t up_ms, int64_t pending, bu_time_t *t)
{
    return bu_time_solve(js, strlen(js), up_ms, pending, t);
}

static void test_json_i64(void)
{
    int64_t v = 0;
    CHECK(bu_json_i64("{\"t0\":123,\"t1\":-5}", 18, "t0", &v) && v == 123);
    CHECK(bu_json_i64("{\"t0\":123,\"t1\":-5}", 18, "t1", &v) && v == -5);
    CHECK(bu_json_i64("{\"t2\": 1760700000123}", 21, "t2", &v) && v == 1760700000123LL);   // 콜론 뒤 공백 허용
    CHECK(!bu_json_i64("{\"t0\":123}", 10, "t2", &v));                                       // 없는 키
    CHECK(!bu_json_i64("{\"t0\":\"x\"}", 10, "t0", &v));                                     // 정수가 아님
    CHECK(!bu_json_i64("{\"t0\":1234567890123456789012}", 28, "t0", &v));                    // 너무 긴 수
    CHECK(!bu_json_i64("{\"t0\":12", 8, "t0", &v) || v == 12);                               // 길이로 자른 입력 (뒤를 읽지 않음)
    CHECK(!bu_json_i64("{\"xt0\":1}", 9, "t0", &v));                                         // 키 일부와 겹쳐도 따옴표까지 맞아야 함
    CHECK(!bu_json_i64("{\"t0\":1}", 3, "t0", &v));                                          // len 이 짧으면 못 찾음
}

static void test_time_solve(void)
{
    bu_time_t t;
    // 요청 응답: 요청을 가동 1000ms 에 보냈고 4ms 걸려 1004 에 받음. 서버는 받아서 2ms 뒤에 보냄 → rtt = 4 − 2 = 2
    CHECK(solve("{\"t0\":1000,\"t1\":1760700000100,\"t2\":1760700000102}", 1004, 1000, &t));
    CHECK(t.unix_ms == 1760700000103LL && t.rtt_ms == 2 && !t.pushed);           // t2 + rtt/2
    // 요청과 짝이 안 맞는 응답(옛 요청)·요청한 적 없음 → 버림
    CHECK(!solve("{\"t0\":900,\"t1\":1760700000100,\"t2\":1760700000102}", 1004, 1000, &t));
    CHECK(!solve("{\"t0\":1000,\"t1\":1760700000100,\"t2\":1760700000102}", 1004, -1, &t));
    // t1 이 없으면 rtt 를 못 구함
    CHECK(!solve("{\"t0\":1000,\"t2\":1760700000102}", 1004, 1000, &t));
    // 같은 밀리초 안에 돌아와 −1 이 나와도 0 으로 (내림 오차), −6 이하는 거부
    CHECK(solve("{\"t0\":1000,\"t1\":1760700000100,\"t2\":1760700000101}", 1000, 1000, &t) && t.rtt_ms == 0 && t.unix_ms == 1760700000101LL);
    CHECK(!solve("{\"t0\":1000,\"t1\":1760700000100,\"t2\":1760700000107}", 1000, 1000, &t));
    // 너무 오래 걸린 응답(10초 초과)은 오래된 것으로 봄
    CHECK(solve("{\"t0\":1000,\"t1\":1760700000100,\"t2\":1760700000100}", 11000, 1000, &t) && t.rtt_ms == 10000);
    CHECK(!solve("{\"t0\":1000,\"t1\":1760700000100,\"t2\":1760700000100}", 11001, 1000, &t));
    // 서버가 먼저 보낸 {"t2"}: 그 값 그대로
    CHECK(solve("{\"t2\":1760700005000}", 123456, -1, &t) && t.unix_ms == 1760700005000LL && t.pushed && t.rtt_ms == -1);
    CHECK(solve("{\"t2\":1760700005000}", 123456, 777, &t) && t.pushed);          // 요청 중이어도 먼저 온 것은 받음
    // 서버 시계가 1970 근처·t2 없음·형식 틀림 → 버림
    CHECK(!solve("{\"t2\":1000}", 5, -1, &t));
    CHECK(!solve("{\"t0\":1,\"t1\":2}", 5, 1, &t));
    CHECK(!solve("garbage", 5, -1, &t));
}

static void test_base64(void)
{
    char o[16];
    // RFC 4648 시험 벡터
    CHECK(bu_base64((const uint8_t *)"", 0, o, sizeof(o)) == 0 && o[0] == '\0');
    CHECK(bu_base64((const uint8_t *)"f", 1, o, sizeof(o)) == 4 && strcmp(o, "Zg==") == 0);
    CHECK(bu_base64((const uint8_t *)"fo", 2, o, sizeof(o)) == 4 && strcmp(o, "Zm8=") == 0);
    CHECK(bu_base64((const uint8_t *)"foo", 3, o, sizeof(o)) == 4 && strcmp(o, "Zm9v") == 0);
    CHECK(bu_base64((const uint8_t *)"foobar", 6, o, sizeof(o)) == 8 && strcmp(o, "Zm9vYmFy") == 0);
    // 0xFF 바이트 (+ / 문자표 끝)
    CHECK(bu_base64((const uint8_t *)"\xff\xff\xff", 3, o, sizeof(o)) == 4 && strcmp(o, "////") == 0);
    CHECK(bu_base64((const uint8_t *)"\xfb\xef\xbe", 3, o, sizeof(o)) == 4 && strcmp(o, "++++") == 0);
    // 공간 부족: 문자 수 + NUL 이 cap 에 들어가야 함 — 모자라면 0, 한 글자도 쓰지 않음
    memset(o, 'x', sizeof(o));
    CHECK(bu_base64((const uint8_t *)"foo", 3, o, 4) == 0 && o[0] == 'x');
    CHECK(bu_base64((const uint8_t *)"foo", 3, o, 5) == 4 && strcmp(o, "Zm9v") == 0);
    CHECK(bu_base64((const uint8_t *)"foobar", 6, o, 8) == 0);
    CHECK(bu_base64((const uint8_t *)"f", 1, o, 0) == 0);
}

// agv 통과 (BR-11) 정본 벡터: AGV_CFG_Manager docs/vectors/aft_frames.txt 의 J · M 프레임 바이트 그대로 (STX · ETX 포함, 호기 07)
typedef struct {
    const char *name;
    size_t      n;
    uint8_t     b[24];
} agv_vec_t;

static const agv_vec_t k_agv[] = {
    { "J_REQ_ENTER", 20, { 0x02, 0x4A, 0x30, 0x31, 0x30, 0x37, 0x45, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x32, 0x37, 0x30, 0x03 } },
    { "J_REQ_DRIVE_50_50", 20, { 0x02, 0x4A, 0x30, 0x32, 0x30, 0x37, 0x44, 0x2B, 0x30, 0x35, 0x30, 0x2B, 0x30, 0x35, 0x30, 0x30, 0x44, 0x43, 0x45, 0x03 } },
    { "J_REQ_DRIVE_M30_P30", 20, { 0x02, 0x4A, 0x30, 0x33, 0x30, 0x37, 0x44, 0x2D, 0x30, 0x33, 0x30, 0x2B, 0x30, 0x33, 0x30, 0x30, 0x45, 0x38, 0x33, 0x03 } },
    { "J_REQ_DRIVE_25_CLR", 20, { 0x02, 0x4A, 0x30, 0x34, 0x30, 0x37, 0x44, 0x2B, 0x30, 0x32, 0x35, 0x2B, 0x30, 0x32, 0x35, 0x31, 0x36, 0x33, 0x37, 0x03 } },
    { "J_REQ_STOP", 20, { 0x02, 0x4A, 0x30, 0x35, 0x30, 0x37, 0x53, 0x2B, 0x30, 0x30, 0x30, 0x2B, 0x30, 0x30, 0x30, 0x30, 0x44, 0x45, 0x38, 0x03 } },
    { "J_REQ_EXIT", 20, { 0x02, 0x4A, 0x30, 0x36, 0x30, 0x37, 0x58, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x44, 0x36, 0x39, 0x03 } },
    { "J_RSP_RUN_75", 20, { 0x02, 0x4A, 0x30, 0x32, 0x30, 0x37, 0x52, 0x30, 0x30, 0x37, 0x35, 0x31, 0x30, 0x31, 0x32, 0x2B, 0x30, 0x35, 0x35, 0x03 } },
    { "J_RSP_ENTER_OK", 20, { 0x02, 0x4A, 0x30, 0x31, 0x30, 0x37, 0x52, 0x30, 0x30, 0x30, 0x30, 0x30, 0x38, 0x30, 0x39, 0x2B, 0x30, 0x30, 0x30, 0x03 } },
    { "J_RSP_BLOCKED", 20, { 0x02, 0x4A, 0x30, 0x34, 0x30, 0x37, 0x42, 0x30, 0x30, 0x30, 0x30, 0x30, 0x38, 0x30, 0x39, 0x2B, 0x30, 0x30, 0x33, 0x03 } },
    { "J_RSP_REFUSE_RUNNING", 20, { 0x02, 0x4A, 0x30, 0x31, 0x30, 0x37, 0x4E, 0x31, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x2B, 0x30, 0x30, 0x43, 0x03 } },
    { "M_PR_11_1", 21, { 0x02, 0x4D, 0x30, 0x31, 0x30, 0x37, 0x50, 0x52, 0x30, 0x32, 0x30, 0x42, 0x30, 0x31, 0x46, 0x35, 0x42, 0x36, 0x20, 0x46, 0x03 } },
    { "M_Pr_30", 21, { 0x02, 0x4D, 0x30, 0x31, 0x30, 0x37, 0x50, 0x72, 0x30, 0x32, 0x30, 0x30, 0x31, 0x45, 0x32, 0x30, 0x30, 0x41, 0x20, 0x32, 0x03 } },
    { "M_PW_1_50", 23, { 0x02, 0x4D, 0x30, 0x32, 0x30, 0x37, 0x50, 0x57, 0x30, 0x33, 0x30, 0x31, 0x30, 0x30, 0x33, 0x32, 0x41, 0x39, 0x39, 0x32, 0x20, 0x42, 0x03 } },
    { "M_Pw_OK_50", 23, { 0x02, 0x4D, 0x30, 0x32, 0x30, 0x37, 0x50, 0x77, 0x30, 0x33, 0x30, 0x30, 0x30, 0x30, 0x33, 0x32, 0x41, 0x34, 0x33, 0x46, 0x20, 0x33, 0x03 } },
};

static const agv_vec_t *agv_vec(const char *name)
{
    for (size_t i = 0; i < sizeof(k_agv) / sizeof(k_agv[0]); i++) {
        if (strcmp(k_agv[i].name, name) == 0) return &k_agv[i];
    }
    return NULL;
}

static bool agv_match(const char *name, char type, char msg)
{
    const agv_vec_t *v = agv_vec(name);
    return v && bu_agv_reply_match(v->b, v->n, type, msg);
}

static void test_agv(void)
{
    // 정본 벡터 본문(STX · ETX 제외)은 모두 통과
    for (size_t i = 0; i < sizeof(k_agv) / sizeof(k_agv[0]); i++) {
        const agv_vec_t *v = &k_agv[i];
        CHECK(v->b[0] == 0x02 && v->b[v->n - 1] == 0x03);
        CHECK(bu_agv_body_check((const char *)v->b + 1, v->n - 2) == BU_AGV_OK);
    }

    // 종류: J · M 만 (ACS E W A N C · 빈 본문 차단)
    CHECK(bu_agv_body_check("E01070000000000000", 18) == BU_AGV_E_TYPE);
    CHECK(bu_agv_body_check("W01070000000000000", 18) == BU_AGV_E_TYPE);
    CHECK(bu_agv_body_check("j0107E000000000270", 18) == BU_AGV_E_TYPE);
    CHECK(bu_agv_body_check("", 0) == BU_AGV_E_TYPE);
    // 인쇄 문자 아님 (STX · ETX · 줄바꿈 끼움 차단)
    CHECK(bu_agv_body_check("J0107E0000\x03" "0000270", 18) == BU_AGV_E_TYPE);
    CHECK(bu_agv_body_check("J0107E0000\n0000270", 18) == BU_AGV_E_TYPE);
    CHECK(bu_agv_body_check("M0107ID00\x80" "ABC D", 15) == BU_AGV_E_TYPE);

    // 길이: J 18 고정, M 15~79
    CHECK(bu_agv_body_check("J0107E00000000027", 17) == BU_AGV_E_LEN);
    CHECK(bu_agv_body_check("J0107E0000000002700", 19) == BU_AGV_E_LEN);
    CHECK(bu_agv_body_check("M0107ID001234 5", 15) == BU_AGV_OK);         // 페이로드 없는 ID · ST
    CHECK(bu_agv_body_check("M0107ID00123 5", 14) == BU_AGV_E_LEN);
    char m[81];
    memset(m, '0', sizeof(m));
    m[0] = 'M';
    CHECK(bu_agv_body_check(m, 79) == BU_AGV_OK);
    CHECK(bu_agv_body_check(m, 80) == BU_AGV_E_LEN);

    // 응답 짝: 같은 종류 + 같은 MsgID
    CHECK(agv_match("J_RSP_RUN_75", 'J', '2'));            // J_REQ_DRIVE_50_50 의 짝
    CHECK(agv_match("J_RSP_ENTER_OK", 'J', '1'));          // J_REQ_ENTER 의 짝
    CHECK(agv_match("J_RSP_BLOCKED", 'J', '4'));
    CHECK(!agv_match("J_RSP_ENTER_OK", 'J', '2'));         // MsgID 다름 = 늦은 응답
    CHECK(!agv_match("J_RSP_RUN_75", 'M', '2'));           // 종류 다름
    CHECK(agv_match("M_Pr_30", 'M', '1'));                 // M_PR_11_1 의 짝
    CHECK(agv_match("M_Pw_OK_50", 'M', '2'));              // M_PW_1_50 의 짝
    CHECK(!agv_match("M_Pw_OK_50", 'M', '1'));
    CHECK(!agv_match("M_Pw_OK_50", 'J', '2'));
    const agv_vec_t *r = agv_vec("J_RSP_RUN_75");
    CHECK(r && !bu_agv_reply_match(r->b, r->n - 1, 'J', '2'));            // ETX 없음
    CHECK(r && !bu_agv_reply_match(r->b + 1, r->n - 1, 'J', '2'));        // STX 없음
    CHECK(r && !bu_agv_reply_match(r->b, 3, 'J', '2'));
}

// 서버발 J 차단 (BR-12, FT-22): J 프레임 있으면 true, M · 그 밖은 통과
static void test_server_j(void)
{
    for (size_t i = 0; i < sizeof(k_agv) / sizeof(k_agv[0]); i++) {
        const agv_vec_t *v = &k_agv[i];
        CHECK(bu_agv_has_j(v->b, v->n) == (v->b[1] == 'J'));      // J 벡터 10건 차단, M 4건 통과
    }
    const uint8_t w[] = { 0x02, 'W', '0', '1', '0', '7', 0x03 };   // ACS 프레임은 통과
    CHECK(!bu_agv_has_j(w, sizeof(w)));
    const agv_vec_t *j = agv_vec("J_REQ_DRIVE_50_50"), *m = agv_vec("M_Pr_30");
    uint8_t two[64];
    memcpy(two, w, sizeof(w));
    memcpy(two + sizeof(w), j->b, j->n);                            // 뒤에 J 가 붙은 묶음도 차단
    CHECK(bu_agv_has_j(two, sizeof(w) + j->n));
    memcpy(two + sizeof(w), m->b, m->n);
    CHECK(!bu_agv_has_j(two, sizeof(w) + m->n));
    const uint8_t noj[] = { 'J', 0x02 };                            // STX 뒤가 아닌 J, 끝의 STX
    CHECK(!bu_agv_has_j(noj, sizeof(noj)));
    CHECK(!bu_agv_has_j(NULL, 0));
}

// 패킷 사이로 나뉜 STX | J 도 차단 (BR-12): 직전 페이로드 끝이 STX 면 다음 페이로드 첫 'J' 차단
static void test_server_j_split(void)
{
    const agv_vec_t *j = agv_vec("J_REQ_DRIVE_50_50"), *m = agv_vec("M_Pr_30");
    const uint8_t stx[] = { 0x02 };
    const uint8_t w_stx[] = { 0x02, 'W', '0', '1', '0', '7', 0x03, 0x02 };
    bool tail = false;
    CHECK(!bu_agv_down_block(&tail, stx, sizeof(stx)) && tail);              // 단독 STX 통과, 상태 기억
    CHECK(bu_agv_down_block(&tail, j->b + 1, j->n - 1) && !tail);           // J 본문 차단
    tail = false;
    CHECK(!bu_agv_down_block(&tail, w_stx, sizeof(w_stx)) && tail);          // ...ETX STX 통과
    CHECK(bu_agv_down_block(&tail, j->b + 1, j->n - 1));                    // J 본문 차단
    tail = false;
    CHECK(!bu_agv_down_block(&tail, stx, sizeof(stx)));
    CHECK(!bu_agv_down_block(&tail, NULL, 0) && tail);                       // 빈 페이로드 = 상태 유지
    CHECK(!bu_agv_down_block(&tail, m->b + 1, m->n - 1) && !tail);          // STX 뒤 M 본문 통과
    CHECK(!bu_agv_down_block(&tail, j->b + 1, j->n - 1));                   // 앞이 STX 아니면 'J' 시작 통과
    CHECK(bu_agv_down_block(&tail, j->b, j->n) && !tail);                   // 통째 J 차단
    const uint8_t j_stx[] = { 0x02, 'J', 0x02 };
    CHECK(bu_agv_down_block(&tail, j_stx, sizeof(j_stx)) && tail);           // 차단해도 끝 STX 기억
}

// 서버발 M 튜닝(TA · TK) 차단 (BR-15, FT-52): 프레임 STX 'M' PAN MSG AGV(2) CMD(2), 다른 M · J 는 이 함수에서 통과
static void test_server_tune(void)
{
    const uint8_t ta[] = { 0x02, 'M', '0', '1', '0', '7', 'T', 'A', '0', '0', 0x03 };
    const uint8_t tk[] = { 0x02, 'M', '0', '1', '0', '7', 'T', 'K', '0', '0', 0x03 };
    const uint8_t tx[] = { 0x02, 'M', '0', '1', '0', '7', 'T', 'X', '0', '0', 0x03 };   // TX 등 다른 T 는 통과
    const uint8_t ta_l[] = { 0x02, 'M', '0', '1', '0', '7', 't', 'a', '0', '0', 0x03 };  // 소문자(응답 꼴) 통과
    const uint8_t pr[] = { 0x02, 'M', '0', '1', '0', '7', 'P', 'R', 0x03 };
    const uint8_t jta[] = { 0x02, 'J', '0', '1', '0', '7', 'T', 'A', 0x03 };            // 'M' 아님 = 통과
    bu_tune_t st = { 0 };
    CHECK(bu_agv_tune_block(&st, ta, sizeof(ta)));
    CHECK(bu_agv_tune_block(&st, tk, sizeof(tk)));
    CHECK(!bu_agv_tune_block(&st, tx, sizeof(tx)));
    CHECK(!bu_agv_tune_block(&st, ta_l, sizeof(ta_l)));
    CHECK(!bu_agv_tune_block(&st, pr, sizeof(pr)));
    CHECK(!bu_agv_tune_block(&st, jta, sizeof(jta)));
    for (size_t i = 0; i < sizeof(k_agv) / sizeof(k_agv[0]); i++) {                      // 정본 M 벡터(PR PW ID Pr...) 통과
        CHECK(!bu_agv_tune_block(&st, k_agv[i].b, k_agv[i].n));
    }
    uint8_t two[32];                                                                     // 묶음: 앞 프레임 통과, 뒤 TA
    memcpy(two, pr, sizeof(pr));
    memcpy(two + sizeof(pr), ta, sizeof(ta));
    CHECK(bu_agv_tune_block(&st, two, sizeof(pr) + sizeof(ta)));
    // 모든 분할 위치(1 바이트씩 포함)에서 CMD 가 끝나는 패킷만 차단
    for (size_t cut = 1; cut < sizeof(ta); cut++) {
        bu_tune_t s = { 0 };
        CHECK(!bu_agv_tune_block(&s, ta, cut) || cut >= 8);
        CHECK(bu_agv_tune_block(&s, ta + cut, sizeof(ta) - cut) || cut >= 8);
    }
    bu_tune_t s1 = { 0 };
    bool hit = false;
    for (size_t i = 0; i < sizeof(tk); i++) hit |= bu_agv_tune_block(&s1, tk + i, 1);   // 1 바이트씩
    CHECK(hit);
    hit = false;
    for (size_t i = 0; i < sizeof(tx); i++) hit |= bu_agv_tune_block(&s1, tx + i, 1);
    CHECK(!hit);
    CHECK(!bu_agv_tune_block(&s1, NULL, 0));
    bu_tune_t s2 = { 0 };                                                               // 잘린 프레임 뒤 새 STX 로 재동기
    CHECK(!bu_agv_tune_block(&s2, ta, 5));
    CHECK(bu_agv_tune_block(&s2, ta, sizeof(ta)));
}

int main(void)
{
    test_agv();
    test_server_j();
    test_server_j_split();
    test_server_tune();
    test_json_i64();
    test_time_solve();
    test_hb_ms();
    test_parse_ipv4();
    test_url_host();
    test_login_guard();
    test_base64();
    DONE("test_bridge_util");
}
