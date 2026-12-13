/*
 * Firmware loader for Samsung VG-STC TV cameras (Windows).
 *
 * Based on Ondrej Zary's Linux loader (GPL-3.0). The cameras hold only
 * a bootloader; firmware must be uploaded to RAM on every plug-in,
 * after which the camera re-enumerates as a standard UVC webcam.
 *
 * Modes:
 *   (default)            load firmware to any connected camera, once
 *   --watch              stay running, auto-load on every plug-in
 *   --install-service    install --watch as an auto-start Windows
 *                        service (admin, once) - no manual runs after
 *   --uninstall-service  remove the service (admin)
 *   --service            internal: service entry point
 *
 * One-time prerequisite: the bootloader device must be bound to the
 * WinUSB driver (e.g. with Zadig) so libusb can talk to it. See
 * README-WINDOWS.md - bind ONLY the bootloader PIDs
 * (04e8:2059/205c/2061/2065), never the loaded UVC PIDs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>

#include <windows.h>
#include <cfgmgr32.h>
#include <libusb.h>

#include "tvcam_core.h"

#define VERSION "2.0.0"
#define SERVICE_NAME "VGSTCFWLoader"
#define SERVICE_DISPLAY "Samsung VG-STC Camera Firmware Loader"

/* ------------------------------------------------------------------ */
/* Logging: console always, plus %ProgramData% log in watch/service.  */
/* ------------------------------------------------------------------ */
static FILE *g_log_file;

static void log_msg(const char *fmt, ...)
{
	char msg[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	SYSTEMTIME st;
	GetLocalTime(&st);
	printf("[%02d:%02d:%02d] %s\n", st.wHour, st.wMinute, st.wSecond, msg);
	fflush(stdout);
	if (g_log_file) {
		fprintf(g_log_file, "%04d-%02d-%02d %02d:%02d:%02d %s\n",
			st.wYear, st.wMonth, st.wDay,
			st.wHour, st.wMinute, st.wSecond, msg);
		fflush(g_log_file);
	}
}

static void open_log_file(void)
{
	char dir[MAX_PATH], path[MAX_PATH];
	const char *program_data = getenv("ProgramData");
	if (!program_data)
		program_data = "C:\\ProgramData";
	snprintf(dir, sizeof(dir), "%s\\VG-STC-FWLoader", program_data);
	CreateDirectoryA(dir, NULL);
	snprintf(path, sizeof(path), "%s\\loader.log", dir);
	/* crude rotation: start fresh past ~1 MB */
	WIN32_FILE_ATTRIBUTE_DATA attr;
	if (GetFileAttributesExA(path, GetFileExInfoStandard, &attr) &&
	    attr.nFileSizeHigh == 0 && attr.nFileSizeLow > 1024 * 1024)
		DeleteFileA(path);
	g_log_file = fopen(path, "a");
}

/* ------------------------------------------------------------------ */
/* Paths                                                              */
/* ------------------------------------------------------------------ */
static char g_firmware_dir[MAX_PATH]; /* empty = <exe dir>\firmware */

static int exe_dir(char *out, size_t out_len)
{
	DWORD n = GetModuleFileNameA(NULL, out, (DWORD)out_len);
	if (n == 0 || n >= out_len)
		return 0;
	char *slash = strrchr(out, '\\');
	if (!slash)
		return 0;
	*slash = '\0';
	return 1;
}

static int firmware_path(const struct tvcam_camera *cam, char *out,
			 size_t out_len)
{
	if (g_firmware_dir[0]) {
		snprintf(out, out_len, "%s\\%s", g_firmware_dir, cam->firmware);
		return 1;
	}
	char dir[MAX_PATH];
	if (!exe_dir(dir, sizeof(dir)))
		return 0;
	/* preferred layout: firmware\ next to the exe */
	snprintf(out, out_len, "%s\\firmware\\%s", dir, cam->firmware);
	if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES)
		return 1;
	/* fallback: firmware file next to the exe itself */
	snprintf(out, out_len, "%s\\%s", dir, cam->firmware);
	return 1;
}

