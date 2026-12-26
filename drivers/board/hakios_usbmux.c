/* SPDX-License-Identifier: MIT */
/*
 * hakios_usbmux.c: SM8850 DWC3 Apple USB Mode 1 (0x05AC:0x12A8) /dev/hakios-usbmux bridge.
 *
 * Opt-in via boot-arg usb_apple=1 (or qcom-usb-debug=1). Strictly inherited-state on SM8850
 * (no unverified canoe-gcc clock/reset writes, zero PMIC writes). Exposes /dev/hakios-usbmux
 * for userland hakios_usbmuxd to multiplex TCP connections (lockdownd 62078, AFC, install, etc.).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/board/input.h>

#include "board.h"
#include "usbcdc/include/QcomXnuUsbDebug.h"

extern void RedwoodUSBMuxStart(void);
extern void RedwoodUSBMuxNotifyHost(bool connected);
extern int RedwoodUSBMuxIsHostNotified(void);

static LCK_GRP_DECLARE(usbmux_lck_grp, "hakios-usbmux");
static LCK_MTX_DECLARE(usbmux_lock, &usbmux_lck_grp);
static LCK_MTX_DECLARE(usbmux_worker_lock, &usbmux_lck_grp);

static int usbmux_major = -1;
static bool usbmux_started;
static bool usbmux_opened;
static volatile uint32_t usbmux_io_seq;
static volatile uint32_t usbmux_worker_kick;
static uint8_t usbmux_rx_bounce[16384];
static uint8_t usbmux_tx_bounce[16384];

static void
usbmux_on_io(void)
{
	__atomic_fetch_add(&usbmux_io_seq, 1u, __ATOMIC_RELEASE);
	wakeup((void *)&usbmux_io_seq);
}

static void
usbmux_wake_worker(void)
{
	__atomic_store_n(&usbmux_worker_kick, 1u, __ATOMIC_RELEASE);
	wakeup((void *)&usbmux_worker_kick);
}

static void
usbmux_worker_thread(__unused void *arg, __unused wait_result_t wr)
{
	int last_active = -1;

	for (;;) {
		int active = qcom_usb_mux_active();
		int busy = active || qcom_usb_mux_rx_pending() > 0 || qcom_usb_mux_tx_pending() > 0 ||
		    qcom_usb_debug_poll_active();

		qcom_usb_debug_poll();
		active = qcom_usb_mux_active();
		if (active != last_active) {
			last_active = active;
			RedwoodUSBMuxNotifyHost(active != 0);
		}
		if (__atomic_exchange_n(&usbmux_worker_kick, 0u, __ATOMIC_ACQ_REL) != 0u) {
			continue;
		}
		/* Active USB traffic: 1 ms pacing; idle/unplugged: 20 ms low-power backoff */
		lck_mtx_lock(&usbmux_worker_lock);
		if (__atomic_exchange_n(&usbmux_worker_kick, 0u, __ATOMIC_ACQ_REL) == 0u) {
			struct timespec ts = { .tv_sec = 0, .tv_nsec = (busy ? 1 : 20) * 1000 * 1000 };
			(void)msleep((void *)&usbmux_worker_kick, &usbmux_worker_lock, PZERO, "hkusbmux_wk", &ts);
		}
		lck_mtx_unlock(&usbmux_worker_lock);
	}
}

static int
usbmux_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&usbmux_lock);
	if (usbmux_opened) {
		lck_mtx_unlock(&usbmux_lock);
		return EBUSY;
	}
	usbmux_opened = true;
	lck_mtx_unlock(&usbmux_lock);
	usbmux_wake_worker();
	return 0;
}

static int
usbmux_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&usbmux_lock);
	usbmux_opened = false;
	lck_mtx_unlock(&usbmux_lock);
	return 0;
}

static int
usbmux_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	user_ssize_t resid = uio_resid(uio);
	size_t want, got;
	int error = 0;

	if (resid <= 0) {
		return 0;
	}
	want = (size_t)resid;
	if (want > sizeof(usbmux_rx_bounce)) {
		want = sizeof(usbmux_rx_bounce);
	}
	lck_mtx_lock(&usbmux_lock);
	for (;;) {
		got = qcom_usb_mux_read(usbmux_rx_bounce, want);
		if (got > 0) {
			break;
		}
		if (ioflag & IO_NDELAY) {
			lck_mtx_unlock(&usbmux_lock);
			return EAGAIN;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 20 * 1000 * 1000 };
		error = msleep((void *)&usbmux_io_seq, &usbmux_lock, PCATCH | PZERO, "hkusbmux_rx", &ts);
		if (error == EINTR || error == ERESTART) {
			lck_mtx_unlock(&usbmux_lock);
			return error;
		}
	}
	error = uiomove((caddr_t)usbmux_rx_bounce, (int)got, uio);
	lck_mtx_unlock(&usbmux_lock);
	usbmux_wake_worker();
	return error;
}

