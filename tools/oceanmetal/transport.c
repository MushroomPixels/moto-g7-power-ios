/*
 * OceanMetal's GPU transport (docs/metal-apps.md section 2): one interface,
 * two ways into the same kernel client code.
 *
 *   dev  /dev/oceangpu, open + ioctl (docs/gpu-uapi.md): what backboardd and
 *        the test tools use today.
 *   uc   an IOKit user client of the IOAcceleratorES service ("sgx", made by
 *        SweetFramebuffer), IOServiceOpen type OGPU_UC_TYPE; ioctl number N is
 *        external method N with the ioctl's structure (xnu 2130, om_tx.h). This
 *        is the route a sandboxed app takes on a kernel with a real app sandbox:
 *        the container profile allows IOKit user clients of the accelerator to
 *        Metal clients and denies arbitrary device nodes.
 *
 * The rest of the driver keeps calling ioctl(g_fd, ...): om_obj.h maps those
 * calls to om_tx_ioctl, and g_fd is either the descriptor or OM_TX_UC_FD.
 * OCEANMETAL_TRANSPORT=dev|uc|auto (default auto: dev first, then the user
 * client when the node refuses the process or is missing).
 * SPDX-License-Identifier: MIT
 */
#define OM_TX_SELF 1            /* om_obj.h: no ioctl -> om_tx_ioctl mapping in this file */
#include "om_obj.h"
#include "om_tx.h"

#define OM_TX_UC_FD     0x3f000000      /* g_fd while the user client is the transport */
#define OM_EPERM        1
#define OM_ENOENT       2
#define OM_EACCES       13

static int g_kind = OM_TX_NONE;
static mach_port_t g_conn;
static uint32_t g_uc_logged, g_dev_logged;

int om_tx_kind(void) { return g_kind; }

const char *
om_tx_name(void)
{
	return g_kind == OM_TX_UC ? "IOAcceleratorES user client" : g_kind == OM_TX_DEV ? "/dev/oceangpu" : "none";
}

/* 0 auto, 1 dev only, 2 uc only */
static int
tx_mode(void)
{
	const char *e = getenv("OCEANMETAL_TRANSPORT");
	if (e && om_streq(e, "dev")) {
		return 1;
	}
	if (e && om_streq(e, "uc")) {
		return 2;
	}
	return 0;
}

static int
seterr(int e)
{
	*__error() = e;
	return -1;
}

/* IOReturn of an external method -> errno */
static int
uc_errno(kern_return_t kr)
{
	uint32_t r = (uint32_t)kr;
	if ((r & OGPU_UC_ERR_MASK) == OGPU_UC_ERR_BASE) {
		return (int)(r & 0xfffu);
	}
	switch (r) {
	case 0x10000003u:       /* MACH_SEND_INVALID_DEST: the connection is gone */
	case 0xe00002c0u:       /* kIOReturnNoDevice */
	case 0xe00002cdu:       /* kIOReturnNotOpen */
	case 0xe00002edu:       /* kIOReturnOffline */
		return OM_EBADF;
	case 0xe00002c1u:       /* kIOReturnNotPrivileged */
	case 0xe00002e2u:       /* kIOReturnNotPermitted */
		return OM_EPERM;
	case 0xe00002bdu:       /* kIOReturnNoMemory */
	case 0xe00002beu:       /* kIOReturnNoResources */
		return OM_ENOMEM;
	case 0xe00002c2u:       /* kIOReturnBadArgument */
		return OM_EINVAL;
	case 0xe00002c7u:       /* kIOReturnUnsupported */
		return OM_ENOTTY;
	case 0xe00002d5u:       /* kIOReturnBusy */
		return 16;      /* EBUSY */
	case 0xe00002d6u:       /* kIOReturnTimeout */
		return OM_ETIMEDOUT;
	default:
		return OM_EIO;
	}
}

static int
uc_open(void)
{
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
	if (svc == 0) {
		if (g_uc_logged++ == 0) {
			om_log("transport: no IOAcceleratorES service: ", "no user client");
		}
		return seterr(OM_ENOENT);
	}
	mach_port_t conn = 0;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self_, OGPU_UC_TYPE, &conn);
	(void)IOObjectRelease(svc);
	if (kr != 0 || conn == 0) {
		if (g_uc_logged++ < 4) {
			logf2("transport: IOServiceOpen(IOAcceleratorES, 'OGPU') refused (logged 4 times)", ": kr ",
			    (uint32_t)kr, ", errno ", (uint64_t)uc_errno(kr));
		}
		return seterr(kr ? uc_errno(kr) : OM_EIO);
	}
	if (g_conn) {
		(void)IOServiceClose(g_conn);   /* an earlier, dead connection (om_gpu_reopen) */
	}
	g_conn = conn;
	g_kind = OM_TX_UC;
	om_log("transport: GPU client through the IOAcceleratorES user client", NULL);
	return OM_TX_UC_FD;
}

