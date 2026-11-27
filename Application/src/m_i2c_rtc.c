/*
 * nrfx RTC 직접 제어 + 5-frame Bresenham drift 보정 (architecture.md §2.3).
 *
 * NCS v3.4.0 / nrfx API(>=4.1.0) 기준으로 컴파일 검증 완료 (2026-09-14, nrf52840dk 빌드).
 * PoC v1(nRF52832) 실기 디버깅(J-Link Commander로 MemManage/Spurious IRQ ESF 직접
 * 캡처, 2026-09-14)으로 아래 두 버그를 찾아 수정함 — 두 번째 수정 후 재부팅 검증 진행 중:
 *   1) NRFX_RTC_INSTANCE(2) → NRFX_RTC_INSTANCE(NRF_RTC2) (포인터 캐스팅 버그, 확인됨)
 *   2) RTC2 IRQ(36)를 IRQ_CONNECT하지 않아 실제 인터럽트 발생 시 Spurious IRQ로 크래시
 *      → 아래 IRQ_CONNECT/irq_enable 추가로 수정 (검증 대기 중).
 *
 * TODO(open-item): 실제 RTC 인스턴스 번호는 보드 확정 후 재확인한다.
 * RTC0/RTC1은 Zephyr 커널 틱과 충돌할 수 있어 RTC2를 기본값으로 둔다.
 * TODO(open-item): IRQ 우선순위(4, 아래)는 임시값 — Rev1 오실로스코프 지터 실측 후
 * 태스크 우선순위 체계와 함께 재검토한다.
 */
#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <nrfx_rtc.h>
#include "m_i2c_rtc.h"
#include "config_app.h"

/* RTC2 IRQ 번호. nrf52832.dtsi / nrf52840.dtsi 둘 다 36으로 확인됨.
 * devicetree의 rtc2 노드는 status="disabled"라 DT_IRQN을 쓰지 않고 리터럴로 둔다
 * (이 모듈은 Zephyr 드라이버 모델을 거치지 않고 nrfx를 직접 쓰는 설계, architecture.md §2.3).
 */
#define I2C_RTC2_IRQN         36
#define I2C_RTC2_IRQ_PRIORITY 4

K_SEM_DEFINE(sem_i2c_ready, 0, 1);

/* nrfx API >= 4.1.0: NRFX_RTC_INSTANCE()는 인스턴스 "번호"가 아니라 레지스터 베이스
 * 매크로(NRF_RTC2)를 받는다. 정수 2를 그대로 넘기면 (NRF_RTC_Type*)2로 캐스팅되어
 * 주소 0x2를 RTC 레지스터처럼 접근하게 되고, nrfx_rtc_init()의 PRESCALER 쓰기에서
 * MemManage 폴트가 난다 (2026-09-14 실기 디버깅으로 확인, k_sys_fatal_error_handler
 * ESF: pc=nrfy_rtc_periph_configure, 원인 reason=K_ERR_ARM_MEM 계열).
 */
static nrfx_rtc_t s_rtc = NRFX_RTC_INSTANCE(NRF_RTC2);

/* 5-frame 주기 중 몇 번째 프레임인지 (0..RTC_BRESENHAM_FRAME_PERIOD-1) */
static uint8_t s_bresenham_frame_index;

/* 마지막으로 설정한 CC 값 (하드웨어 readback API가 없어 소프트웨어로 추적) */
static uint32_t s_last_cc;

static uint16_t next_cc_delta(void)
{
	uint16_t delta;

	/* 100ms의 정확한 tick 수는 32768/10 = 3276.8 — 소수부 0.8이므로 5프레임 중
	 * 80%(4회)는 올림(3277), 20%(1회)는 버림(3276)이어야 평균이 정확히 3276.8이 된다.
	 * 합계 = 4*3277 + 3276 = 16384 tick = 정확히 500ms(32768Hz의 절반).
	 * (2026-09-15 코드 리뷰로 발견/수정: 이전엔 이 비율이 반대(1×HIGH+4×LOW=16381,
	 * 500ms보다 3 tick=91.55us 부족 → 약 183ppm 만큼 시간이 빠르게 누적되는 버그였음)
	 */
	if (s_bresenham_frame_index == 0) {
		delta = RTC_TICK_TARGET_100MS_LOW;
	} else {
		delta = RTC_TICK_TARGET_100MS_HIGH;
	}

	s_bresenham_frame_index++;
	if (s_bresenham_frame_index >= RTC_BRESENHAM_FRAME_PERIOD) {
		s_bresenham_frame_index = 0;
	}

	return delta;
}

