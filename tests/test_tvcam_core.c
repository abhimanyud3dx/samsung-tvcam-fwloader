/*
 * Mock-transport unit tests for tvcam_core.h.
 * Build & run (Linux/macOS/MSYS2):  cc -Wall -Wextra -I.. test_tvcam_core.c -o test && ./test
 * No camera or libusb needed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../tvcam_core.h"

static int failures;
#define CHECK(cond, msg) do { \
	if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, msg); failures++; } \
} while (0)

struct mock {
	int calls;
	int fail_at_call;   /* 1-based call to fail, 0 = never */
	int short_at_call;  /* 1-based call to short-transfer, 0 = never */
	uint8_t last_type, last_req;
	uint16_t last_value, last_index, last_len;
	uint8_t first_data[16];
	uint8_t last_data[64];
	size_t total_payload;
};

static int mock_control(void *ctx, uint8_t type, uint8_t req, uint16_t value,
			uint16_t index, const uint8_t *data, uint16_t len)
{
	struct mock *m = ctx;
	m->calls++;
	m->last_type = type; m->last_req = req;
	m->last_value = value; m->last_index = index; m->last_len = len;
	if (data && len) {
		if (m->calls == 1)
			memcpy(m->first_data, data, len < 16 ? len : 16);
		memcpy(m->last_data, data, len < 64 ? len : 64);
		m->total_payload += len;
	}
	if (m->fail_at_call == m->calls)
		return -1;
	if (m->short_at_call == m->calls)
		return len > 0 ? len - 1 : 0;
	return len;
}

static uint8_t *make_fw(size_t len, const char *magic)
{
	uint8_t *fw = malloc(len);
	memset(fw, 0xA5, len);
	memcpy(fw, magic, strlen(magic));
	return fw;
}

static void test_ait(void)
{
	/* 100 bytes -> start + ceil(100/32)=4 chunks + boot = 6 calls */
	uint8_t *fw = make_fw(100, "AIT842SF");
	struct mock m = {0};
	CHECK(tvcam_ait_upload(mock_control, &m, fw, 100) == TVCAM_OK, "ait ok");
	CHECK(m.calls == 6, "ait call count");
	CHECK(m.last_value == (TVCAM_AIT_CMD_FW << 8), "ait boot wValue");
	CHECK(m.last_index == TVCAM_AIT_INDEX, "ait wIndex");
	CHECK(m.last_type == 0x20 && m.last_req == 1, "ait class request");
	CHECK(m.first_data[0] == 0x01 && m.first_data[1] == 0x00 &&
	      m.first_data[2] == 0x03, "ait start cmd bytes");
	CHECK(m.last_data[0] == 0x01 && m.last_data[1] == 0x01, "ait boot cmd bytes");
	free(fw);

	/* Exact chunk multiple: no extra zero chunk. 64 -> start+2+boot */
	fw = make_fw(64, "AIT842SF");
	memset(&m, 0, sizeof(m));
	CHECK(tvcam_ait_upload(mock_control, &m, fw, 64) == TVCAM_OK, "ait exact ok");
	CHECK(m.calls == 4, "ait exact-multiple has no padding chunk");
	free(fw);

	/* Final partial chunk is zero-padded to 32 */
	fw = make_fw(40, "AIT842SF");
	memset(&m, 0, sizeof(m));
	m.fail_at_call = 0;
	CHECK(tvcam_ait_upload(mock_control, &m, fw, 40) == TVCAM_OK, "ait pad ok");
	free(fw);

	/* Failures map to stages */
	fw = make_fw(100, "AIT842SF");
	memset(&m, 0, sizeof(m)); m.fail_at_call = 1;
	CHECK(tvcam_ait_upload(mock_control, &m, fw, 100) == TVCAM_ERR_START, "ait start fail");
	memset(&m, 0, sizeof(m)); m.short_at_call = 3;
	CHECK(tvcam_ait_upload(mock_control, &m, fw, 100) == TVCAM_ERR_CHUNK, "ait short chunk");
	memset(&m, 0, sizeof(m)); m.fail_at_call = 6;
	CHECK(tvcam_ait_upload(mock_control, &m, fw, 100) == TVCAM_ERR_BOOT, "ait boot fail");
	CHECK(tvcam_ait_upload(mock_control, &m, fw, 0) == TVCAM_ERR_ARG, "ait empty");
	free(fw);
}

static void test_max(void)
{
	/* 9000 bytes -> start + ceil(9000/4088)=3 chunks = 4 calls, no boot */
	uint8_t *fw = make_fw(9000, "\x27\x05\x19\x56");
	struct mock m = {0};
	CHECK(tvcam_max_upload(mock_control, &m, fw, 9000) == TVCAM_OK, "max ok");
	CHECK(m.calls == 4, "max call count");
	CHECK(m.last_type == 0x41, "max vendor/interface request");
	CHECK(m.last_req == TVCAM_MAX_REQ_FW, "max chunk bRequest");
	CHECK(m.last_value == 0 && m.last_index == 2, "max chunk index in wIndex");
	CHECK(m.last_len == TVCAM_MAX_CHUNK_SIZE, "max chunk padded to 4088");
	free(fw);

	fw = make_fw(9000, "\x27\x05\x19\x56");
	memset(&m, 0, sizeof(m)); m.fail_at_call = 1;
	CHECK(tvcam_max_upload(mock_control, &m, fw, 9000) == TVCAM_ERR_START, "max start fail");
	memset(&m, 0, sizeof(m)); m.short_at_call = 2;
	CHECK(tvcam_max_upload(mock_control, &m, fw, 9000) == TVCAM_ERR_CHUNK, "max short chunk");
	free(fw);
}

static void test_table_and_validation(void)
{
	const struct tvcam_camera *c = tvcam_find_camera(0x04e8, 0x2061);
	CHECK(c && strcmp(c->name, "VG-STC4000") == 0, "find 4000");
	CHECK(c && c->loaded_product == 0x2062, "4000 loaded pid");
	CHECK(tvcam_find_camera(0x04e8, 0x2062) == NULL, "loaded pid not a bootloader");
	CHECK(tvcam_find_camera(0x1234, 0x2061) == NULL, "wrong vendor");

	uint8_t *fw = make_fw(700000, "AIT842SF");
	CHECK(tvcam_firmware_looks_valid(TVCAM_AIT, fw, 700000), "ait magic ok");
	CHECK(!tvcam_firmware_looks_valid(TVCAM_MAX, fw, 700000), "ait magic rejected for max");
	CHECK(!tvcam_firmware_looks_valid(TVCAM_AIT, fw, 1000), "too small rejected");
	free(fw);
}

int main(void)
{
	test_ait();
	test_max();
	test_table_and_validation();
	if (failures) {
		printf("%d failure(s)\n", failures);
		return 1;
	}
	printf("all tvcam_core tests passed\n");
	return 0;
}
