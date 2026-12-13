/*
 * Shared firmware-upload protocol for Samsung VG-STC TV cameras.
 *
 * Transport-independent: the Windows loader (libusb), the UMDF driver
 * (WDF USB) and the unit tests (mock) all drive the same chunking logic
 * through a control-transfer callback. Protocol reverse-engineered by
 * Ondrej Zary (samsung-tvcam-fwloader, GPL-3.0).
 *
 * The callback must return the number of bytes transferred, or a
 * negative value on error. Short transfers are treated as errors.
 */
#ifndef TVCAM_CORE_H
#define TVCAM_CORE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum tvcam_type { TVCAM_AIT, TVCAM_MAX };

struct tvcam_camera {
	const char *name;
	uint16_t vendor;
	uint16_t product;        /* bootloader PID (no firmware) */
	uint16_t loaded_product; /* PID after firmware boots, 0 = unknown */
	enum tvcam_type type;
	const char *firmware;
};

static const struct tvcam_camera tvcam_cameras[] = {
	{ "VG-STC2000", 0x04e8, 0x2059, 0x205a, TVCAM_MAX, "raptor_firmware.img" },
	{ "VG-STC3000", 0x04e8, 0x205c, 0x0000, TVCAM_AIT, "FalconFW.bin" },
	{ "VG-STC4000", 0x04e8, 0x2061, 0x2062, TVCAM_AIT, "FalconPlus_FW.bin" },
	{ "VG-STC5000", 0x04e8, 0x2065, 0x2066, TVCAM_AIT, "Heron_Ext_FW.bin" },
	{ NULL, 0, 0, 0, TVCAM_AIT, NULL }
};

static inline const struct tvcam_camera *tvcam_find_camera(uint16_t vendor,
							   uint16_t product)
{
	for (int i = 0; tvcam_cameras[i].name; i++)
		if (tvcam_cameras[i].vendor == vendor &&
		    tvcam_cameras[i].product == product)
			return &tvcam_cameras[i];
	return NULL;
}

/* bmRequestType bit fields (USB 2.0 spec 9.3.1) */
#define TVCAM_REQ_DIR_OUT        0x00
#define TVCAM_REQ_TYPE_CLASS     0x20
#define TVCAM_REQ_TYPE_VENDOR    0x40
#define TVCAM_REQ_RECIP_DEVICE   0x00
#define TVCAM_REQ_RECIP_INTERFACE 0x01

typedef int (*tvcam_control_fn)(void *ctx, uint8_t bm_request_type,
				uint8_t b_request, uint16_t w_value,
				uint16_t w_index, const uint8_t *data,
				uint16_t length);

/* Return codes for the upload functions. */
#define TVCAM_OK          0
#define TVCAM_ERR_ARG    -1  /* empty firmware / bad argument */
#define TVCAM_ERR_START  -2  /* start command failed */
#define TVCAM_ERR_CHUNK  -3  /* a firmware chunk failed / short */
#define TVCAM_ERR_BOOT   -4  /* boot command failed (AIT only) */

#define TVCAM_AIT_INDEX       0x600
#define TVCAM_AIT_CMD_UPLOAD  0x03
#define TVCAM_AIT_CMD_FW      0x04
#define TVCAM_AIT_CHUNK_SIZE  32

/*
 * AIT cameras (VG-STC3000/4000/5000): class request bRequest=1,
 * wValue = command << 8, wIndex = 0x600. Firmware goes up in 32-byte
 * chunks, final chunk zero-padded, then a boot command.
 */
