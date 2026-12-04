#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/sys/byteorder.h>
#include "m_ble_proto.h"
#include "m_ctrl.h"
#include "config_app.h"

LOG_MODULE_REGISTER(m_ble_proto, LOG_LEVEL_INF);

/* read-back 기본값 = 첫 유효 CONFIG 전 FW가 실제로 쓰는 값.
 * [v1.0.7] 예전 프로토콜 문서 기본값(LED 20/20/20%, cycle 1000, active 200)은 FW 실제 기본값
 * (m_i2c.c LED 25/50/75%, config_app.h MEAS_DEFAULT_*)과 달라 read-back이 실제와 어긋났다.
 * = integration=1(20ms, 미사용), LED1~3=25/50/75%, cycle=300ms, active=50ms, sync_tick_ms=0.
 */
static uint8_t s_config[BLE_PROTO_CONFIG_LEN] = {
	0x01, 25, 50, 75,
	(uint8_t)(MEAS_DEFAULT_PERIOD_MS & 0xFF), (uint8_t)(MEAS_DEFAULT_PERIOD_MS >> 8),
	(uint8_t)(MEAS_DEFAULT_INTEGRATION_MS & 0xFF), (uint8_t)(MEAS_DEFAULT_INTEGRATION_MS >> 8),
	0x00, 0x00, 0x00, 0x00,
};

/* [v1.0.7] 측정 설정(offset 0-7) 유효성 — LED 0~100%, cycle/active는 MEAS_TIMING_IS_VALID
 * (period > 슬롯 수 x (active + 슬롯 마진) + 주기 추가 시간, [v1.0.9] 빌드 방식별 값은 config_app.h). TEST_FIXED_TIMING 빌드는 cycle/active를 쓰지 않으므로 LED만 본다. */
static bool config_meas_is_valid(const uint8_t *cfg)
{
	for (int wl = 0; wl < NIRS_WAVELENGTH_COUNT; wl++) {
		if (cfg[1 + wl] > 100) {
			return false;
		}
	}
#if TEST_FIXED_TIMING
	return true;
#else
	return MEAS_TIMING_IS_VALID(sys_get_le16(&cfg[4]), sys_get_le16(&cfg[6]));
#endif
}

void m_ble_proto_init(void)
{
	/* s_config는 위 기본값으로 이미 정적 초기화됨 — 별도 런타임 초기화 불필요. */
}

ssize_t m_ble_proto_on_config_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				    void *buf, uint16_t len, uint16_t offset)
{
	ARG_UNUSED(conn);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, s_config, sizeof(s_config));
}