static uint8_t *read_whole_file(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size <= 0) {
		fclose(f);
		return NULL;
	}
	uint8_t *buf = (uint8_t *)malloc((size_t)size);
	if (!buf || fread(buf, 1, (size_t)size, f) != (size_t)size) {
		free(buf);
		fclose(f);
		return NULL;
	}
	fclose(f);
	*out_len = (size_t)size;
	return buf;
}

/* ------------------------------------------------------------------ */
/* libusb transport for tvcam_core                                    */
/* ------------------------------------------------------------------ */
struct usb_ctx {
	libusb_device_handle *handle;
	unsigned int timeout_ms;
	int last_error;
};

static int usb_control(void *ctx, uint8_t bm_request_type, uint8_t b_request,
		       uint16_t w_value, uint16_t w_index,
		       const uint8_t *data, uint16_t length)
{
	struct usb_ctx *u = (struct usb_ctx *)ctx;
	int ret = libusb_control_transfer(u->handle, bm_request_type, b_request,
					  w_value, w_index,
					  (unsigned char *)data, length,
					  u->timeout_ms);
	if (ret < 0)
		u->last_error = ret;
	return ret;
}

static const char *stage_name(int rc)
{
	switch (rc) {
	case TVCAM_ERR_START: return "start command";
	case TVCAM_ERR_CHUNK: return "firmware chunk upload";
	case TVCAM_ERR_BOOT:  return "boot command";
	case TVCAM_ERR_ARG:   return "invalid firmware";
	default:              return "upload";
	}
}

/* Poll until the camera re-enumerates with its loaded (UVC) PID. */
static int wait_for_loaded(libusb_context *ctx, uint16_t loaded_product,
			   int timeout_ms)
{
	if (!loaded_product) {
		Sleep(1000); /* loaded PID unknown (VG-STC3000): just settle */
		return -1;
	}
	for (int waited = 0; waited < timeout_ms; waited += 250) {
		libusb_device **list = NULL;
		ssize_t cnt = libusb_get_device_list(ctx, &list);
		int found = 0;
		for (ssize_t i = 0; i < cnt && !found; i++) {
			struct libusb_device_descriptor desc;
			if (libusb_get_device_descriptor(list[i], &desc) == 0 &&
			    desc.idVendor == 0x04e8 &&
			    desc.idProduct == loaded_product)
				found = 1;
		}
		if (cnt >= 0)
			libusb_free_device_list(list, 1);
		if (found)
			return 1;
		Sleep(250);
	}
	return 0;
}

struct scan_result {
	int found;
	int loaded;
	int failed;
};

static struct scan_result scan_and_load(int quiet_if_none)
{
	struct scan_result result = { 0, 0, 0 };
	libusb_context *ctx = NULL;

	if (libusb_init(&ctx) < 0) {
		log_msg("ERROR: failed to initialise libusb");
		result.failed++;
		return result;
	}

	libusb_device **list = NULL;
	ssize_t cnt = libusb_get_device_list(ctx, &list);
	if (cnt < 0) {
		log_msg("ERROR: could not list USB devices: %s",
			libusb_strerror((int)cnt));
		result.failed++;
		libusb_exit(ctx);
		return result;
	}

