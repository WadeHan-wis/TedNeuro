#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <stdbool.h>
#include <string.h>
#include "m_i2c.h"
#include "m_ble.h"
#include "m_i2c_rtc.h"
#include "m_i2c_ring_buffer.h"
#include "m_i2c_led.h"
#include "m_i2c_as7341.h"
#include "m_ctrl.h"
#include "nirs_sample.h"
#include "config_app.h"

LOG_MODULE_REGISTER(m_i2c, LOG_LEVEL_INF);

static uint32_t s_seq_num;

/* [v1.0.8] 센서별 gain(예전 s_fixed_gain 공용 9). NIR_SENSOR_1=D1, NIR_SENSOR_2=D2(DATA1). */
BUILD_ASSERT(AS7341_GAIN_NIR1 >= 1 && AS7341_GAIN_NIR1 <= 10 && AS7341_GAIN_NIR2 >= 1 &&
		     AS7341_GAIN_NIR2 <= 10,
	     "AS7341 AGAIN code must be 1..10 (1x..512x)");
static const uint8_t s_sensor_gain[NIR_SENSOR_COUNT] = {AS7341_GAIN_NIR1, AS7341_GAIN_NIR2};

/* [v1.0.8] 설정 레지스터가 바뀌어 있어 재초기화한 횟수(센서 조용한 리셋 추정, 로그용) */
static uint32_t s_config_restore_count[NIR_SENSOR_COUNT];
static uint16_t s_integration_ms; /* [v1.0.5] ms 단위(= CONFIG active, 클램프 후) */

/* Sensor fault recovery(2026-09-28) — 센서별 연속 I2C 실패 횟수. 성공하면 0으로 리셋. */
static uint8_t s_i2c_fault_streak[NIR_SENSOR_COUNT];

/* Ambient light 제거(dark-frame subtraction, 2026-09-28) — lit push 횟수를 세다가
 * DARK_FRAME_LIT_INTERVAL마다 다크 프레임 1개를 추가로 push한다(config_app.h 참고). */
static uint16_t s_dark_frame_tick_counter;

/* NIR1(&i2c1)/NIR2(&i2c0) — pinmap.md §3, 각각 독립 I2C 버스에 실장된 AS7341 2개. */
static m_i2c_as7341_dev_t s_as7341[NIR_SENSOR_COUNT];

/* [버그 수정, 2026-09-29] 부팅 시 센서별 초기화 성공 여부 — 하나라도 실패하면 true인
 * 센서로만 계속 진행한다(둘 다 실패해야 진짜 치명적). 실기로 확인된 문제: 기존에는
 * i2c_init()이 두 센서 중 하나라도 init 실패하면 즉시 포기하고 m_i2c_task_entry()가
 * k_sleep(K_FOREVER)로 잠들어버려, watchdog이 4초마다 SoC를 리셋하는 게 무한 반복됐다
 * (R3/R4 풀업 제거로 NIR1 WHOAMI 실패 재현, RTT 로그로 확인). 이제는 실패한 센서만
 * 배제하고 나머지 센서로 계속 측정 — Acquisition/BLE 독립성·"센서 하나 죽어도 계속
 * 측정"이라는 런타임 fault recovery(recover_as7341_or_escalate())와 동일한 철학을
 * 부팅 시점에도 적용한다. TODO(open-item): 배제된 센서를 런타임 중 주기적으로
 * 재프로브하는 로직은 아직 없음(재부팅해야 복구 시도) — 필요해지면 추가.
 */
static bool s_as7341_ready[NIR_SENSOR_COUNT];

/*
 * LED 상태 시나리오 (요청사항 그대로):
 *   1) 디바이스 On  → BLE 연동 대기 표시: 640nm LED만 20%로 1초 주기(0.5 s ON / 0.5 s OFF)
 *      점멸(v1.0.3, 기존 3개 순차 점등 대체). 디바이스 Off는 SW1이
 *      하드웨어적으로 전원을 끊어 LED도 자동 소등되므로 별도 코드 경로 없음
 *      (pinmap.md §6 / config_app.h 참고)
 *   2) BLE 연동 성공 → 바로 정상 측정 시퀀스(파장별 PWM 스트로빙, source-detector 30mm
 *      기준 광학 설계, architecture.md §5)로 전환 (v1.0.3, 연결 직후 10회 점멸 제거)
 *
 * AS7341 측정 정확도를 위해 LED는 이 태스크(m_i2c)만 구동한다. BLE 연결 여부는
 * m_ble가 CTRL을 거쳐 전달한다(m_ctrl_is_ble_connected()) — Acquisition/BLE 태스크를
 * 직접 결합하지 않기 위함(architecture.md §2.2).
 */
typedef enum {
	I2C_LED_MODE_DEVICE_ON = 0, /* 디바이스 On, BLE 미연결 — 640nm 1초 주기 점멸 */
	I2C_LED_MODE_ACQUISITION,    /* 정상 측정 시퀀스 */
	/* Safety 인증 대응(2026-09-17, architecture.md §11 항목6-[3]): 장시간 BLE 미연결
	 * 저전력 대기모드. ACQUISITION 중 연결이 끊겨도 BLE_DISCONNECT_STANDBY_TIMEOUT_MS
	 * 동안은 계속 측정+버퍼링하다가(로컬 버퍼링 지속), 그 이상 끊겨 있으면 이 모드로
	 * 전환해서 측정을 멈추고(발열/전력 절감) 짧은 점멸로 대기 상태를 표시한다.
	 */
	I2C_LED_MODE_STANDBY,
} i2c_led_mode_t;

static i2c_led_mode_t s_led_mode;

/* ACQUISITION 중 연결이 끊긴 시각(k_uptime ms) — [v1.0.6] 루프 횟수 대신 실제 경과 시간으로 grace를
 * 잰다(config_app.h BLE_DISCONNECT_STANDBY_TIMEOUT_MS 참고). 연결되면 해제. */
static bool s_disconnected;
static uint32_t s_disconnect_start_ms;
static uint32_t s_standby_blink_tick_count;

static uint8_t s_device_on_tick_count;

/* BLE AS7341_CONFIG로 설정 가능한 파장별 LED duty (permille). 기본값은 "매뉴얼 조합"
 * 250/500/750‰(=25/50/75%, 640/680/980nm) — 2026-09-28 3박 실측 비교 끝에 고정
 * 운용값으로 확정된 것과 동일(architecture.md §11 항목5 7차 결정). 앱이 CONFIG를
 * 한 번도 안 보내도 확정값 그대로 측정되게 하기 위해 2026-09-29 기존 placeholder
 * (500‰=50/50/50%)에서 변경 — CONFIG write가 들어오면 apply_pending_ble_config()가
 * 그대로 덮어쓴다. */
static uint16_t s_led_duty_permille[NIRS_WAVELENGTH_COUNT] = {250, 500, 750};

/* [v1.0.6] 측정 시점 스케줄 — RTC 100ms tick 주기 자체는 그대로 두고(§2.3 Bresenham 보정 대상과
 * 분리), 측정 시작만 공유 tick(ms) 기준 s_meas_period_ms 배수에 맞춘다. tick에 깨어났을 때 다음
 * 측정 시각이 다음 tick 전이면 그 시각까지 k_sleep한 뒤 측정한다 — 그래서 주기를 100ms 배수가
 * 아닌 값(예: 250ms)으로도 쓸 수 있다(예전 tick 카운터 게이팅은 100ms 단위 반올림이었다).
 * 측정이 주기보다 조금 길어져 시각을 지나쳤으면 다음 tick에서 바로 측정해 그리드로 돌아오고,
 * 주기 이상 밀렸으면 다음 배수로 다시 맞춘다. */
#if TEST_FIXED_TIMING
BUILD_ASSERT(MEAS_TIMING_IS_VALID(TEST_FIXED_PERIOD_MS, TEST_FIXED_INTEGRATION_MS),
	     "TEST_FIXED_PERIOD_MS must exceed LIT_SLOTS_PER_CYCLE_MAX x (TEST_FIXED_INTEGRATION_MS + LIT_SLOT_OVERHEAD_MS) + MEAS_CYCLE_EXTRA_MS");
static uint32_t s_meas_period_ms = TEST_FIXED_PERIOD_MS;
#else
BUILD_ASSERT(MEAS_TIMING_IS_VALID(MEAS_DEFAULT_PERIOD_MS, MEAS_DEFAULT_INTEGRATION_MS),
	     "MEAS_DEFAULT_PERIOD_MS must exceed LIT_SLOTS_PER_CYCLE_MAX x (MEAS_DEFAULT_INTEGRATION_MS + LIT_SLOT_OVERHEAD_MS) + MEAS_CYCLE_EXTRA_MS");