static inline int tvcam_ait_upload(tvcam_control_fn control, void *ctx,
				   const uint8_t *fw, size_t fw_len)
{
	const uint8_t req_type = TVCAM_REQ_DIR_OUT | TVCAM_REQ_TYPE_CLASS |
				 TVCAM_REQ_RECIP_DEVICE;
	uint8_t cmd[8] = { 0x01, 0x00, 0x03, 0, 0, 0, 0, 0 };

	if (!control || !fw || fw_len == 0)
		return TVCAM_ERR_ARG;

	if (control(ctx, req_type, 1, TVCAM_AIT_CMD_FW << 8, TVCAM_AIT_INDEX,
		    cmd, sizeof(cmd)) != (int)sizeof(cmd))
		return TVCAM_ERR_START;

	for (size_t off = 0; off < fw_len; off += TVCAM_AIT_CHUNK_SIZE) {
		uint8_t buf[TVCAM_AIT_CHUNK_SIZE];
		size_t n = fw_len - off;
		if (n > TVCAM_AIT_CHUNK_SIZE)
			n = TVCAM_AIT_CHUNK_SIZE;
		memset(buf, 0, sizeof(buf));
		memcpy(buf, fw + off, n);
		if (control(ctx, req_type, 1, TVCAM_AIT_CMD_UPLOAD << 8,
			    TVCAM_AIT_INDEX, buf,
			    TVCAM_AIT_CHUNK_SIZE) != TVCAM_AIT_CHUNK_SIZE)
			return TVCAM_ERR_CHUNK;
	}

	cmd[1] = 0x01; /* boot uploaded firmware */
	if (control(ctx, req_type, 1, TVCAM_AIT_CMD_FW << 8, TVCAM_AIT_INDEX,
		    cmd, sizeof(cmd)) != (int)sizeof(cmd))
		return TVCAM_ERR_BOOT;

	return TVCAM_OK;
}

#define TVCAM_MAX_REQ_FW     0xde
#define TVCAM_MAX_CHUNK_SIZE 4088

/*
 * MAX camera (VG-STC2000, MAX64380): vendor/interface requests.
 * Start is bRequest 0xdd with no data; chunks are bRequest 0xde,
 * 4088 bytes, chunk index split across wValue (high) / wIndex (low).
 * No explicit boot command - the chip starts once the image is in.
 */
static inline int tvcam_max_upload(tvcam_control_fn control, void *ctx,
				   const uint8_t *fw, size_t fw_len)
{
	const uint8_t req_type = TVCAM_REQ_DIR_OUT | TVCAM_REQ_TYPE_VENDOR |
				 TVCAM_REQ_RECIP_INTERFACE;

	if (!control || !fw || fw_len == 0)
		return TVCAM_ERR_ARG;

	if (control(ctx, req_type, TVCAM_MAX_REQ_FW - 1, 0, 0, NULL, 0) < 0)
		return TVCAM_ERR_START;

	uint32_t chunk = 0;
	for (size_t off = 0; off < fw_len; off += TVCAM_MAX_CHUNK_SIZE, chunk++) {
		uint8_t buf[TVCAM_MAX_CHUNK_SIZE];
		size_t n = fw_len - off;
		if (n > TVCAM_MAX_CHUNK_SIZE)
			n = TVCAM_MAX_CHUNK_SIZE;
		memset(buf, 0, sizeof(buf));
		memcpy(buf, fw + off, n);
		if (control(ctx, req_type, TVCAM_MAX_REQ_FW,
			    (uint16_t)(chunk >> 16), (uint16_t)(chunk & 0xffff),
			    buf, TVCAM_MAX_CHUNK_SIZE) != TVCAM_MAX_CHUNK_SIZE)
			return TVCAM_ERR_CHUNK;
	}

	return TVCAM_OK;
}

static inline int tvcam_upload(tvcam_control_fn control, void *ctx,
			       enum tvcam_type type,
			       const uint8_t *fw, size_t fw_len)
{
	return type == TVCAM_MAX ? tvcam_max_upload(control, ctx, fw, fw_len)
				 : tvcam_ait_upload(control, ctx, fw, fw_len);
}

/*
 * Cheap sanity check so a wrong/corrupt file is not pushed to the
 * camera. AIT images start with "AIT842SF"; the MAX image is a
 * U-Boot legacy uImage (magic 0x27051956, big-endian).
 */
static inline int tvcam_firmware_looks_valid(enum tvcam_type type,
					     const uint8_t *fw, size_t fw_len)
{
	if (!fw || fw_len < 64 * 1024 || fw_len > 4 * 1024 * 1024)
		return 0;
	if (type == TVCAM_AIT)
		return memcmp(fw, "AIT842SF", 8) == 0;
	return fw[0] == 0x27 && fw[1] == 0x05 && fw[2] == 0x19 && fw[3] == 0x56;
}

#ifdef __cplusplus
}
#endif

#endif /* TVCAM_CORE_H */