	for (ssize_t i = 0; i < cnt; i++) {
		struct libusb_device_descriptor desc;
		if (libusb_get_device_descriptor(list[i], &desc) != 0)
			continue;
		const struct tvcam_camera *cam =
			tvcam_find_camera(desc.idVendor, desc.idProduct);
		if (!cam)
			continue;
		result.found++;
		log_msg("Found %s (04e8:%04x) in bootloader mode",
			cam->name, cam->product);

		char path[MAX_PATH] = "";
		size_t fw_len = 0;
		uint8_t *fw = NULL;
		if (firmware_path(cam, path, sizeof(path)))
			fw = read_whole_file(path, &fw_len);
		if (!fw) {
			log_msg("ERROR: cannot read firmware file %s", path);
			result.failed++;
			continue;
		}
		if (!tvcam_firmware_looks_valid(cam->type, fw, fw_len)) {
			log_msg("ERROR: %s does not look like %s firmware "
				"(%zu bytes) - refusing to upload",
				path, cam->name, fw_len);
			free(fw);
			result.failed++;
			continue;
		}

		libusb_device_handle *handle = NULL;
		int err = libusb_open(list[i], &handle);
		if (err != 0) {
			log_msg("ERROR: cannot open %s: %s. Is the "
				"bootloader bound to WinUSB (Zadig)? "
				"See README-WINDOWS.md",
				cam->name, libusb_strerror(err));
			free(fw);
			result.failed++;
			continue;
		}

		int claimed = libusb_claim_interface(handle, 0) == 0;
		if (!claimed)
			log_msg("Note: could not claim interface 0, "
				"trying control transfers anyway");

		struct usb_ctx u = { handle,
				     cam->type == TVCAM_MAX ? 5000u : 1000u,
				     0 };
		int rc = tvcam_upload(usb_control, &u, cam->type, fw, fw_len);
		free(fw);
		if (claimed)
			libusb_release_interface(handle, 0);
		libusb_close(handle);

		if (rc != TVCAM_OK) {
			/* The boot command can race the disconnect as
			 * the camera re-enumerates; if the loaded PID
			 * shows up, it worked. */
			if (rc == TVCAM_ERR_BOOT && cam->loaded_product &&
			    wait_for_loaded(ctx, cam->loaded_product,
					    6000) == 1) {
				log_msg("%s firmware loaded - camera is "
					"up as UVC device 04e8:%04x",
					cam->name, cam->loaded_product);
				result.loaded++;
				continue;
			}
			log_msg("ERROR: %s upload failed at %s: %s",
				cam->name, stage_name(rc),
				u.last_error ? libusb_strerror(u.last_error)
					     : "short transfer");
			result.failed++;
			continue;
		}

		int verified = wait_for_loaded(ctx, cam->loaded_product, 6000);
		if (verified == 1)
			log_msg("%s firmware loaded - camera is up as "
				"UVC device 04e8:%04x",
				cam->name, cam->loaded_product);
		else if (verified == 0)
			log_msg("WARNING: %s upload sent but camera did "
				"not re-enumerate as 04e8:%04x within 6s",
				cam->name, cam->loaded_product);
		else
			log_msg("%s firmware loaded (loaded PID unknown, "
				"check your camera app)", cam->name);
		result.loaded++;
	}

	libusb_free_device_list(list, 1);
	libusb_exit(ctx);

	if (result.found == 0 && !quiet_if_none)
		log_msg("No supported Samsung TV camera in bootloader "
			"mode found (already loaded, or not plugged in)");
	return result;
}

/* ------------------------------------------------------------------ */
/* Watch mode: device-arrival notifications -> auto-load              */
/* ------------------------------------------------------------------ */
static HANDLE g_arrival_event;
static HANDLE g_stop_event;

/* GUID_DEVINTERFACE_USB_DEVICE */
static const GUID USB_DEVICE_GUID = {
	0xA5DCBF10, 0x6530, 0x11D2,
	{ 0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED }
};

static DWORD CALLBACK device_notify(HCMNOTIFICATION, PVOID,
				    CM_NOTIFY_ACTION action,
				    PCM_NOTIFY_EVENT_DATA, DWORD)
{
	if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL)
		SetEvent(g_arrival_event);
	return ERROR_SUCCESS;
}