static uint32_t s_meas_period_ms = MEAS_DEFAULT_PERIOD_MS;
#endif

/* [v1.0.7] dark 슬롯을 시간 부족으로 미룬 횟수(로그용) */
static uint32_t s_dark_deferred_count;
static uint32_t s_next_meas_ms;


/* 이번 BLE 연결에서 100ms 그리드를 공유 tick에 이미 맞췄는지(v1.0.1). 연결 후 첫 CONFIG
 * (=연동)에서만 RTC를 재시작하고, 같은 연결 안의 재싱크는 lit 간격을 흔들지 않도록
 * 그리드를 건드리지 않는다. 연결이 끊기면 false로 돌아간다. */
static bool s_grid_aligned;

/* now_ms 이후(같으면 그 시각) 첫 측정 주기 배수 — 측정 시작을 공유 tick의 주기 배수(예: 0, 250,
 * 500ms)에 맞추는 데 쓴다. */
static uint32_t next_meas_boundary(uint32_t now_ms)
{
	return ((now_ms + s_meas_period_ms - 1U) / s_meas_period_ms) * s_meas_period_ms;
}

/* 연결 후 첫 CONFIG에서 호출 — 다음 RTC tick이 공유 tick의 다음 100ms 배수에 오도록 그리드를
 * 재시작하고, 다음 측정 시각을 그 뒤의 첫 주기 배수로 잡는다. */
static void align_grid_to_shared_tick(void)
{
	uint32_t tick_ms = 1000U / SAMPLE_RATE_HZ;
	uint32_t now_ms = m_ctrl_get_shared_tick_ms();
	uint32_t wait_ms = tick_ms - (now_ms % tick_ms);

	m_i2c_rtc_restart((wait_ms * RTC_LFCLK_HZ + 500U) / 1000U);
	s_next_meas_ms = next_meas_boundary(now_ms + wait_ms);
}

/* RTC tick마다(모드 무관) 호출 — BLE로부터 새 AS7341_CONFIG가 도착했으면 적용한다.
 * Acquisition↔BLE 직접 결합 금지 원칙에 따라 m_ctrl을 경유해서만 받는다
 * (m_ctrl.h/m_ble_proto.h 상단 주석 참고, 2026-09-15).
 * true = 그리드를 재시작했음 — 이번 tick은 옛 그리드 시점이라 호출부가 측정을 건너뛴다.
 */
static bool apply_pending_ble_config(void)
{
	uint8_t config[CTRL_AS7341_CONFIG_LEN];

	if (!m_ctrl_take_as7341_config(config)) {
		return false;
	}

	/* [v1.0.5] 주기 시작마다 640 → 680 → 980 슬롯을 이어서 측정하고(lit 3개마다 dark 슬롯 추가),
	 * 남는 시간은 쉰다. cycle(offset 4-5) = 측정 주기(ms, 하한 MEAS_PERIOD_MIN_MS), active(offset 6-7)
	 * = 슬롯 1개의 적분 시간(ms). config[0](integration, 20ms 단위)은 쓰지 않는다. TEST_FIXED_TIMING이면
	 * cycle/active 대신 고정값을 쓴다(config_app.h). sync_tick_ms(offset 8-11)는 m_ble_proto.c가
	 * 수신 즉시 m_ctrl에 반영하므로 여기서는 쓰지 않는다.
	 * [v1.0.7] 잘라서 적용하지 않는다 — m_ble_proto.c가 범위를 벗어난 측정 설정을 버리고 직전 유효값을
	 * 넘기므로 여기 오는 값은 유효해야 한다. 그래도 아니면(방어) LED·주기·적분 모두 이전 값을 유지한다. */
#if TEST_FIXED_TIMING
	uint32_t period_ms = TEST_FIXED_PERIOD_MS;
	uint32_t integ_ms = TEST_FIXED_INTEGRATION_MS;
#else
	uint32_t period_ms = sys_get_le16(&config[4]);
	uint32_t integ_ms = sys_get_le16(&config[6]);
#endif
	bool valid = MEAS_TIMING_IS_VALID(period_ms, integ_ms);

	for (int wl = 0; wl < NIRS_WAVELENGTH_COUNT; wl++) {
		if (config[1 + wl] > 100) {
			valid = false;
		}
	}

	/* [v1.0.1] 주기·적분이 그대로면(같은 연결 안의 재싱크) 측정 시각을 건드리지 않는다
	 * — 매 CONFIG마다 다시 잡으면 재싱크 순간 측정 간격이 흔들린다. */
	bool gate_changed = false;

	if (valid) {
		/* LED1~3 = offset 1~3, %값 (BLE_PROTOCOL_VERSION 5, m_ble_proto.h 참고). */
		for (int wl = 0; wl < NIRS_WAVELENGTH_COUNT; wl++) {
			s_led_duty_permille[wl] = (uint16_t)config[1 + wl] * 10U;
		}

		gate_changed = (period_ms != s_meas_period_ms) || (integ_ms != s_integration_ms);
		s_meas_period_ms = period_ms;
		s_integration_ms = (uint16_t)integ_ms;
		for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
			m_i2c_as7341_set_integration_time(&s_as7341[i], s_integration_ms);
		}
	} else {
		LOG_WRN("CONFIG 측정 설정 무효 — 적용 안 함(period=%ums active=%ums), 유지 period=%ums active=%ums",
			period_ms, integ_ms, s_meas_period_ms, s_integration_ms);
	}

	bool grid_restarted = false;

	if (!s_grid_aligned) {
		align_grid_to_shared_tick();
		s_grid_aligned = true;
		grid_restarted = true;
	} else if (gate_changed) {
		s_next_meas_ms =
			next_meas_boundary(m_ctrl_get_shared_tick_ms() + (1000U / SAMPLE_RATE_HZ));
	}

	LOG_INF("BLE config 적용: LED duty(permille)=%u/%u/%u period=%ums integration=%ums fixed=%d "
		"grid_restart=%d next_meas=%u",
		s_led_duty_permille[0], s_led_duty_permille[1], s_led_duty_permille[2],
		s_meas_period_ms, s_integration_ms, TEST_FIXED_TIMING, grid_restarted, s_next_meas_ms);

	return grid_restarted;
}

#if !NIRS_LED_SIMULTANEOUS
#define SEQ_AZ_ALL_SENSORS BIT_MASK(NIR_SENSOR_COUNT)
static void seq_manual_auto_zero(uint32_t sensor_mask);
#endif

/* main()에서 호출하지 않는다 — m_i2c_task_entry() 진입 직후 태스크 컨텍스트에서
 * 1회 수행한다 (S2 task_i2c 관례: 드라이버 init은 생성된 task 안에서 진행).
 */
static module_err_t i2c_init(void)
{
	module_err_t err;

	s_seq_num = 0;

	m_i2c_ring_buffer_init();

	err = m_i2c_rtc_init();
	if (err != MODULE_ERR_OK) {
		return err;
	}

	err = m_i2c_led_init();
	if (err != MODULE_ERR_OK) {
		return err;
	}

	/* [버그 수정, 2026-09-29] 두 센서를 서로 독립적으로 시도 — 한쪽이 실패해도 즉시
	 * return하지 않는다(위 s_as7341_ready 주석 참고). 둘 다 실패했을 때만 진짜 치명적. */
	const struct device *as7341_bus[NIR_SENSOR_COUNT] = {
		DEVICE_DT_GET(DT_NODELABEL(i2c1)),
		DEVICE_DT_GET(DT_NODELABEL(i2c0)),
	};
	int ready_count = 0;

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		module_err_t sensor_err = m_i2c_as7341_init(&s_as7341[i], as7341_bus[i]);

		s_as7341_ready[i] = (sensor_err == MODULE_ERR_OK);
		if (s_as7341_ready[i]) {
			ready_count++;
		} else {
			LOG_ERR("AS7341(%d) 부팅 초기화 실패 — 이 센서는 배제하고 계속 진행 (err=%d)",
				i, sensor_err);
		}
	}

	if (ready_count == 0) {
		/* 두 센서 다 실패 — 측정할 게 아무것도 없으므로 여기서만 기존처럼 전체 포기.
		 * (m_i2c_task_entry()가 error 보고 후 k_sleep(K_FOREVER)로 넘어감) */
		return MODULE_ERR_NOT_INITIALIZED;
	}

	/* [버그 수정, 2026-09-21] I2C bus stuck 재시도(m_i2c_as7341_init() 최대 3회)가 걸리면
	 * 이 지점까지도 시간이 늘어날 수 있어, 아래 블로킹 구간(버전 점멸) 진입 전에 한 번
	 * 더 alive를 보고해둔다 (watchdog stale 오탐 방지, 아래 점멸 루프 주석 참고). */
	m_ctrl_notify_alive(CTRL_ALIVE_I2C);

	/* architecture.md §4/§5: 초기 검증 단계에서는 gain/integration time 고정값 사용.
	 * gain=0(0.5x)/ATIME=0(2.78ms)으로는 실기에서 raw 값이 거의 0(노이즈 수준)이라
	 * 광학 반응 확인이 안 됨을 확인 — gain=9(256x)는 2026-09-15 실기 검증(83ms 적분시간
	 * 기준)에서 6채널 모두 안정적인 비영(非零) 값을 확인한 값이라 그대로 유지한다(레퍼런스
	 * 기본 CFG1 리셋값도 동일하게 9).
	 * 적분시간 기본값은 2026-09-21 "레퍼런스와 동일 세팅" 결정에 따라 _ref_fnirs_example의
	 * AS7341_DEFAULT_INTEGRATION_20MS(=20ms 목표, 실제 ATIME=99 고정+ASTEP=70 →
	 * 약 19.7ms)로 정정 — 기존 83ms 대비 짧아졌으므로, 이 값에서도 신호가 노이즈 수준으로
	 * 떨어지지 않는지 다음 실기 검증에서 재확인 필요(TODO open-item, architecture.md §11
	 * 항목5의 gain/ATIME 실측 캘리브레이션과 함께 처리).
	 */
	/* [v1.0.8] gain은 센서별(s_sensor_gain, config_app.h AS7341_GAIN_NIR1/2) — D2만 512x. */