static int
usbmux_write(__unused dev_t dev, struct uio *uio, int ioflag)
{
	user_ssize_t resid = uio_resid(uio);
	size_t total, off = 0;
	int error = 0;

	if (resid <= 0) {
		return 0;
	}
	total = (size_t)resid;
	if (total > sizeof(usbmux_tx_bounce)) {
		total = sizeof(usbmux_tx_bounce);
	}
	lck_mtx_lock(&usbmux_lock);
	error = uiomove((caddr_t)usbmux_tx_bounce, (int)total, uio);
	if (error != 0) {
		lck_mtx_unlock(&usbmux_lock);
		return error;
	}
	while (off < total) {
		size_t put = qcom_usb_mux_write(usbmux_tx_bounce + off, total - off);
		if (put > 0) {
			off += put;
			usbmux_wake_worker();
			continue;
		}
		if (!qcom_usb_mux_active()) {
			error = ENOTCONN;
			break;
		}
		if (ioflag & IO_NDELAY) {
			error = off > 0 ? 0 : EAGAIN;
			break;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
		error = msleep((void *)&usbmux_io_seq, &usbmux_lock, PCATCH | PZERO, "hkusbmux_tx", &ts);
		if (error == EINTR || error == ERESTART) {
			break;
		}
		error = 0;
	}
	if (error == 0 && total > 0) {
		uint32_t mps = qcom_usb_mux_max_packet();
		if (mps > 0 && (total % mps) == 0) {
			qcom_usb_mux_request_zlp();
		}
	}
	lck_mtx_unlock(&usbmux_lock);
	usbmux_wake_worker();
	return error;
}

static struct cdevsw usbmux_cdevsw = {
	.d_open = usbmux_open,
	.d_close = usbmux_close,
	.d_read = usbmux_read,
	.d_write = usbmux_write,
	.d_ioctl = eno_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = NULL,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

SYSCTL_DECL(_kern_hakios);

static int
sysctl_usb_stats(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct qcom_usb_debug_status ds;
	struct qcom_usb_mux_stats ms;
	char buf[256];

	qcom_usb_debug_get_status(&ds);
	qcom_usb_mux_get_stats(&ms);
	snprintf(buf, sizeof(buf),
	    "started=%d phase=%u err=%u dma=%u bank=%u vbus=0x%x/%u mode=%u apple=%u active=%u host=%d mps=%u gen=%u rx=%llu tx=%llu resets=%llu drops=%llu",
	    usbmux_started ? 1 : 0, ds.phase, ds.error, ds.dma_mode, ds.domain_bank,
	    ds.vbus_saved, ds.vbus_owned,
	    ms.mode, ms.apple_mode, ms.active, RedwoodUSBMuxIsHostNotified(), ms.max_packet, ms.generation,
	    (unsigned long long)ms.rx_bytes, (unsigned long long)ms.tx_bytes,
	    (unsigned long long)ms.resets, (unsigned long long)ms.drops);
	return sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_stats, "A", "SM8850 DWC3 Apple USBMux status and counters");

static int
sysctl_usb_mode(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int val = (int)qcom_usb_get_mode();
	int err = sysctl_handle_int(oidp, &val, 0, req);

	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (!usbmux_started) {
		return ENXIO;
	}
	if (val != (int)QCOM_USB_MODE_DEBUG && val != (int)QCOM_USB_MODE_APPLE) {
		return EINVAL;
	}
	if (qcom_usb_mode_switch_begin() != 1) {
		return EBUSY;
	}
	if (qcom_usb_mode_switch_finish((uint32_t)val) != 1) {
		return EIO;
	}
	usbmux_wake_worker();
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_mode, "I", "SM8850 USB mode (0=debug, 1=Apple 0x05AC:0x12A8)");

static char usbmux_serial[48] = "000081500000000000000001";

static int
sysctl_usb_serial(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char val[48];
	strlcpy(val, usbmux_serial, sizeof(val));
	int err = sysctl_handle_string(oidp, val, sizeof(val), req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	strlcpy(usbmux_serial, val, sizeof(usbmux_serial));
	(void)qcom_usb_set_apple_serial(usbmux_serial);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_serial, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_serial, "A", "SM8850 Apple USB iSerialNumber (UDID without hyphens)");

/*
 * Why the USB controller is not this driver's, or NULL. The addresses are the SM8850's: no other SoC. usb=0: iOS leaves USB alone;
 * usb=1 and usb=2 give it to the log (usb_console.c). pandora, where this has not run yet: only with usb_apple=1.
 */
static const char *
usbmux_refused(void)
{
	uint32_t usb = 0, apple = 0;

	if (!hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		return "not an SM8850 board";
	}
	if (PE_parse_boot_argn("usb", &usb, sizeof(usb))) {
		if (usb == 0) {
			return "boot-arg usb=0";
		}
		if (usb == 1 || usb == 2) {
			return "the log has the controller, boot-arg usb=1";
		}
	}
	(void)PE_parse_boot_argn("usb_apple", &apple, sizeof(apple));
	if (apple != 1 && hakios_board_named("pandora")) {
		return "boot-arg usb_apple=1 is not there";
	}
	return NULL;
}

static int
hakios_usbmux_start_hw(bool want_apple)
{
	struct qcom_usb_debug_status ds;
	const char *refused;
	thread_t th;

	if (usbmux_started) {
		return 0;
	}
	refused = usbmux_refused();
	if (refused != NULL) {
		printf("usb: off (%s)\n", refused);
		return ENOTSUP;
	}
	if (!qcom_usb_debug_init()) {
		qcom_usb_debug_get_status(&ds);
		printf("usb: SM8850 DWC3 init refused/failed (phase=%u err=%u qcom=%u trace_a=0x%x trace_b=0x%x)\n",
		    ds.phase, ds.error, ds.qcom_result, ds.trace_a, ds.trace_b);
		return EIO;
	}
	usbmux_started = true;
	RedwoodUSBMuxStart();
	qcom_usb_mux_set_callbacks(usbmux_on_io, usbmux_wake_worker);
	(void)qcom_usb_set_apple_serial(usbmux_serial);

	if (want_apple) {
		if (qcom_usb_mode_switch_begin() == 1 && qcom_usb_mode_switch_finish(QCOM_USB_MODE_APPLE) == 1) {
			printf("usb: SM8850 DWC3 active in Apple Mode 1 (0x05AC:0x12A8, serial=%s)\n", usbmux_serial);
		} else {
			printf("usb: SM8850 DWC3 active in Debug Mode (Apple Mode switch deferred)\n");
		}
	} else {
		printf("usb: SM8850 DWC3 active in Debug Mode\n");
	}

	if (usbmux_major < 0) {
		usbmux_major = cdevsw_add(-1, &usbmux_cdevsw);
		if (usbmux_major >= 0) {
			(void)devfs_make_node(makedev(usbmux_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-usbmux");
			printf("usb: /dev/hakios-usbmux ready (major %d)\n", usbmux_major);
		}
	}
	if (kernel_thread_start(usbmux_worker_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
	return 0;
}

static int
sysctl_usb_enable(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int val = usbmux_started ? 1 : usbmux_refused() == NULL ? 0 : -1;       /* (-1: libhakios-lockdown does nothing) */
	int err = sysctl_handle_int(oidp, &val, 0, req);

	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (val == 1 || val == 2) {
		return hakios_usbmux_start_hw(val == 2);
	}
	return EINVAL;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_enable, "I", "Bring up SM8850 USB at runtime (1=debug, 2=Apple 0x05AC:0x12A8); -1: not to be had");

void
hakios_usbmux_init(void)
{
	uint32_t apple = 0, dbg = 0;

	(void)PE_parse_boot_argn("usb_apple", &apple, sizeof(apple));
	(void)PE_parse_boot_argn("qcom-usb-debug", &dbg, sizeof(dbg));
	if (apple != 1 && dbg != 1) {
		printf("usb: SM8850 DWC3 deferred (write kern.hakios.usb_enable=2 to start)\n");
		return;
	}
	(void)hakios_usbmux_start_hw(apple == 1);
}