static int run_watch(void)
{
	g_arrival_event = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (!g_stop_event)
		g_stop_event = CreateEventA(NULL, TRUE, FALSE, NULL);

	CM_NOTIFY_FILTER filter;
	memset(&filter, 0, sizeof(filter));
	filter.cbSize = sizeof(filter);
	filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
	filter.u.DeviceInterface.ClassGuid = USB_DEVICE_GUID;

	HCMNOTIFICATION notify = NULL;
	CONFIGRET cr = CM_Register_Notification(&filter, NULL, device_notify,
						&notify);
	if (cr != CR_SUCCESS)
		log_msg("WARNING: device notifications unavailable "
			"(CONFIGRET %lu); only the initial scan will run",
			(unsigned long)cr);

	log_msg("Watching for Samsung VG-STC cameras - firmware will "
		"load automatically on plug-in");
	scan_and_load(0);

	HANDLE handles[2] = { g_stop_event, g_arrival_event };
	for (;;) {
		DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
		if (wait == WAIT_OBJECT_0)
			break;
		if (wait != WAIT_OBJECT_0 + 1)
			break;
		Sleep(800); /* let enumeration settle */
		ResetEvent(g_arrival_event);
		scan_and_load(1);
	}

	if (notify)
		CM_Unregister_Notification(notify);
	log_msg("Watcher stopped");
	return 0;
}

static BOOL WINAPI console_ctrl(DWORD type)
{
	if (type == CTRL_C_EVENT || type == CTRL_CLOSE_EVENT) {
		if (g_stop_event)
			SetEvent(g_stop_event);
		return TRUE;
	}
	return FALSE;
}

/* ------------------------------------------------------------------ */
/* Windows service                                                    */
/* ------------------------------------------------------------------ */
static SERVICE_STATUS_HANDLE g_status_handle;

static void report_status(DWORD state)
{
	SERVICE_STATUS status;
	memset(&status, 0, sizeof(status));
	status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
	status.dwCurrentState = state;
	status.dwControlsAccepted =
		state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP : 0;
	status.dwWaitHint = 3000;
	if (g_status_handle)
		SetServiceStatus(g_status_handle, &status);
}

static DWORD WINAPI service_ctrl(DWORD control, DWORD, LPVOID, LPVOID)
{
	if (control == SERVICE_CONTROL_STOP ||
	    control == SERVICE_CONTROL_SHUTDOWN) {
		report_status(SERVICE_STOP_PENDING);
		if (g_stop_event)
			SetEvent(g_stop_event);
	}
	return NO_ERROR;
}

static void WINAPI service_main(DWORD, LPSTR *)
{
	g_stop_event = CreateEventA(NULL, TRUE, FALSE, NULL);
	g_status_handle = RegisterServiceCtrlHandlerExA(
		SERVICE_NAME, service_ctrl, NULL);
	report_status(SERVICE_RUNNING);
	open_log_file();
	log_msg("Service started (v%s)", VERSION);
	run_watch();
	report_status(SERVICE_STOPPED);
}