#if TEST_FIXED_TIMING
	s_integration_ms = TEST_FIXED_INTEGRATION_MS;
#else
	s_integration_ms = MEAS_DEFAULT_INTEGRATION_MS; /* [v1.0.7] 예전 20 → 기본 주기와 짝이 맞는 값 */
#endif
	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (!s_as7341_ready[i]) {
			continue;
		}
		m_i2c_as7341_set_gain(&s_as7341[i], s_sensor_gain[i]);
		m_i2c_as7341_set_integration_time(&s_as7341[i], s_integration_ms);
#if !NIRS_LED_SIMULTANEOUS
		m_i2c_as7341_set_auto_zero(&s_as7341[i], 0); /* [v1.0.9] 순차: 주기당 수동 auto-zero로 대체 */
#endif
		LOG_INF("AS7341(%d) gain code=%u(%ux) integration=%ums", i, s_sensor_gain[i],
			1U << (s_sensor_gain[i] - 1U), s_integration_ms);
	}
#if !NIRS_LED_SIMULTANEOUS
	seq_manual_auto_zero(SEQ_AZ_ALL_SENSORS);
#endif
	LOG_INF("LED 점등 방식: %s, I2C %s", NIRS_LED_SIMULTANEOUS ? "동시(SIM)" : "순차(SEQ)",
		NIRS_LED_SIMULTANEOUS ? "100kHz" : "400kHz");

	/* RTC 시작(ticking)은 여기서 하지 않는다 — BLE bt_enable()이 끝난 뒤
	 * m_i2c_task_entry()에서 시작한다 (아래 sem_ble_init_done 관련 주석 참고).
	 */

	/* 부팅 버전 점멸 표시(config_app.h 상단 주석 참고) — SWD/RTT 없이 육안으로
	 * OTA 적용 여부를 확인하기 위한 정식 기능. K_MSEC 사용은 여기가 RTC tick 루프
	 * 시작 전(부팅 시퀀스 중) 1회뿐이라 문제 없음 — ISR이 아니라 일반 태스크
	 * 컨텍스트(m_i2c_task_entry → i2c_init).
	 */
	/* [버그 수정, 2026-09-21] 이 루프는 FW_VERSION_BOOT_BLINK_COUNT*2*FW_VERSION_BOOT_BLINK_MS
	 * 만큼 블로킹되는데, m_ctrl_notify_alive(CTRL_ALIVE_I2C)는 아래 RTC tick 메인루프에
	 * 들어가야만 호출된다 — watchdog은 CTRL 태스크 시작 즉시 무장되므로(m_ctrl.c
	 * watchdog_init()), 이 루프 시간이 watchdog 타임아웃(4000ms)을 넘어서면 아직 아무
	 * 문제도 없는데 watchdog 리셋이 걸린다(v0.1.13에서 실제 발생 확인, 당시엔 점멸
	 * 횟수가 PATCH에 비례해 계속 늘어나는 구조였음 — 2026-09-22 고정 횟수로 변경돼
	 * 이 위험 자체는 사라졌지만, 매 tick alive 신호는 방어적으로 유지한다). */
	for (int i = 0; i < FW_VERSION_BOOT_BLINK_COUNT; i++) {
		m_i2c_led_all_on(I2C_LED_INDICATOR_DUTY_PERMILLE);
		k_sleep(K_MSEC(FW_VERSION_BOOT_BLINK_MS));
		m_i2c_led_all_off();
		k_sleep(K_MSEC(FW_VERSION_BOOT_BLINK_MS));
		m_ctrl_notify_alive(CTRL_ALIVE_I2C);
	}

	/* 시나리오 1: 디바이스 On → 640nm 1초 주기 점멸 시작(켜진 상태부터) */
	s_led_mode = I2C_LED_MODE_DEVICE_ON;
	s_device_on_tick_count = 0;

#if TEMP_AS7341_READ_TEST
	/* TEMP(개발용): AS7341 채널 매핑 실측 검증 — BLE 연동 대기 없이 바로 측정 시퀀스로 진입 */
	s_led_mode = I2C_LED_MODE_ACQUISITION;
	m_i2c_led_all_off();
	return MODULE_ERR_OK;
#else
	m_i2c_led_all_off();
	return m_i2c_led_set_duty(NIRS_WAVELENGTH_640NM, I2C_LED_PAIRING_DUTY_PERMILLE);
#endif
}

/* Safety 인증 대응(2026-09-17, architecture.md §11 항목6-[4]): module_err.h에 이미
 * 정의돼 있었지만 지금까지 아무도 판정하지 않던 SATURATION/LOW_SIGNAL을 실제로 채운다.
 * I2C 통신 에러가 이미 있으면(호출부에서 status가 OK일 때만 호출) 그쪽을 우선한다.
 * TODO(open-item): 채널별/게인별 정확한 풀스케일 계산은 architecture.md §11의 gain/ATIME
 * 실측 캘리브레이션과 함께 재확정 — 지금은 보수적 고정 임계값(config_app.h) 사용.
 */
static module_err_t check_sensor_sanity(const nirs_sample_t *sample,
					 const bool hw_saturated[NIR_SENSOR_COUNT])
{
	/* 포화 판정(2026-09-28 정정) — 예전엔 raw count가 고정 임계값(AS7341_SATURATION_
	 * THRESHOLD=0xFFFF)을 넘는지로 소프트웨어에서 판정했는데, 이 임계값은 게인/적분
	 * 시간이 바뀌면 실제 풀스케일과 안 맞아 정확하지 않았다(TODO(open-item)였음). 이제는
	 * AS7341 STATUS2의 ASAT_ANALOG/ASAT_DIGITAL 비트(하드웨어가 게인/적분시간과 무관하게
	 * 직접 판정, m_i2c_as7341.c wait_data_ready() 참고)를 그대로 신뢰한다. */
	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (hw_saturated[i]) {
			return MODULE_ERR_SENSOR_SATURATION;
		}
	}

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		for (int wl = 0; wl < NIRS_WAVELENGTH_COUNT; wl++) {
			if (sample->raw[i][wl] < AS7341_LOW_SIGNAL_THRESHOLD) {
				return MODULE_ERR_SENSOR_LOW_SIGNAL;
			}
		}
	}

	return MODULE_ERR_OK;
}


/* AS7341 I2C 통신 실패(트리거/읽기 도중) 시 호출 — 즉시 CTRL에 보고해 안전상태로
 * 래치하지 않고, 먼저 재초기화(WHOAMI+SMUX 재구성, i2c_recover_bus 포함, m_i2c_as7341.c
 * m_i2c_as7341_init() 참고)로 자체 복구를 시도한다. 재초기화가 성공하면 이번 tick 샘플만
 * 유실 처리하고 다음 tick부터 정상 복귀 — 연속 실패가 I2C_FAULT_RECOVERY_MAX_ATTEMPTS회
 * 누적됐을 때만 진짜 하드웨어 고장으로 판단해 CTRL_STATE_DEGRADED로 에스컬레이션한다
 * (단일고장 안전상태 원칙은 유지하되, 복구 가능한 일시적 fault까지 영구 정지시키지는
 * 않는 것이 이번 항목의 목적, config_app.h I2C_FAULT_RECOVERY_MAX_ATTEMPTS 참고).
 */
