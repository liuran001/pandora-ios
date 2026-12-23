/*
 * Host test for fs/apfs/apfs_device.h: what holds the device of an APFS volume (boot-arg apfs_devref), over a counted
 * vnode, on every way through a mount and an unmount, and what the unmount of /dev at a restart makes of it.
 * The idea of the counted device from iola1999/hackios-xnu-kernel @8df78e8 (tools/tests/test-apfs-device-lifetime.py).
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

typedef struct vnode { int io, users, opens; bool anonymous; } *vnode_t;
typedef void *vfs_context_t;
#ifndef FREAD
#define FREAD 1
#endif

static int open_error, ref_error, closes;
static bool held;                       /* one of our volumes has the device */

#define vnode_specrdev(vp) ((void)(vp), 7)
static bool apfs_device_held(int rdev) { return rdev == 7 && held; }
static int VNOP_OPEN(vnode_t vp, int mode, vfs_context_t ctx)
{
	(void)mode; (void)ctx;
	CHECK(vp->io > 0, "opened without an iocount");
	if (open_error) {
		return open_error;
	}
	vp->opens++;
	return 0;
}
static int VNOP_CLOSE(vnode_t vp, int mode, vfs_context_t ctx)
{
	(void)mode; (void)ctx;
	CHECK(vp->io > 0 && vp->opens > 0, "closed with io %d opens %d", vp->io, vp->opens);
	vp->opens--;
	closes++;
	return 0;
}
static int vnode_ref(vnode_t vp)
{
	CHECK(vp->io > 0, "a usecount taken without an iocount");
	if (ref_error) {
		return ref_error;
	}
	vp->users++;
	return 0;
}
static void vnode_rele(vnode_t vp) { CHECK(vp->io > 0 && vp->users > 0, "io %d users %d", vp->io, vp->users); vp->users--; }
static void vnode_put(vnode_t vp) { CHECK(vp->io > 0, "io %d", vp->io); vp->io--; }
static int vnode_getalways(vnode_t vp) { CHECK(vp->users > 0, "users %d", vp->users); vp->io++; return 0; }

#include "miscfs/apfs/apfs_device.h"

struct volume { bool mounted, ref, shared; };

/* apfs_mount()'s and apfs_unmount()'s use of it */
static int
mount_volume(struct volume *v, vnode_t vp, bool ref, int mount_error)
{
	bool shared;
	int error;

	vp->io++;                               /* vnode_lookup() */
	error = apfs_device_open(vp, NULL, &ref, &shared);
	if (error == 0) {
		error = mount_error;
		if (error == 0) {
			*v = (struct volume){ true, ref, shared };
			apfs_device_mounted(vp, ref);
		} else {
			apfs_device_close(vp, NULL, ref, shared);
		}
	}
	if (error != 0) {
		vnode_put(vp);
	}
	return error;
}
static void
unmount_volume(struct volume *v, vnode_t vp)
{
	apfs_device_unmounted(vp, NULL, v->ref, v->shared);
	v->mounted = false;
}

/* vflush(/dev, FORCECLOSE) for this vnode (bsd/vfs/vfs_subr.c): false if it would wait in vnode_drain() for ever */
static bool
flush_dev(vnode_t vp)
{
	if (vp->users == 0) {
		return vp->io == 0;             /* vnode_reclaim_internal(): waits until only its own iocount is left */
	}
	vp->anonymous = true;                   /* vclean(vp, 0), then the plain device's operations */
	return true;
}

#define IDLE(vp) ((vp)->io == 0 && (vp)->users == 0 && (vp)->opens == 0)
#define SHOW(vp) "io %d users %d opens %d", (vp)->io, (vp)->users, (vp)->opens

int
main(void)
{
	for (int ref = 0; ref <= 1; ref++) {
		struct vnode d = { 0 };
		struct volume system = { 0 }, cryptex = { 0 };

		/* the system volume, then another container of the same device, twice (once it fails) */
		held = false; open_error = 0; ref_error = 0; closes = 0;
		CHECK(mount_volume(&system, &d, ref, 0) == 0 && !system.shared, "first mount");
		CHECK(d.io == !ref && d.users == ref && d.opens == 1, SHOW(&d));
		held = true; open_error = EBUSY;
		CHECK(mount_volume(&cryptex, &d, ref, EIO) == EIO, "a mount that fails");
		CHECK(d.io == !ref && d.users == ref && d.opens == 1, SHOW(&d));
		CHECK(mount_volume(&cryptex, &d, ref, 0) == 0 && cryptex.shared, "a shared mount");
		CHECK(d.io == 2 * !ref && d.users == 2 * ref && d.opens == 1, SHOW(&d));

		/* a restart: the cryptex, /dev, the system volume */
		unmount_volume(&cryptex, &d);
		CHECK(d.opens == 1 && closes == 0, "the shared one does not close it");
		CHECK(flush_dev(&d) == (ref == 1), "apfs_devref=%d: /dev's unmount %s", ref, ref ? "waits" : "did not wait: the model is wrong");
		CHECK(!ref || (d.anonymous && d.opens == 1), "still open for the system volume");
		unmount_volume(&system, &d);
		CHECK(IDLE(&d) && closes == 1, SHOW(&d));

		/* ways to fail, nothing left behind */
		held = false; open_error = EBUSY;
		CHECK(mount_volume(&system, &d, ref, 0) == EBUSY && IDLE(&d), SHOW(&d));        /* somebody else's */
		held = true; open_error = ENXIO;
		CHECK(mount_volume(&system, &d, ref, 0) == ENXIO && IDLE(&d), SHOW(&d));
		held = false; open_error = 0;
		CHECK(mount_volume(&system, &d, ref, EINVAL) == EINVAL && IDLE(&d), SHOW(&d));
		CHECK(closes == 2, "closed after a mount that failed: %d", closes);
	}

	/* the usecount refused: held as without the boot-arg, and given back so */
	{
		struct vnode d = { 0 };
		struct volume v = { 0 };

		held = false; open_error = 0; ref_error = ENOENT;
		CHECK(mount_volume(&v, &d, true, 0) == 0 && !v.ref, "falls back");
		CHECK(d.io == 1 && d.users == 0 && d.opens == 1, SHOW(&d));
		unmount_volume(&v, &d);
		CHECK(IDLE(&d), SHOW(&d));
	}
	if (failures == 0) {
		printf("apfs_devref: mounts, shared mounts, failures and the restart's order passed\n");
	}
	return failures != 0;
}
