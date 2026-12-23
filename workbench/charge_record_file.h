/*
 * The one file charge_record.h has, for charge_control_test.c: there once /private/var is mounted, written at an offset and read back,
 * and refused when the test says so.
 */
#include <sys/vnode.h>
#include <sys/vnode_internal.h>

static struct {
	volatile bool there, refuses, on_the_root;
	char text[2u << 20];
	volatile uint32_t size;
	volatile unsigned opened, closed, writes, elsewhere;
} record_file;

#define RECORD_VNODE ((vnode_t)&record_file)
#define ROOT_VNODE ((vnode_t)&going_down)

static int
record_vnode_open(const char *path, int how, int mode, int flags, vnode_t *vnode, vfs_context_t context)
{
	(void)how, (void)mode, (void)flags, (void)context;
	if (strcmp(path, "/private/var/hakios-charge.txt") != 0) {
		record_file.elsewhere++;
		return ENOENT;
	}
	if (!record_file.there) {
		return EROFS;
	}
	record_file.opened++;
	*vnode = RECORD_VNODE;
	return 0;
}

static int
record_vnode_close(vnode_t vnode, int how, vfs_context_t context)
{
	(void)how, (void)context;
	record_file.closed += vnode == RECORD_VNODE;
	return 0;
}

static mount_t
record_vnode_mount(vnode_t vnode)
{
	return vnode == RECORD_VNODE && !record_file.on_the_root ? (mount_t)&record_file : (mount_t)&going_down;
}

static int
record_vnode_getattr(vnode_t vnode, struct vnode_attr *attributes, vfs_context_t context)
{
	(void)vnode, (void)context;
	attributes->va_data_size = record_file.size;
	return 0;
}

static int
record_vnode_setsize(vnode_t vnode, off_t size, int flags, vfs_context_t context)
{
	(void)vnode, (void)flags, (void)context;
	record_file.size = (uint32_t)size;
	return 0;
}

static int
record_vn_rdwr(enum uio_rw way, vnode_t vnode, caddr_t base, int length, off_t offset, int *left)
{
	*left = 0;
	if (vnode != RECORD_VNODE || record_file.refuses || length <= 0 || offset < 0 || offset + length > (off_t)sizeof(record_file.text) ||
	    offset > record_file.size || (way == UIO_READ && offset + length > record_file.size)) {
		return EIO;
	}
	if (way == UIO_READ) {
		memcpy(base, record_file.text + offset, (size_t)length);
		return 0;
	}
	memcpy(record_file.text + offset, base, (size_t)length);
	__sync_synchronize();
	record_file.size = (uint32_t)(offset + length);
	record_file.writes++;
	return 0;
}

#define rootvnode ROOT_VNODE
#define vnode_open record_vnode_open
#define vnode_close record_vnode_close
#define vnode_mount record_vnode_mount
#define vnode_getattr record_vnode_getattr
#define vnode_setsize record_vnode_setsize
#define vn_rdwr(way, vnode, base, length, offset, segment, flags, cred, left, proc) \
	((void)(cred), (void)(proc), record_vn_rdwr(way, vnode, base, length, offset, left))
/* its thread's waits: as much faster as the other's, but not the clock's */
#define CHARGE_RECORD_WAIT(ms) usleep((ms) * 1000 / FASTER)