static void recover_as7341_or_escalate(int sensor_idx, module_err_t err)
{
	module_err_t reinit_err =
		m_i2c_as7341_init(&s_as7341[sensor_idx], s_as7341[sensor_idx].i2c_dev);

	if (reinit_err == MODULE_ERR_OK) {
		/* init()은 gain/integration time을 모르므로(내부적으로 재설정 안 함) 현재
		 * 설정값을 다시 적용해야 다음 tick부터 정상 측정된다. */
		m_i2c_as7341_set_gain(&s_as7341[sensor_idx], s_sensor_gain[sensor_idx]);
		m_i2c_as7341_set_integration_time(&s_as7341[sensor_idx], s_integration_ms);
#if !NIRS_LED_SIMULTANEOUS
		/* [v1.0.9] 리셋되면 AZ_CONFIG가 255로 돌아가 슬롯마다(재트리거마다) auto-zero가 다시 붙는다 */
		m_i2c_as7341_set_auto_zero(&s_as7341[sensor_idx], 0);
		/* AZ_CONFIG 0이면 POR 기본(첫 측정 전 1번) auto-zero도 막히므로, 슬롯 전에 여기서 1번 한다(LED 꺼진
		 * 상태에서만 불린다 — 주기 시작 설정 확인, 슬롯 종료 뒤 복구). v1.0.9 리뷰 M2. */
		seq_manual_auto_zero(BIT(sensor_idx));
#endif
		LOG_WRN("AS7341(%d) I2C fault 복구 성공(재초기화, 직전 streak=%u)", sensor_idx,
			s_i2c_fault_streak[sensor_idx]);
		s_i2c_fault_streak[sensor_idx] = 0;
		return;
	}

	s_i2c_fault_streak[sensor_idx]++;
	LOG_ERR("AS7341(%d) I2C fault 복구 실패 (streak=%u/%u)", sensor_idx,
		s_i2c_fault_streak[sensor_idx], I2C_FAULT_RECOVERY_MAX_ATTEMPTS);

	if (s_i2c_fault_streak[sensor_idx] >= I2C_FAULT_RECOVERY_MAX_ATTEMPTS) {
		m_ctrl_report_error(err);
	}
}

/* [v1.0.8] 레코드 시작 전(LED 꺼진 상태) 센서 설정 레지스터를 다시 읽어, 리셋값으로 돌아가 있으면
 * 재초기화한다(m_i2c_as7341_verify_config() 참고). D2를 512x로 올린 뒤에는 리셋되면 기본 256x로
 * 돌아가 값이 조용히 절반이 되므로 측정 데이터만으로는 구분할 수 없다. 읽기 자체가 실패하면 넘어간다
 * — 이어지는 슬롯 측정이 통신 오류로 잡아 기존 경로로 복구한다. false = 재초기화 실패(이번 레코드에서 제외). */
static bool restore_sensor_config_if_lost(int sensor_idx)
{
	bool match = true;

	if (m_i2c_as7341_verify_config(&s_as7341[sensor_idx], &match) != MODULE_ERR_OK || match) {
		return true;
	}

	s_config_restore_count[sensor_idx]++;
	LOG_WRN("AS7341(%d) 설정 레지스터 불일치(센서 리셋 추정) — 재초기화 (누적 %u회)", sensor_idx,
		s_config_restore_count[sensor_idx]);
	recover_as7341_or_escalate(sensor_idx, MODULE_ERR_I2C_TIMEOUT);

	return s_i2c_fault_streak[sensor_idx] == 0;
}

#define MEAS_SLOT_DARK (-1)
#define MEAS_SLOT_ALL  (-2) /* [v1.0.9] 동시 빌드: LED 3개를 각자 duty로 함께 켠다 */

static void fill_record_header(nirs_sample_t *sample, bool dark)
{
	/* [v1.0.8] 하위 바이트 = NIR1, 상위 바이트 = NIR2 AGAIN 코드(BLE 레코드에는 실리지 않음) */
	sample->gain = (uint16_t)s_sensor_gain[NIR_SENSOR_1] |
		       ((uint16_t)s_sensor_gain[NIR_SENSOR_2] << 8);
	sample->integration_time = s_integration_ms; /* [v1.0.5] ms 단위 (BLE 레코드에는 없음) */
	sample->battery_pct = 0; /* TODO(open-item): Battery 모듈 미구현 */
	sample->fw_version = FW_VERSION_PACKED;
	sample->is_dark = dark;
}

#if NIRS_LED_SIMULTANEOUS
/* 슬롯 1개 측정. sensor_ok[i]가 true인 센서만 쓴다. NIR1/NIR2를 먼저 둘 다 트리거해서 적분이
 * 동시에 진행되게 한 뒤 순서대로 기다린다 — 센서별로 번갈아 하면 적분 대기시간이 순차로 더해져
 * 의도한 측정 주기(Cycle)보다 느려짐(v0.1.23, m_i2c_as7341.h 참고).
 * [v1.0.7] LED는 적분 동안만 켠다: LED on → 트리거 → 두 센서 적분 완료(AVALID) → LED off → 채널 읽기.
 * 예전에는 채널 읽기·실패 복구까지 끝난 뒤에 껐다(슬롯 전체 약 69ms, 적분 50ms 기준).
 * 통신 실패한 센서의 복구(재초기화)도 LED를 끈 뒤에 한다. 실패한 센서는 sensor_ok[i]를 false로 내려
 * 같은 레코드(남은 슬롯 포함)에서 recovery를 두 번 시도하지 않게 한다. hw_saturated는 슬롯 결과를
 * OR로 누적한다. wl = MEAS_SLOT_DARK면 LED를 켜지 않는다. */
static void measure_slot(int wl, nirs_sample_t *sample, bool sensor_ok[NIR_SENSOR_COUNT],
			 uint16_t raw_out[NIR_SENSOR_COUNT][NIRS_WAVELENGTH_COUNT],
			 bool hw_saturated[NIR_SENSOR_COUNT])
{
	module_err_t err[NIR_SENSOR_COUNT];
	bool saturated[NIR_SENSOR_COUNT];

	if (wl == MEAS_SLOT_ALL) {
		for (int w = 0; w < NIRS_WAVELENGTH_COUNT; w++) {
			m_i2c_led_set_duty((nirs_wavelength_t)w, s_led_duty_permille[w]);
		}
	} else if (wl != MEAS_SLOT_DARK) {
		m_i2c_led_set_duty((nirs_wavelength_t)wl, s_led_duty_permille[wl]);
	}

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		err[i] = MODULE_ERR_OK;
		saturated[i] = false;
		if (sensor_ok[i]) {
			err[i] = m_i2c_as7341_trigger_measurement(&s_as7341[i]);
		}
	}

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (sensor_ok[i] && err[i] == MODULE_ERR_OK) {
			err[i] = m_i2c_as7341_wait_data_ready(&s_as7341[i], &saturated[i]);
		}
	}

	if (wl == MEAS_SLOT_ALL) {
		m_i2c_led_all_off();
	} else if (wl != MEAS_SLOT_DARK) {
		m_i2c_led_set_duty((nirs_wavelength_t)wl, 0);
	}

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (sensor_ok[i] && err[i] == MODULE_ERR_OK) {
			err[i] = m_i2c_as7341_read_channels(&s_as7341[i], raw_out[i]);
		}
	}

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (!sensor_ok[i]) {
			continue;
		}

		if (err[i] != MODULE_ERR_OK) {
			sample->status = err[i];
			recover_as7341_or_escalate(i, err[i]);
			sensor_ok[i] = false;
		} else {
			s_i2c_fault_streak[i] = 0;
			hw_saturated[i] = hw_saturated[i] || saturated[i];
		}
	}
}


/* [v1.0.9] 동시 빌드 전용 — LED 3개를 각자 duty로 함께 켜고 적분 1번으로 레코드 1개를 만든다. 순차 빌드는
 * acquire_cycle_seq()를 쓴다. 아래는 v1.0.5~v1.0.8 순차 슬롯 설명(센서 실패·복구 규칙은 그대로 따른다):
 * [v1.0.5] cycle 시작 시 640 → 680 → 980 슬롯을 이어서 측정해 레코드 1개를 만든다. 슬롯마다
 * LED 1개만 켜고 CONFIG active(ms)만큼 센서 2개를 동시에 적분한 뒤 켠 LED의 파장 채널 값만
 * 가져온다(다른 LED 빛이 섞이지 않음, 2026-11-27 사용자 결정). timestamp는 980 슬롯 끝 기준이라
 * 680은 슬롯 1개, 640은 슬롯 2개 앞선 값이다. 레코드는 0으로 시작해서, 도중에 실패한 센서의
 * 값은 0으로 남는다(status에 오류 기록). */