static int install_service(void)
{
	char exe[MAX_PATH], cmd[MAX_PATH + 32];
	if (!GetModuleFileNameA(NULL, exe, sizeof(exe))) {
		log_msg("ERROR: cannot determine exe path");
		return 1;
	}
	snprintf(cmd, sizeof(cmd), "\"%s\" --service", exe);

	SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
	if (!scm) {
		log_msg("ERROR: OpenSCManager failed (%lu) - run as "
			"Administrator", GetLastError());
		return 1;
	}
	SC_HANDLE svc = CreateServiceA(
		scm, SERVICE_NAME, SERVICE_DISPLAY,
		SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
		SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd,
		NULL, NULL, NULL, NULL, NULL);
	if (!svc && GetLastError() == ERROR_SERVICE_EXISTS) {
		svc = OpenServiceA(scm, SERVICE_NAME, SERVICE_ALL_ACCESS);
		if (svc)
			ChangeServiceConfigA(svc, SERVICE_WIN32_OWN_PROCESS,
					     SERVICE_AUTO_START,
					     SERVICE_ERROR_NORMAL, cmd,
					     NULL, NULL, NULL, NULL, NULL,
					     SERVICE_DISPLAY);
	}
	if (!svc) {
		log_msg("ERROR: CreateService failed (%lu)", GetLastError());
		CloseServiceHandle(scm);
		return 1;
	}
	SERVICE_DESCRIPTIONA desc = {
		(char *)"Uploads RAM firmware to Samsung VG-STC TV "
			"cameras on plug-in so they work as UVC webcams."
	};
	ChangeServiceConfig2A(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
	if (!StartServiceA(svc, 0, NULL) &&
	    GetLastError() != ERROR_SERVICE_ALREADY_RUNNING)
		log_msg("Note: service installed but start failed (%lu); "
			"it will start on next boot", GetLastError());
	else
		log_msg("Service installed and running. Firmware now "
			"loads automatically on plug-in and at boot.");
	log_msg("Log: %%ProgramData%%\\VG-STC-FWLoader\\loader.log");
	CloseServiceHandle(svc);
	CloseServiceHandle(scm);
	return 0;
}

static int uninstall_service(void)
{
	SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
	if (!scm) {
		log_msg("ERROR: OpenSCManager failed (%lu) - run as "
			"Administrator", GetLastError());
		return 1;
	}
	SC_HANDLE svc = OpenServiceA(scm, SERVICE_NAME, SERVICE_ALL_ACCESS);
	if (!svc) {
		log_msg("Service not installed");
		CloseServiceHandle(scm);
		return 0;
	}
	SERVICE_STATUS status;
	ControlService(svc, SERVICE_CONTROL_STOP, &status);
	int ok = DeleteService(svc) != 0;
	log_msg(ok ? "Service removed" : "ERROR: DeleteService failed (%lu)",
		GetLastError());
	CloseServiceHandle(svc);
	CloseServiceHandle(scm);
	return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
static void usage(void)
{
	printf("Samsung VG-STC TV camera firmware loader v%s\n\n"
	       "  firmwareloader.exe                    load once\n"
	       "  firmwareloader.exe --watch            auto-load on plug-in (foreground)\n"
	       "  firmwareloader.exe --install-service  auto-load forever (admin, once)\n"
	       "  firmwareloader.exe --uninstall-service\n"
	       "  firmwareloader.exe --firmware-dir DIR firmware location override\n\n"
	       "Firmware is read from <exe dir>\\firmware\\ by default.\n"
	       "One-time setup (WinUSB binding) is in README-WINDOWS.md.\n",
	       VERSION);
}

int main(int argc, char *argv[])
{
	enum { MODE_ONCE, MODE_WATCH, MODE_SERVICE,
	       MODE_INSTALL, MODE_UNINSTALL } mode = MODE_ONCE;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--watch"))
			mode = MODE_WATCH;
		else if (!strcmp(argv[i], "--service"))
			mode = MODE_SERVICE;
		else if (!strcmp(argv[i], "--install-service"))
			mode = MODE_INSTALL;
		else if (!strcmp(argv[i], "--uninstall-service"))
			mode = MODE_UNINSTALL;
		else if (!strcmp(argv[i], "--firmware-dir") && i + 1 < argc)
			snprintf(g_firmware_dir, sizeof(g_firmware_dir),
				 "%s", argv[++i]);
		else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			usage();
			return 0;
		} else if (!strcmp(argv[i], "--version")) {
			printf("%s\n", VERSION);
			return 0;
		} else {
			fprintf(stderr, "Unknown option: %s\n", argv[i]);
			usage();
			return 1;
		}
	}

	switch (mode) {
	case MODE_INSTALL:
		return install_service();
	case MODE_UNINSTALL:
		return uninstall_service();
	case MODE_SERVICE: {
		SERVICE_TABLE_ENTRYA table[] = {
			{ (char *)SERVICE_NAME, service_main },
			{ NULL, NULL }
		};
		if (!StartServiceCtrlDispatcherA(table)) {
			fprintf(stderr, "--service must be started by "
					"the service manager; use "
					"--install-service or --watch\n");
			return 1;
		}
		return 0;
	}
	case MODE_WATCH:
		open_log_file();
		g_stop_event = CreateEventA(NULL, TRUE, FALSE, NULL);
		SetConsoleCtrlHandler(console_ctrl, TRUE);
		return run_watch();
	case MODE_ONCE:
	default: {
		struct scan_result r = scan_and_load(0);
		if (r.failed > 0)
			return 1;
		if (r.loaded == 0)
			return 2;
		return 0;
	}
	}
}
