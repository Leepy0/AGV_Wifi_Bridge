#pragma once
// agv 통과 명령 (BR-11): 현장 연결(BLE · USB 콘솔)에서 받은 J · M 프레임 본문을 메인보드로 보내고 짝 응답을 기다림
//  agv <본문>  →  R <응답 본문> | E timeout | E busy | E type | E len | E txfull   (줄바꿈으로 끝남)
//  UDP 경로 거부(E local_only)는 cmd_exec 가 처리
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

// 세마포어 생성. uart_bridge_start 전에 한 번
void   agv_pass_init(void);
// 검사 → STX · ETX 부착 → 메인보드 송신 → 응답 대기(J 100 ms, M 400 ms). 최대 400 ms 블로킹
size_t agv_pass_exec(const char *body, char *out, size_t cap);
// 서버발 J 폐기 1건 기록 (BR-12, net_bridge 가 호출)
void   agv_pass_count_server_j(void);
// stat json 의 "agv" 객체 한 개 (BR-14): tx 송신 · rx 응답 · to 시간 초과 · jd 서버발 J 폐기
//  - lat/latmax = BLE 수신 → UART 송신(uart_write_bytes 직후) 지연(us, BR-13). J 만, USB 콘솔 경로 제외
size_t agv_pass_json(char *buf, size_t cap);
// 다음 agv_pass_exec 의 지연 시작 시각 표시 (BLE 줄 수신 시각). 같은 태스크의 다음 호출에만 적용
void   agv_pass_mark_rx(int64_t rx_us);
// 메인보드 UART 송신 직후 (main_tx_task). STX+'J' 프레임이면 지연 기록
void   agv_pass_tx_done(const uint8_t *f, size_t len);
// 메인보드 수신 프레임 관찰 (on_main_frame). J · M 이면 true = 서버 전달 제외. 기다리던 짝이면 대기 해제, 늦은 응답은 폐기
bool   agv_pass_observe(const uint8_t *frame, size_t len);