static void acquire_lit_record(nirs_sample_t *sample)
{
	bool sensor_ok[NIR_SENSOR_COUNT];
	bool hw_saturated[NIR_SENSOR_COUNT] = {false};

	memset(sample, 0, sizeof(*sample));
	sample->status = MODULE_ERR_OK;
	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		sensor_ok[i] = s_as7341_ready[i];
		if (sensor_ok[i] && !restore_sensor_config_if_lost(i)) {
			sample->status = MODULE_ERR_I2C_TIMEOUT;
			sensor_ok[i] = false;
		}
	}

	/* [v1.0.9] 동시 빌드: LED 3개를 함께 켜고 적분 1번에 F7/F8/NIR을 모두 쓴다(파장 섞임 있음 — TODO 1·3). */
	for (int wl = 0; wl < NIRS_WAVELENGTH_COUNT; wl++) {
		sample->led_duty[wl] = s_led_duty_permille[wl];
	}
	measure_slot(MEAS_SLOT_ALL, sample, sensor_ok, sample->raw, hw_saturated);
	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (!sensor_ok[i]) {
			memset(sample->raw[i], 0, sizeof(sample->raw[i]));
		}
	}

	sample->seq_num = s_seq_num++;
	fill_record_header(sample, false);
	/* 적분 완료 시점 = 마지막 센서 읽기까지 끝난 지금 (I2C 읽기 시간만큼 늦게 찍힘). */
	sample->timestamp_ms = m_ctrl_get_shared_tick_ms();

	if (sample->status == MODULE_ERR_OK) {
		module_err_t sanity_err = check_sensor_sanity(sample, hw_saturated);

		if (sanity_err != MODULE_ERR_OK) {
			sample->status = sanity_err;
			LOG_WRN("센서 sanity check 실패: %s (§11 항목6-[4] 실기 검증용 가시화, 2026-09-18)",
				sanity_err == MODULE_ERR_SENSOR_SATURATION ? "SATURATION" : "LOW_SIGNAL");
			m_ctrl_report_error(sanity_err);
		}
	}
}

/* LED를 전부 끈 채로(주변광+dark current만) 측정한다 — gain/ATIME/ASTEP은 lit과 절대 바꾸지
 * 않는다(같은 조건이어야 앱이 lit_raw-dark_raw로 스케일링 없이 뺄 수 있음, AS7341은 곱연산이
 * 아니라 적분시간에 선형 비례하는 누적연산이기 때문 — 사용자 논의, 2026-09-28). sanity
 * check(포화/저신호)는 다크에는 적용하지 않는다 — 다크는 원래 low signal이 정상이라서.
 * 레코드가 완성된 직후(LED가 이미 꺼진 상태)에만 호출되므로 s_seq_num - 1이 곧 짝이 되는
 * lit의 순번이다 (BLE_PROTOCOL_VERSION 5). */
static void acquire_dark_sample(nirs_sample_t *sample)
{
	bool sensor_ok[NIR_SENSOR_COUNT];
	bool hw_saturated[NIR_SENSOR_COUNT] = {false};

	/* [v1.0.7] 레코드 전체를 0으로 시작한다(lit과 같게) — 예전에는 준비 안 된 센서만 0으로 채워,
	 * 읽기에 실패한 센서의 raw가 스택 쓰레기값으로 남을 수 있었다. led_duty도 0이 된다. */
	memset(sample, 0, sizeof(*sample));
	sample->seq_num = s_seq_num - 1U;
	sample->status = MODULE_ERR_OK;
	fill_record_header(sample, true);

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		sensor_ok[i] = s_as7341_ready[i];
	}

	measure_slot(MEAS_SLOT_DARK, sample, sensor_ok, sample->raw, hw_saturated);
	sample->timestamp_ms = m_ctrl_get_shared_tick_ms();
}
#else
/* [v1.0.9] 순차 빌드 — 슬롯을 이어 붙여 LED 간 빈 시간을 줄인다(2026-12-04 사용자 지시, TODO 5).
 * AZ_CONFIG = 0이라 SP_EN 0 → 1 재트리거 직후 바로 적분이 시작된다(auto-zero 약 15ms 없음). 슬롯 k의 적분이
 * 끝나면(AVALID) LED k off → LED k+1 on → 슬롯 k 채널 읽기 → 두 센서 재트리거 순서로 진행한다.
 * - 읽기를 재트리거 앞에 둔다: SP_EN 재기록 뒤 이전 결과 레지스터가 남는지 데이터시트로 확인하지 못했다.
 *   AVALID 직후 센서는 SP_EN = 1이라 다음 적분을 이미 시작하지만, 그 값은 재트리거로 버린다.
 * - LED k+1은 재트리거 전에 켠다 — 적분 구간이 항상 LED on 뒤에 시작된다(v0.1.x 맥놀이 문제 대응 유지).
 * - 실패한 센서는 남은 슬롯에서 빼고(값 0), 복구(재초기화)는 모든 슬롯이 끝나고 LED를 끈 뒤에 한다.
 * TODO(open-item): 재트리거 직후 적분 시작 지연, LED 점등·적분 구간 일치(스코프) 실측 확인. */
#define SEQ_AVALID_POLL_US   100U
#define SEQ_AVALID_EARLY_US  3000U /* 적분 끝 이만큼 앞에서 깨어 폴링 시작(+ 적분의 1/32, 센서 클럭 오차 여유) */

static uint32_t s_manual_az_cycle_count;   /* 마지막 수동 auto-zero 뒤 지난 주기 수 */
static uint32_t s_manual_az_skip_count;    /* 시간 부족으로 수동 auto-zero를 미룬 횟수(로그용) */
static bool s_manual_az_not_cleared_logged; /* SP_MAN_AZ 자동 해제 안 됨을 한 번만 로그 */

static void seq_led_set(int wl, bool on)
{
	if (wl != MEAS_SLOT_DARK) {
		m_i2c_led_set_duty((nirs_wavelength_t)wl, on ? s_led_duty_permille[wl] : 0U);
	}
}

/* 트리거 시각(trig_ticks) 기준 적분 끝 직전까지 잔다 — 1ms 폴링 대신 짧은 간격 폴링을 쓰기 위한 준비. */
static void seq_sleep_until_near_avalid(int64_t trig_ticks)
{
	int64_t integ_us = (int64_t)s_integration_ms * 1000;
	int64_t sleep_us = integ_us - (int64_t)SEQ_AVALID_EARLY_US - (integ_us / 32);

	if (sleep_us <= 0) {
		return;
	}

	int64_t remain = trig_ticks + (int64_t)k_us_to_ticks_floor64((uint64_t)sleep_us) - k_uptime_ticks();

	if (remain > 0) {
		k_sleep(K_TICKS(remain));
	}
}

static void seq_mark_failed(int sensor_idx, module_err_t err, bool sensor_ok[NIR_SENSOR_COUNT],
			    module_err_t fail_err[NIR_SENSOR_COUNT], int fail_slot[NIR_SENSOR_COUNT],
			    int slot_idx)
{
	sensor_ok[sensor_idx] = false;
	fail_err[sensor_idx] = err;
	fail_slot[sensor_idx] = slot_idx;
}

/* 주기 1개(640 → 680 → 980 [+ dark])를 이어서 측정해 lit 레코드(와 dark 레코드)를 만든다. lit timestamp는
 * 980 슬롯 읽기 직후, dark timestamp는 dark 슬롯 읽기 직후. dark의 seq_num은 같은 주기 lit의 seq_num이다. */