/* ISR context. 허용 항목만 수행: 다음 CC 설정 + semaphore give (codingstandard.md §3).
 * BLE notify/로그/flash/I2C/malloc 절대 금지. 샘플 타임스탬프는 v1.0.1부터 I2C Task가
 * 공유 tick(m_ctrl_get_shared_tick_ms())으로 직접 찍는다.
 */
static void rtc_handler(nrf_rtc_event_t event_type, void *p_context)
{
	ARG_UNUSED(p_context);

	if (event_type != NRF_RTC_EVENT_COMPARE_0) {
		return;
	}

	/* 1) 다음 CC 값 재설정 (Bresenham 보정, tick 단위) */
	s_last_cc = (s_last_cc + next_cc_delta()) & 0xFFFFFFUL; /* RTC counter는 24-bit */
	nrfx_rtc_cc_set(&s_rtc, 0, s_last_cc, true);

	/* 2) semaphore give만 — I2C Task를 깨운다. 그 이상은 절대 하지 않는다. */
	k_sem_give(&sem_i2c_ready);
}

/* nrfx는 Zephyr 정적 벡터테이블을 모르는 vendor HAL이라, RTC 활성화 시 CMSIS
 * NVIC_EnableIRQ()를 직접 호출한다 — 그런데 이 IRQ 번호에 Zephyr ISR이 연결돼
 * 있지 않으면(IRQ_CONNECT 누락) 실제 인터럽트 발생 시 기본 spurious 핸들러로
 * 빠져 k_fatal_error(K_ERR_SPURIOUS_IRQ)로 크래시한다. 그래서 nrfx_rtc_init()보다
 * 먼저 이 벡터를 등록해둬야 한다.
 */
static void rtc2_isr_wrapper(const void *arg)
{
	ARG_UNUSED(arg);
	nrfx_rtc_irq_handler(&s_rtc);
}

module_err_t m_i2c_rtc_init(void)
{
	int err;
	nrfx_rtc_config_t config = NRFX_RTC_DEFAULT_CONFIG;

	config.prescaler = 0; /* LFCLK 32.768kHz 그대로 사용 */

	s_bresenham_frame_index = 0;
	s_last_cc = RTC_TICK_TARGET_100MS_HIGH;

	IRQ_CONNECT(I2C_RTC2_IRQN, I2C_RTC2_IRQ_PRIORITY, rtc2_isr_wrapper, NULL, 0);
	irq_enable(I2C_RTC2_IRQN);

	err = nrfx_rtc_init(&s_rtc, &config, rtc_handler);
	if (err != 0) {
		return MODULE_ERR_NOT_INITIALIZED;
	}

	nrfx_rtc_cc_set(&s_rtc, 0, s_last_cc, true);

	return MODULE_ERR_OK;
}

module_err_t m_i2c_rtc_start(void)
{
	nrfx_rtc_counter_clear(&s_rtc);
	nrfx_rtc_enable(&s_rtc);
	return MODULE_ERR_OK;
}

/* 앱 연동 직후 100ms 그리드를 공유 tick에 맞추기 위한 재시작(v1.0.1). 카운터를 0부터
 * 다시 세고 Bresenham 주기도 처음부터 시작한다. 재시작 순간 ISR이 끼어들면 s_last_cc/
 * s_bresenham_frame_index가 섞이므로 RTC2 IRQ를 막고 처리한다. 재시작 전에 쌓인 sem
 * 신호는 옛 그리드 기준이라 비운다.
 */
module_err_t m_i2c_rtc_restart(uint32_t first_delay_ticks)
{
	if (first_delay_ticks < RTC_RESTART_MIN_DELAY_TICKS) {
		first_delay_ticks = RTC_RESTART_MIN_DELAY_TICKS;
	}

	irq_disable(I2C_RTC2_IRQN);

	nrfx_rtc_disable(&s_rtc);
	(void)nrfx_rtc_cc_disable(&s_rtc, 0);
	nrfx_rtc_counter_clear(&s_rtc);

	s_bresenham_frame_index = 0;
	s_last_cc = first_delay_ticks & 0xFFFFFFUL;
	nrfx_rtc_cc_set(&s_rtc, 0, s_last_cc, true);

	k_sem_reset(&sem_i2c_ready);
	nrfx_rtc_enable(&s_rtc);

	irq_enable(I2C_RTC2_IRQN);

	return MODULE_ERR_OK;
}
