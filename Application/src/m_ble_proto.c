#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/sys/byteorder.h>
#include "m_ble_proto.h"
#include "m_ctrl.h"

LOG_MODULE_REGISTER(m_ble_proto, LOG_LEVEL_INF);

/* 프로토콜 문서 기본값(사용자 제공, v4 10바이트에서 location/LED4를 뺀 값):
 * 01 14 14 14 e8 03 c8 00 00 00 00 00
 * = integration=1(20ms), LED1~3=20%, cycle=1000ms, active=200ms, sync_tick_ms=0(받은 값 없음).
 */
static uint8_t s_config[BLE_PROTO_CONFIG_LEN] = {
	0x01, 0x14, 0x14, 0x14, 0xE8, 0x03, 0xC8, 0x00, 0x00, 0x00, 0x00, 0x00,
};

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

	memcpy(s_config, buf, BLE_PROTO_CONFIG_LEN);

	/* 수신 직후 바로 기준점을 잡는다 — 이 시점과 앱이 보낸 시점의 차이(BLE 지연)가 곧
	 * 싱크 오차라, 로그 출력 등 다른 처리보다 먼저 한다. */
	uint32_t sync_tick_ms = sys_get_le32(&s_config[8]);

	m_ctrl_set_shared_tick(sync_tick_ms);

	/* active window > cycle period이면 cycle로 클램프 (프로토콜 스펙 명시 제약). */
	uint16_t cycle_ms = sys_get_le16(&s_config[4]);
	uint16_t active_ms = sys_get_le16(&s_config[6]);

	if (active_ms > cycle_ms) {
		active_ms = cycle_ms;
		sys_put_le16(active_ms, &s_config[6]);
	}

	LOG_INF("AS7341_CONFIG write: integ=%u(x20ms) LED1-3=%u/%u/%u%% cycle=%ums active=%ums "
		"sync_tick=%ums",
		s_config[0], s_config[1], s_config[2], s_config[3], cycle_ms, active_ms,
		sync_tick_ms);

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
	sys_put_le32(samples[0].meas_elapsed_ms, &out_buf[1]);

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