static void acquire_cycle_seq(nirs_sample_t *lit, nirs_sample_t *dark, bool with_dark)
{
	int slots[LIT_SLOTS_PER_CYCLE_MAX];
	int slot_count = 0;
	bool sensor_ok[NIR_SENSOR_COUNT];
	module_err_t fail_err[NIR_SENSOR_COUNT];
	int fail_slot[NIR_SENSOR_COUNT];
	bool hw_saturated[NIR_SENSOR_COUNT] = {false};
	uint16_t slot_raw[NIR_SENSOR_COUNT][NIRS_WAVELENGTH_COUNT];

	for (int wl = 0; wl < NIRS_WAVELENGTH_COUNT; wl++) {
		slots[slot_count++] = wl;
	}
	if (with_dark) {
		slots[slot_count++] = MEAS_SLOT_DARK;
	}

	memset(lit, 0, sizeof(*lit));
	lit->status = MODULE_ERR_OK;
	if (with_dark) {
		memset(dark, 0, sizeof(*dark));
		dark->status = MODULE_ERR_OK;
	}

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		fail_err[i] = MODULE_ERR_OK;
		fail_slot[i] = -1;
		sensor_ok[i] = s_as7341_ready[i];
		if (sensor_ok[i] && !restore_sensor_config_if_lost(i)) {
			lit->status = MODULE_ERR_I2C_TIMEOUT;
			if (with_dark) {
				dark->status = MODULE_ERR_I2C_TIMEOUT;
			}
			sensor_ok[i] = false;
		}
	}

	for (int wl = 0; wl < NIRS_WAVELENGTH_COUNT; wl++) {
		lit->led_duty[wl] = s_led_duty_permille[wl];
	}

	seq_led_set(slots[0], true);

	int64_t trig_ticks = k_uptime_ticks();

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (sensor_ok[i]) {
			module_err_t err = m_i2c_as7341_trigger_measurement(&s_as7341[i]);

			if (err != MODULE_ERR_OK) {
				seq_mark_failed(i, err, sensor_ok, fail_err, fail_slot, 0);
			}
		}
	}

	for (int k = 0; k < slot_count; k++) {
		bool saturated[NIR_SENSOR_COUNT] = {false};
		bool last = (k + 1 == slot_count);
		bool any_ok = false;

		for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
			any_ok = any_ok || sensor_ok[i];
		}
		if (!any_ok) {
			/* 남은 센서가 없으면 남은 슬롯을 기다리지 않는다(watchdog 여유, v1.0.9 리뷰 M1) */
			break;
		}

		seq_sleep_until_near_avalid(trig_ticks);

		for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
			if (sensor_ok[i]) {
				module_err_t err = m_i2c_as7341_wait_data_ready_poll(
					&s_as7341[i], SEQ_AVALID_POLL_US, &saturated[i]);

				if (err != MODULE_ERR_OK) {
					seq_mark_failed(i, err, sensor_ok, fail_err, fail_slot, k);
				}
			}
		}

		seq_led_set(slots[k], false);
		if (!last) {
			seq_led_set(slots[k + 1], true);
		}

		for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
			if (sensor_ok[i]) {
				module_err_t err = m_i2c_as7341_read_channels(&s_as7341[i], slot_raw[i]);

				if (err != MODULE_ERR_OK) {
					seq_mark_failed(i, err, sensor_ok, fail_err, fail_slot, k);
				}
			}
		}

		if (!last) {
			trig_ticks = k_uptime_ticks();
			for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
				if (sensor_ok[i]) {
					module_err_t err = m_i2c_as7341_trigger_measurement(&s_as7341[i]);

					if (err != MODULE_ERR_OK) {
						seq_mark_failed(i, err, sensor_ok, fail_err, fail_slot,
								k + 1);
					}
				}
			}
		}

		/* 이번 슬롯 값은 읽기까지 성공한 센서만 쓴다(재트리거 실패는 다음 슬롯 실패로 셈). */
		for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
			bool slot_ok = sensor_ok[i] || (fail_slot[i] > k);

			if (!slot_ok) {
				continue;
			}
			if (slots[k] == MEAS_SLOT_DARK) {
				memcpy(dark->raw[i], slot_raw[i], sizeof(dark->raw[i]));
			} else {
				lit->raw[i][slots[k]] = slot_raw[i][slots[k]];
				hw_saturated[i] = hw_saturated[i] || saturated[i];
			}
		}

		if (slots[k] == MEAS_SLOT_DARK) {
			dark->timestamp_ms = m_ctrl_get_shared_tick_ms();
		} else if (slots[k] == NIRS_WAVELENGTH_COUNT - 1) {
			lit->timestamp_ms = m_ctrl_get_shared_tick_ms();
		}
	}

	/* 다음 주기까지 엔진을 멈춘다(쉬는 동안 적분 반복 안 함, 수동 auto-zero 전제 조건 SP_EN = 0). */
	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (sensor_ok[i]) {
			module_err_t err = m_i2c_as7341_stop_measurement(&s_as7341[i]);

			if (err != MODULE_ERR_OK) {
				seq_mark_failed(i, err, sensor_ok, fail_err, fail_slot, slot_count);
			}
		}
	}
	m_i2c_led_all_off();

	if (lit->timestamp_ms == 0U) {
		lit->timestamp_ms = m_ctrl_get_shared_tick_ms();
	}
	if (with_dark && dark->timestamp_ms == 0U) {
		dark->timestamp_ms = m_ctrl_get_shared_tick_ms();
	}

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if (fail_err[i] == MODULE_ERR_OK) {
			if (s_as7341_ready[i] && sensor_ok[i]) {
				s_i2c_fault_streak[i] = 0;
			}
			continue;
		}
		if (fail_slot[i] < NIRS_WAVELENGTH_COUNT) {
			lit->status = fail_err[i];
		}
		if (with_dark && fail_slot[i] <= NIRS_WAVELENGTH_COUNT) {
			dark->status = fail_err[i];
		}
		recover_as7341_or_escalate(i, fail_err[i]);
	}

	lit->seq_num = s_seq_num++;
	fill_record_header(lit, false);

	if (lit->status == MODULE_ERR_OK) {
		module_err_t sanity_err = check_sensor_sanity(lit, hw_saturated);

		if (sanity_err != MODULE_ERR_OK) {
			lit->status = sanity_err;
			LOG_WRN("센서 sanity check 실패: %s (§11 항목6-[4] 실기 검증용 가시화, 2026-09-18)",
				sanity_err == MODULE_ERR_SENSOR_SATURATION ? "SATURATION" : "LOW_SIGNAL");
			m_ctrl_report_error(sanity_err);
		}
	}

	if (with_dark) {
		dark->seq_num = lit->seq_num;
		fill_record_header(dark, true);
	}
}

/* 수동 auto-zero(온도 보정) — LED가 모두 꺼진 쉬는 시간에만 부른다. 실패는 로그만 남기고 넘어간다(이어지는
 * 슬롯 측정이 통신 오류로 잡아 기존 복구 경로로 처리한다). */
static void seq_manual_auto_zero(uint32_t sensor_mask)
{
	bool started[NIR_SENSOR_COUNT] = {false};
	bool any = false;

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		if ((sensor_mask & BIT(i)) != 0U && s_as7341_ready[i] &&
		    m_i2c_as7341_manual_auto_zero_start(&s_as7341[i]) == MODULE_ERR_OK) {
			started[i] = true;
			any = true;
		}
	}

	if (!any) {
		return;
	}

	k_sleep(K_MSEC(AS7341_MANUAL_AZ_WAIT_MS));

	for (int i = 0; i < NIR_SENSOR_COUNT; i++) {
		bool self_cleared = true;

		if (!started[i] ||
		    m_i2c_as7341_manual_auto_zero_finish(&s_as7341[i], &self_cleared) != MODULE_ERR_OK) {
			continue;
		}
		if (!self_cleared && !s_manual_az_not_cleared_logged) {
			s_manual_az_not_cleared_logged = true;
			LOG_INF("AS7341(%d) SP_MAN_AZ가 %ums 뒤에도 1 — 자동 해제 안 됨, 직접 0으로 지움(1회만 로그)",
				i, AS7341_MANUAL_AZ_WAIT_MS);
		}
	}
}
#endif /* NIRS_LED_SIMULTANEOUS */

/* BLE 연결 즉시 측정 시퀀스로 전환한다(v1.0.3, 연결 직후 10회 점멸 제거 — 사용자 결정).
 * 다음 tick 이후 첫 주기 배수를 다음 측정 시각으로 잡아 측정 시작이 공유 tick의 주기 배수에
 * 오게 한다(v1.0.1). */
static void enter_acquisition(void)
{
	s_led_mode = I2C_LED_MODE_ACQUISITION;
	s_next_meas_ms = next_meas_boundary(m_ctrl_get_shared_tick_ms() + (1000U / SAMPLE_RATE_HZ));
	m_i2c_led_all_off(); /* 측정 시퀀스에서 파장별로 개별 점등하므로 우선 소등 */
}

/* RTC 100ms tick마다 1회 호출. 시나리오 1(640nm 연동 대기 점멸)을 진행하다가,
 * BLE 연동이 확인되면 바로 측정 시퀀스로 전환한다.
 */