int
om_tx_open(void)
{
	int mode = tx_mode();
	if (mode != 2) {
		int fd = open("/dev/oceangpu", O_RDWR | O_CLOEXEC);
		if (fd >= 0) {
			g_kind = OM_TX_DEV;
			return fd;
		}
		int e = *__error();
		if (g_dev_logged++ == 0) {
			logf2(mode == 1 ? "transport: cannot open /dev/oceangpu (OCEANMETAL_TRANSPORT=dev)"
					: "transport: cannot open /dev/oceangpu, trying the IOAcceleratorES user client",
			    ": errno ", (uint64_t)e, NULL, 0);
		}
		if (mode == 1 || !(e == OM_EPERM || e == OM_EACCES || e == OM_ENOENT || e == OM_ENXIO)) {
			return seterr(e);
		}
	}
	return uc_open();
}

int
om_tx_close(int fd)
{
	if (fd == OM_TX_UC_FD) {
		if (g_conn) {
			(void)IOServiceClose(g_conn);   /* the kernel's clientClose frees the client's buffers */
			g_conn = 0;
		}
		g_kind = OM_TX_NONE;
		return 0;
	}
	g_kind = OM_TX_NONE;
	return close(fd);
}

int
om_tx_ioctl(int fd, unsigned long req, void *arg)
{
	if (fd != OM_TX_UC_FD) {
		return ioctl(fd, req, arg);
	}
	if (g_conn == 0) {
		return seterr(OM_EBADF);
	}
	uint32_t r = (uint32_t)req;
	size_t len = (r >> 16) & 0x1fffu;
	size_t outlen = len;
	const void *in = (r & OGPU_IN) ? arg : NULL;
	void *out = (r & OGPU_OUT) ? arg : NULL;
	kern_return_t kr = IOConnectCallStructMethod(g_conn, r & 0xffu, in, in ? len : 0, out, out ? &outlen : NULL);
	if (kr != 0) {
		return seterr(uc_errno(kr));
	}
	return 0;
}

/* ------------------------------------------------------------ the surface fence for CPU readers */

void
om_tx_surf_wait(void *surf)
{
	static uint32_t nlog, nslow, nunsup;
	if (surf == NULL || g_fd < 0 || g_api < OGPU_API_SURF_WAIT || nunsup) {
		return;
	}
	/* INVAL: the copy reads through this process's (cached) mapping of the surface; clean +
	 * invalidate once the other client's GPU write is done, so no line fetched meanwhile is read */
	struct ogpu_surf_wait w = { IOSurfaceGetID(surf), 100, OGPU_SURF_WAIT_WRITE | OGPU_SURF_WAIT_INVAL,
				    OGPU_WAIT_BUSY, 0, 0 };
	uint64_t t0 = mach_absolute_time();
	if (om_tx_ioctl(g_fd, OGPU_SURF_WAIT, &w) != 0) {
		if (*__error() == OM_ENOTTY && nunsup++ == 0) {
			om_log("OGPU_SURF_WAIT: not supported by this kernel: CPU reads of IOSurfaces are not fenced", NULL);
		}
		return;
	}
	if (w.seq != 0 && nlog < 8) {
		nlog++;
		struct mach_timebase_info tb = { 1, 1 };
		(void)mach_timebase_info(&tb);
		uint64_t us = (mach_absolute_time() - t0) * tb.numer / tb.denom / 1000u;
		struct line l;
		line_begin(&l);
		put_s(&l, "surface fence: IOSurface ");
		put_u(&l, w.surface_id);
		put_s(&l, " waited for its last GPU write, submit ");
		put_u(&l, w.seq);
		put_s(&l, ": ");
		put_u(&l, us);
		put_s(&l, " us (the first 8)");
		line_emit(&l);
	}
	if (w.result == OGPU_WAIT_BUSY && nslow++ < 8) {
		logf2("surface fence: IOSurface still written by the GPU after 100 ms: read anyway", ": submit ", w.seq,
		    ", done ", w.done);
	}
}