ssize_t m_ble_proto_on_config_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				     const void *buf, uint16_t len, uint16_t offset,
				     uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(flags);

	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (len != BLE_PROTO_CONFIG_LEN) {
		LOG_WRN("AS7341_CONFIG write 길이 이상: %u (기대값 %u)", len,
			BLE_PROTO_CONFIG_LEN);
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	const uint8_t *in = buf;

	/* 수신 직후 바로 기준점을 잡는다 — 이 시점과 앱이 보낸 시점의 차이(BLE 지연)가 곧
	 * 싱크 오차라, 로그 출력 등 다른 처리보다 먼저 한다. 싱크는 측정 설정이 거부돼도 반영한다. */
	uint32_t sync_tick_ms = sys_get_le32(&in[8]);

	m_ctrl_set_shared_tick(sync_tick_ms);

	/* [v1.0.7] 측정 설정(offset 0-7)은 하나라도 범위를 벗어나면 잘라서 쓰지 않고 통째로 버린다 —
	 * s_config에는 직전 유효값이 남아 read-back으로 실제 적용값을 확인할 수 있다. 쓰기 자체는 성공으로
	 * 응답한다(싱크는 반영했으므로). 예전에는 active > cycle만 cycle로 잘라 적용했다. */
	if (config_meas_is_valid(in)) {
		memcpy(s_config, in, 8);
	} else {
		LOG_WRN("AS7341_CONFIG 측정 설정 거부(적용 안 함): LED1-3=%u/%u/%u%% cycle=%ums active=%ums "
			"(조건: LED<=100%%, active %u~%ums, cycle>=%ums, cycle > %u x (active + %ums) + %ums)",
			in[1], in[2], in[3], sys_get_le16(&in[4]), sys_get_le16(&in[6]),
			MEAS_MIN_INTEGRATION_MS, LIT_SLOT_MAX_INTEGRATION_MS, MEAS_PERIOD_MIN_MS,
			LIT_SLOTS_PER_CYCLE_MAX, LIT_SLOT_OVERHEAD_MS, MEAS_CYCLE_EXTRA_MS);
	}
	sys_put_le32(sync_tick_ms, &s_config[8]);

	LOG_INF("AS7341_CONFIG 적용값: integ=%u(x20ms) LED1-3=%u/%u/%u%% cycle=%ums active=%ums "
		"sync_tick=%ums",
		s_config[0], s_config[1], s_config[2], s_config[3], sys_get_le16(&s_config[4]),
		sys_get_le16(&s_config[6]), sync_tick_ms);

	m_ctrl_notify_as7341_config(s_config);

	return len;
}

uint16_t m_ble_proto_encode_batch(nir_sensor_id_t sensor_id, const nirs_sample_t *samples,
				   uint16_t count, uint8_t *out_buf, uint16_t out_buf_cap)
{
	if (samples == NULL || out_buf == NULL || sensor_id >= NIR_SENSOR_COUNT || count == 0 ||
	    count > BLE_PROTO_BATCH_MAX_SAMPLES) {
		return 0;
	}

	uint16_t needed_len = BLE_PROTO_BATCH_HEADER_LEN + (count * BLE_PROTO_BATCH_RECORD_LEN);

	if (out_buf_cap < needed_len) {
		return 0;
	}

	out_buf[0] = (uint8_t)count;

	uint16_t offset = BLE_PROTO_BATCH_HEADER_LEN;

	for (uint16_t i = 0; i < count; i++) {
		const nirs_sample_t *sample = &samples[i];

		/* v2(2026-09-21)에서 도입한 순서(NCS_TedreamS2 관례 계승) 그대로,
		 * v3에서는 이 레코드가 배치 헤더 뒤로 여러 개 이어질 뿐이다.
		 * v4(2026-09-28): seq_num의 bit31을 다크 프레임 플래그로 인코드한다
		 * (m_ble_proto.h 참고) — 내부 s_seq_num 카운터 자체는 건드리지 않고
		 * wire로 나가는 값만 여기서 마스킹/플래그 처리한다. */
		uint32_t wire_seq = sample->seq_num & BLE_PROTO_SEQ_NUM_MASK;

		if (sample->is_dark) {
			wire_seq |= BLE_PROTO_SEQ_DARK_FLAG_BIT;
		}

		sys_put_le32(sample->timestamp_ms, &out_buf[offset]);
		sys_put_le32(wire_seq, &out_buf[offset + 4]);

		/* Red630/Red680/NIR, 전부 u16 LE. raw_out 매핑은 m_i2c_as7341.c에서
		 * 이미 640NM=F7(~630nm)/680NM=F8(680nm)/980NM=NIR로 확정. */
		sys_put_le16(sample->raw[sensor_id][NIRS_WAVELENGTH_640NM], &out_buf[offset + 8]);
		sys_put_le16(sample->raw[sensor_id][NIRS_WAVELENGTH_680NM], &out_buf[offset + 10]);
		sys_put_le16(sample->raw[sensor_id][NIRS_WAVELENGTH_980NM], &out_buf[offset + 12]);

		offset += BLE_PROTO_BATCH_RECORD_LEN;
	}

	return offset;
}