static void handle_device_on_tick(void)
{
	if (m_ctrl_is_ble_connected()) {
		enter_acquisition();
		return;
	}


	/* 진입 시 켜진 상태(tick 0)부터 시작 — ON_TICKS에서 끄고 PERIOD_TICKS에서 다시 켠다. */
	s_device_on_tick_count++;
	if (s_device_on_tick_count >= I2C_LED_PAIRING_PERIOD_TICKS) {
		s_device_on_tick_count = 0;
		m_i2c_led_set_duty(NIRS_WAVELENGTH_640NM, I2C_LED_PAIRING_DUTY_PERMILLE);
	} else if (s_device_on_tick_count == I2C_LED_PAIRING_ON_TICKS) {
		m_i2c_led_set_duty(NIRS_WAVELENGTH_640NM, 0);
	}
}

/* Safety 인증 대응(2026-09-17, architecture.md §11 항목6-[3]): 장시간 BLE 미연결 저전력
 * 대기모드. LED1(640nm)만 짧게 점멸해서 "동작 중이나 연결 대기" 상태를 표시한다. */
static void handle_standby_tick(void)
{
	uint32_t phase = s_standby_blink_tick_count % BLE_STANDBY_BLINK_PERIOD_TICKS;

	if (phase == 0) {
		m_i2c_led_set_duty(NIRS_WAVELENGTH_640NM, I2C_LED_INDICATOR_DUTY_PERMILLE);
	} else if (phase == BLE_STANDBY_BLINK_ON_TICKS) {
		m_i2c_led_set_duty(NIRS_WAVELENGTH_640NM, 0);
	}

	s_standby_blink_tick_count++;
}

/* Safety 인증 대응(2026-09-17): ACQUISITION 중 장시간 미연결로 저전력 대기모드에 진입. */
static void enter_standby(void)
{
	LOG_INF("BLE 연결 끊김 %ums 경과 -> STANDBY 진입 (§11 항목6-[3] 실기 검증용 가시화, 2026-09-18)",
		k_uptime_get_32() - s_disconnect_start_ms);
	s_disconnected = false;
	m_i2c_led_all_off();
	s_led_mode = I2C_LED_MODE_STANDBY;
	s_standby_blink_tick_count = 0;
}

K_SEM_DEFINE(sem_i2c_init_done, 0, 1);

#if CONFIG_APP_CERT_LED_ONLY >= 0
/* 인증 시험 빌드(2026-11-09, Kconfig APP_CERT_LED_ONLY): 지정 LED 1개만 100% duty로
 * 계속 켜고 끝까지 유지한다. AS7341/RTC를 아예 시작하지 않으므로 BLE CONFIG, 측정,
 * STANDBY 전환 등 LED를 건드리는 기존 경로가 하나도 실행되지 않는다.
 * sem_i2c_init_done은 BLE 태스크가 bt_enable() 전에 기다리므로 반드시 준다(OTA 복귀 경로 유지).
 * watchdog은 I2C/BLE 양쪽 alive를 보고 feed하므로 alive 보고는 계속한다. */
static void cert_led_only_run(void)
{
	module_err_t err = m_i2c_led_init();

	k_sem_give(&sem_i2c_init_done);

	if (err == MODULE_ERR_OK) {
		m_i2c_led_all_off();
		err = m_i2c_led_set_duty((nirs_wavelength_t)CONFIG_APP_CERT_LED_ONLY, 1000);
	}

	if (err != MODULE_ERR_OK) {
		LOG_ERR("[CERT] LED %d continuous ON failed (err=%d)", CONFIG_APP_CERT_LED_ONLY, err);
	} else {
		LOG_WRN("[CERT] LED %d continuous ON (100%% duty), measurement disabled",
			CONFIG_APP_CERT_LED_ONLY);
	}

	while (1) {
		m_ctrl_notify_alive(CTRL_ALIVE_I2C);
		k_sleep(K_MSEC(100));
	}
}
#endif

void m_i2c_task_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

#if CONFIG_APP_CERT_LED_ONLY >= 0
	cert_led_only_run();
