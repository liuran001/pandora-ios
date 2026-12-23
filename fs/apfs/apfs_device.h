/*
 * The block device a volume mounted by path is read from: opened, held for as long as the volume is mounted, and let
 * go of.  (The root's own device is VFS's, not ours.)  In a file of its own for the host's test
 * (workbench/apfs_devref_test.c), which stands in for the vnode calls.
 *
 * What holds the vnode in between is one of two things:
 *
 *   by default     the iocount of the lookup, kept until the volume is unmounted.  At a restart the kernel unmounts
 *                  /dev before the system volume; that takes the device's vnode for an unused one (its usecount is
 *                  0), and vnode_drain() waits for the iocount to go -- for good, since it goes only with the volume.
 *                  (Since 2026-12-14 the last pass of a restart leaves /dev mounted, unmount_callback() in
 *                  bsd/vfs/vfs_subr.c, so the wait is no longer reached there; its cause is still this iocount.)
 *   apfs_devref=1  a usecount, as mount(2) itself holds the device of a file system it opens (vfs_syscalls.c,
 *                  VFC_VFSLOCALARGS); the iocount goes back when the mount is done.  vflush() then makes the vnode an
 *                  anonymous device and leaves it working.
 *
 * The usecount from iola1999/hackios-xnu-kernel @8df78e8, xnu/files/bsd/miscfs/apfs/apfs_vfsops_mount.inc
 * (apfs_open_device(), apfs_close_device(), apfs_volume_close()).  Not taken: an iocount around every read
 * (a usecount is what HFS reads its device under, too).
 */
#ifndef _APFS_DEVICE_H
#define _APFS_DEVICE_H

/*
 * vp has the lookup's iocount.  *shared: mounted already -- by us, another container of it (the root's RAM disk and
 * the cryptex after the boot volume): read through it as it is open, not opened again.  Anything else mounted on a
 * device stays EBUSY.  *ref: whether to hold it by a usecount; false on return if that was refused (a vnode on its way
 * out), and it is held as by default.  With an error nothing but the lookup's iocount is left.
 */
static int
apfs_device_open(vnode_t vp, vfs_context_t ctx, bool *ref, bool *shared)
{
	int error;

	*shared = false;
	if (*ref && vnode_ref(vp) != 0) {
		printf("apfs: apfs_devref: no usecount on the device, its iocount is kept\n");
		*ref = false;
	}
	error = VNOP_OPEN(vp, FREAD, ctx);
	if (error == EBUSY && apfs_device_held(vnode_specrdev(vp))) {
		*shared = true;
		error = 0;
	}
	if (error != 0 && *ref) {
		vnode_rele(vp);
	}
	return error;
}

/* The volume is mounted: with a usecount, the lookup's iocount goes back. */
static void
apfs_device_mounted(vnode_t vp, bool ref)
{
	if (ref) {
		vnode_put(vp);
	}
}

/* The mount failed after apfs_device_open(): everything back but the lookup's iocount.  (The usecount before the
 * close, as mount(2) and unmount(2) do.) */
static void
apfs_device_close(vnode_t vp, vfs_context_t ctx, bool ref, bool shared)
{
	if (ref) {
		vnode_rele(vp);
	}
	if (!shared) {
		(void)VNOP_CLOSE(vp, FREAD, ctx);
	}
}

/* The volume is unmounted. */
static void
apfs_device_unmounted(vnode_t vp, vfs_context_t ctx, bool ref, bool shared)
{
	if (ref) {
		(void)vnode_getalways(vp);      /* (an iocount for the close, whatever state /dev's end left the vnode in) */
	}
	apfs_device_close(vp, ctx, ref, shared);
	vnode_put(vp);
}

#endif /* _APFS_DEVICE_H */