#endif

	module_err_t init_err = i2c_init();

	/* 성공/실패 무관하게 항상 1회 give — BLE Task가 이 신호를 무한정 기다리며
	 * 멈추지 않게 한다 (m_i2c.h 상단 주석 참고, 2026-09-15 bt_enable() 경합 수정). */
	k_sem_give(&sem_i2c_init_done);

	if (init_err != MODULE_ERR_OK) {
		m_ctrl_report_error(init_err);
		k_sleep(K_FOREVER); /* 획득 하드웨어 없이는 이 태스크가 할 일이 없다 */
	}

	/* BLE bt_enable()이 끝날 때까지 RTC를 시작하지 않는다 — RTC2가 100ms마다 계속
	 * 인터럽트를 발생시키는 상태에서 bt_enable()이 진행되면 SoftDevice Controller
	 * 초기화가 멈추는 문제를 실기에서 확인함(2026-09-15). BLE Task가 bt_enable()
	 * 완료(성공/실패 무관) 후 sem_ble_init_done을 준다.
	 */
	k_sem_take(&sem_ble_init_done, K_FOREVER);

	module_err_t rtc_err = m_i2c_rtc_start();

	if (rtc_err != MODULE_ERR_OK) {
		m_ctrl_report_error(rtc_err);
		k_sleep(K_FOREVER); /* RTC 없이는 샘플링 타이밍을 만들 수 없다 */
	}

	while (1) {
		k_sem_take(&sem_i2c_ready, K_FOREVER);

		if (!m_ctrl_is_ble_connected()) {
			s_grid_aligned = false;
		}

		if (apply_pending_ble_config()) {
			m_ctrl_notify_alive(CTRL_ALIVE_I2C);
			continue;
		}

#if TEMP_WATCHDOG_FAULT_INJECT_TEST
		{
			static uint32_t s_fault_inject_tick_count;

			s_fault_inject_tick_count++;
			if (s_fault_inject_tick_count == TEMP_WATCHDOG_FAULT_INJECT_TICKS) {
				LOG_WRN("TEMP_WATCHDOG_FAULT_INJECT_TEST: 지금부터 m_i2c 태스크를 "
					"고의로 멈춥니다 (watchdog 강제 유발 테스트)");
			}
			if (s_fault_inject_tick_count >= TEMP_WATCHDOG_FAULT_INJECT_TICKS) {
				while (1) {
					k_sleep(K_MSEC(100));
				}
			}
		}
#endif

		/* Safety 인증 대응(2026-09-17, architecture.md §11 항목6-[1]): 단일고장으로
		 * CTRL이 안전상태(DEGRADED/FAULT)에 있으면 LED를 끄고 측정을 완전히 건너뛴다.
		 * 래치 상태라 재부팅 전까지 자동 복구하지 않는다(m_ctrl.h 참고). */
		if (m_ctrl_is_safe_state()) {
			m_i2c_led_all_off();
			m_ctrl_notify_alive(CTRL_ALIVE_I2C);
			continue;
		}

		switch (s_led_mode) {
		case I2C_LED_MODE_DEVICE_ON:
			handle_device_on_tick();
			break;

		case I2C_LED_MODE_ACQUISITION: {
			if (!m_ctrl_is_ble_connected()) {
				/* Safety 인증 대응(2026-09-17, 항목6-[3]): 즉시 멈추지 않고
				 * grace 기간 동안 계속 측정+버퍼링(로컬 버퍼링 지속) —
				 * 아래로 흘러서(fallthrough) 평소처럼 acquire+push한다.
				 * TODO(open-item, architecture.md §11 항목7, 2026-09-18): 테스트 APK가
				 * disconnect 후 자동 재연결을 안 해서 이 grace period를 매번 끝까지
				 * 체감하게 됨 — 펌웨어 동작은 그대로 유지, 앱 쪽에 재연결 로직 추가 필요. */
				if (!s_disconnected) {
					s_disconnected = true;
					s_disconnect_start_ms = k_uptime_get_32();
				}
				if ((k_uptime_get_32() - s_disconnect_start_ms) >=
				    BLE_DISCONNECT_STANDBY_TIMEOUT_MS) {
					enter_standby();
					break;
				}
			} else {
				s_disconnected = false;
			}

			/* [v1.0.6] 측정 시각 스케줄(위 s_next_meas_ms 주석 참고) — 측정 시각이 아니면
			 * acquire 자체를 건너뛴다(LED off 상태 유지, sanity check 오탐 방지). seq_num은
			 * push된 샘플에만 증가하므로 gap 식별 의미는 그대로 유지된다. */
			uint32_t tick_ms = 1000U / SAMPLE_RATE_HZ;
			uint32_t now_ms = m_ctrl_get_shared_tick_ms();
			int32_t wait_ms = (int32_t)(s_next_meas_ms - now_ms);

			if (wait_ms > (int32_t)(s_meas_period_ms + tick_ms)) {
				/* 재싱크로 공유 tick이 뒤로 크게 움직였다 — 다음 주기 배수로 다시 잡는다. */
				s_next_meas_ms = next_meas_boundary(now_ms + tick_ms);
				m_i2c_led_all_off();
			} else if (wait_ms < (int32_t)tick_ms) {
				if (wait_ms > 0) {
					k_sleep(K_MSEC(wait_ms));
				}

				nirs_sample_t sample;
				uint32_t cycle_start_ms = k_uptime_get_32();
				/* 예정 시각보다 늦게 시작했으면(직전 주기 초과) 그만큼 이번 주기의 남은 시간이 줄어든다 */
				uint32_t late_ms = (wait_ms < 0) ? (uint32_t)(-wait_ms) : 0U;

#if NIRS_LED_SIMULTANEOUS
				acquire_lit_record(&sample);

				module_err_t err = m_i2c_ring_buffer_push(&sample);

				if (err == MODULE_ERR_RING_BUFFER_OVERFLOW) {
					LOG_WRN("Ring buffer overflow, dropped_count=%u (§11 항목6-[4] 실기 "
						"검증용 가시화, 2026-09-18)",
						m_i2c_ring_buffer_get_dropped_count());
					m_ctrl_report_error(err);
				}

				/* Ambient light 제거(2026-09-28) — lit 레코드 DARK_FRAME_LIT_INTERVAL개마다 다크
				 * 1개. [v1.0.5] 같은 cycle 안에서 980 슬롯 바로 뒤에 측정한다(적분 상한이 슬롯
				 * 4개 기준이라 cycle 경계를 넘지 않음). 예전의 "dark 뒤 보정 sleep 후 다음 lit
				 * 직접 수행" 경로는 dark가 tick 경계를 넘던 구조라 제거했다. */
				/* [v1.0.7] 남은 시간이 슬롯 1개(적분 + 마진)보다 짧으면 dark를 다음 주기로 미룬다 —
				 * 유효한 CONFIG면 생기지 않지만(MEAS_TIMING_IS_VALID), 센서 복구 지연 등으로 lit이
				 * 길어져도 측정이 주기를 넘지 않게. 경과 시간은 재싱크로 움직이지 않는 k_uptime으로 잰다. */
				uint32_t elapsed_ms = late_ms + (k_uptime_get_32() - cycle_start_ms);
				bool dark_fits = (elapsed_ms + s_integration_ms + LIT_SLOT_OVERHEAD_MS) <
						 s_meas_period_ms;

				if (s_dark_frame_tick_counter < DARK_FRAME_LIT_INTERVAL) {
					s_dark_frame_tick_counter++;
				}
				if (s_dark_frame_tick_counter >= DARK_FRAME_LIT_INTERVAL && !dark_fits) {
					s_dark_deferred_count++;
					if (s_dark_deferred_count == 1U || (s_dark_deferred_count % 100U) == 0U) {
						LOG_WRN("dark 다음 주기로 연기: lit %ums 경과, 주기 %ums (누적 %u회)",
							elapsed_ms, s_meas_period_ms, s_dark_deferred_count);
					}
				} else if (s_dark_frame_tick_counter >= DARK_FRAME_LIT_INTERVAL) {
					s_dark_frame_tick_counter = 0;

					nirs_sample_t dark_sample;

					acquire_dark_sample(&dark_sample);

					module_err_t dark_err = m_i2c_ring_buffer_push(&dark_sample);

					if (dark_err == MODULE_ERR_RING_BUFFER_OVERFLOW) {
						LOG_WRN("Ring buffer overflow(dark), dropped_count=%u",
							m_i2c_ring_buffer_get_dropped_count());
						m_ctrl_report_error(dark_err);
					}
				}

#else
				/* [v1.0.9] 순차 빌드: dark를 넣을지 주기 시작 전에 정한다(슬롯을 이어 붙이므로). 나머지 규칙
				 * (lit 3개마다 1개, 시간이 부족하면 다음 주기로 미룸)은 동시 빌드·v1.0.8과 같다. */
				if (s_dark_frame_tick_counter < DARK_FRAME_LIT_INTERVAL) {
					s_dark_frame_tick_counter++;
				}

				uint32_t seq_need_ms = late_ms + (uint32_t)LIT_SLOTS_PER_CYCLE_MAX *
								 (s_integration_ms + LIT_SLOT_OVERHEAD_MS);
				bool dark_due = (s_dark_frame_tick_counter >= DARK_FRAME_LIT_INTERVAL);
				bool with_dark = dark_due && (seq_need_ms < s_meas_period_ms);

				if (dark_due && !with_dark) {
					s_dark_deferred_count++;
					if (s_dark_deferred_count == 1U || (s_dark_deferred_count % 100U) == 0U) {
						LOG_WRN("dark 다음 주기로 연기: 늦게 시작 %ums, 주기 %ums (누적 %u회)",
							late_ms, s_meas_period_ms, s_dark_deferred_count);
					}
				}

				nirs_sample_t dark_sample;

				acquire_cycle_seq(&sample, &dark_sample, with_dark);

				module_err_t err = m_i2c_ring_buffer_push(&sample);

				if (err == MODULE_ERR_RING_BUFFER_OVERFLOW) {
					LOG_WRN("Ring buffer overflow, dropped_count=%u (§11 항목6-[4] 실기 "
						"검증용 가시화, 2026-09-18)",
						m_i2c_ring_buffer_get_dropped_count());
					m_ctrl_report_error(err);
				}

				if (with_dark) {
					s_dark_frame_tick_counter = 0;

					module_err_t dark_err = m_i2c_ring_buffer_push(&dark_sample);

					if (dark_err == MODULE_ERR_RING_BUFFER_OVERFLOW) {
						LOG_WRN("Ring buffer overflow(dark), dropped_count=%u",
							m_i2c_ring_buffer_get_dropped_count());
						m_ctrl_report_error(dark_err);
					}
				}

				/* 수동 auto-zero는 슬롯이 다 끝난 쉬는 시간에 한다 — 남은 시간이 모자라면 다음 주기로 미룬다
				 * (슬롯 간격·주기 그리드에는 영향 없음). */
				s_manual_az_cycle_count++;
				if (s_manual_az_cycle_count >= MEAS_MANUAL_AZ_INTERVAL_CYCLES) {
					uint32_t elapsed_ms = late_ms + (k_uptime_get_32() - cycle_start_ms);

					if (elapsed_ms + MEAS_CYCLE_EXTRA_MS < s_meas_period_ms) {
						seq_manual_auto_zero(SEQ_AZ_ALL_SENSORS);
						s_manual_az_cycle_count = 0;
					} else {
						s_manual_az_skip_count++;
						if (s_manual_az_skip_count == 1U || (s_manual_az_skip_count % 100U) == 0U) {
							LOG_WRN("수동 auto-zero 다음 주기로 연기: %ums 경과, 주기 %ums (누적 %u회)",
								elapsed_ms, s_meas_period_ms, s_manual_az_skip_count);
						}
					}
				}
#endif

				/* 다음 측정 시각. 이번 측정이 주기 이상 밀렸으면(긴 오류 복구 등) 다음 배수로 다시
				 * 맞추고, 조금 넘친 정도면 그대로 두어 다음 tick에서 바로 측정해 그리드로 돌아온다.
				 * 일부러 세마포어를 비우지 않는다 — 측정 중에 지나간 tick 신호 1개(binary)를 다음
				 * 루프가 곧바로 소비해 남은 대기 시간을 다시 계산한다. */
				s_next_meas_ms += s_meas_period_ms;

				uint32_t done_ms = m_ctrl_get_shared_tick_ms();

				if ((int32_t)(done_ms - s_next_meas_ms) >= (int32_t)s_meas_period_ms) {
					s_next_meas_ms = next_meas_boundary(done_ms);
				}
			} else {
				m_i2c_led_all_off();
			}
			break;
		}

		case I2C_LED_MODE_STANDBY:
			if (m_ctrl_is_ble_connected()) {
				/* 재연결되면 바로 측정 재개(v1.0.3, 10회 점멸 제거) */
				s_disconnected = false;
				enter_acquisition();
				break;
			}
			handle_standby_tick();
			break;
		}

		/* Watchdog(Rev3, R3-1) 생존 신호 — 이 tick의 작업(I2C 읽기 포함)이 끝까지
		 * 진행됐다는 뜻이므로 루프 맨 끝에서 호출한다 (m_ctrl.h 참고). */
		m_ctrl_notify_alive(CTRL_ALIVE_I2C);
	}
}

/* main()에서 생성하지 않는다 — 커널 시작 시 자동 등록/스케줄링된다. */
K_THREAD_DEFINE(m_i2c_tid, I2C_TASK_STACK_SIZE, m_i2c_task_entry, NULL, NULL, NULL,
		 I2C_TASK_PRIORITY, 0, 0);
