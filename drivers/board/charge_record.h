/*
 * What the charging did, kept for afterwards: a charger and the PC's cable cannot be in the phone at once, and the kernel's log goes
 * round within minutes. A part of charge_control.h; only with charge=1 or more among the boot-args.
 *
 * charge_control.h writes lines into memory (one thread, never waiting for anything: the pump is looked after once a second). A thread
 * of its own adds them to /private/var/hakios-charge.txt every 3 s, which is on the phone's storage with var_flash=ufs; the memory file
 * system there writes itself down every half minute or so (fs/ramfs/ramfs_flash.h), so that much of the end can be missing after a reset.
 *
 * It is read back in three ways: the last 64 KB are said into the log at the next start ("charge-was: ", early enough for the
 * part of the log that never goes round); what this run has not said yet is said whenever something is plugged in ("charge-now: "); and it is a file.
 * Nothing but voltages, currents, temperatures and what the control did is in it.
 */
#ifndef HAKIOS_CHARGE_RECORD_H
#define HAKIOS_CHARGE_RECORD_H

#include <kern/kalloc.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>

#define CHARGE_RECORD_FILE      "/private/var/hakios-charge.txt"
#define CHARGE_RECORD_SIZE      (256u << 10)    /* one run's: some 2500 lines, hours of them */
#define CHARGE_RECORD_BACK      (64u << 10)     /* said at the next start */
#define CHARGE_RECORD_MOST      (1u << 20)      /* a file longer than this is begun anew, once it was read */

#ifndef CHARGE_RECORD_WAIT                      /* (the test's clock is the other thread's) */
#define CHARGE_RECORD_WAIT(ms)  sleep_ms(ms)
#endif

static struct {
	char *text;                             /* NULL: nothing is kept */
	uint32_t end;                           /* written up to here: by the charging's thread only */
	bool full;
	bool aloud;                             /* something was plugged in, perhaps the computer: say it */
	uint32_t saved, said;                   /* the other thread's: up to where */
	unsigned failed;
} charge_kept;

/* a line of ours, with the seconds since the start before it. `line' ends with \n */
static void
charge_keep(const char *line)
{
	uint64_t ns;
	uint32_t end = charge_kept.end, room = CHARGE_RECORD_SIZE - end;
	int length;

	if (charge_kept.text == NULL || charge_kept.full) {
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	length = snprintf(charge_kept.text + end, room, "%llu.%llu %s", (unsigned long long)(ns / 1000000000ull),
	    (unsigned long long)(ns / 100000000ull % 10), line);
	if (length <= 0 || (uint32_t)length >= room) {
		charge_kept.full = true;        /* (what was begun after `end' is not looked at) */
		say("charge: the record is full\n");
		return;
	}
	__atomic_store_n(&charge_kept.end, end + (uint32_t)length, __ATOMIC_RELEASE);
}

static void __printflike(1, 2)
charge_note(const char *format, ...)
{
	char line[400];
	va_list list;

	if (charge_kept.text == NULL) {
		return;
	}
	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	charge_keep(line);
}

/* into the log and the record */
static void __printflike(1, 2)
charge_log(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say("%s", line);
	charge_keep(strncmp(line, "charge: ", 8) == 0 ? line + 8 : line);
}

/* ---- the thread that has the file ------------------------------------------------------------------------------------------ */

static void
charge_say_lines(const char *name, const char *text, uint32_t size)
{
	unsigned lines = 0;

	for (uint32_t at = 0; at < size;) {
		uint32_t length = 0;

		while (at + length < size && text[at + length] != '\n' && length < 380) {
			length++;
		}
		if (length > 0) {
			say("%s%.*s\n", name, (int)length, text + at);
		}
		at += length + (at + length < size && text[at + length] == '\n');
		if (++lines % 50 == 0) {
			CHARGE_RECORD_WAIT(10); /* (others have something to say, too) */
		}
	}
}

/* the file, made if there is none: 0 once /private/var is there, which is another file system than the root's */
static int
charge_record_open(vnode_t *vnode, uint64_t *size)
{
	vfs_context_t context = vfs_context_kernel();
	struct vnode_attr attributes;
	int error;

	if (rootvnode == NULLVP) {
		return ENOENT;
	}
	error = vnode_open(CHARGE_RECORD_FILE, FREAD | FWRITE | O_CREAT | O_NOFOLLOW, 0644, 0, vnode, context);
	if (error != 0) {
		return error;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	error = vnode_mount(*vnode) == vnode_mount(rootvnode) ? EROFS : vnode_getattr(*vnode, &attributes, context);
	if (error != 0) {
		(void)vnode_close(*vnode, FREAD | FWRITE, context);
		return error;
	}
	*size = attributes.va_data_size;
	return 0;
}

static int
charge_record_move(enum uio_rw way, vnode_t vnode, char *data, uint32_t size, uint64_t at)
{
	vfs_context_t context = vfs_context_kernel();
	int left = 0;
	int error = vn_rdwr(way, vnode, (caddr_t)data, (int)size, (off_t)at, UIO_SYSSPACE, 0, vfs_context_ucred(context), &left,
	    vfs_context_proc(context));

	return error != 0 ? error : left != 0 ? EIO : 0;
}

/* what earlier runs left, said. True once the file could be opened */
static bool
charge_record_back(void)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	uint64_t size = 0;
	uint32_t some;
	char *text;
	int error = charge_record_open(&vnode, &size);

	if (error != 0) {
		if (++charge_kept.failed == 40) {
			say("charge: no record is kept yet: " CHARGE_RECORD_FILE ": error %d\n", error);
		}
		return false;
	}
	charge_kept.failed = 0;
	some = size > CHARGE_RECORD_BACK ? CHARGE_RECORD_BACK : (uint32_t)size;
	text = some != 0 ? kalloc_data(some, Z_WAITOK) : NULL;
	if (text != NULL) {
		error = charge_record_move(UIO_READ, vnode, text, some, size - some);
		if (error == 0) {
			say("charge: the record of earlier runs, the last %u of %llu bytes:\n", some, (unsigned long long)size);
			charge_say_lines("charge-was: ", text, some);
			say("charge: the record's end\n");
		} else {
			say("charge: the record of earlier runs cannot be read: error %d\n", error);
		}
		kfree_data(text, some);
	}
	if (size > CHARGE_RECORD_MOST && error == 0) {
		(void)vnode_setsize(vnode, 0, 0, context);
	}
	(void)vnode_close(vnode, FREAD | FWRITE, context);
	return true;
}

static void
charge_record_save(uint32_t end)
{
	vnode_t vnode = NULLVP;
	uint64_t size = 0;
	int error = charge_record_open(&vnode, &size);

	if (error == 0) {
		error = charge_record_move(UIO_WRITE, vnode, charge_kept.text + charge_kept.saved, end - charge_kept.saved, size);
		(void)vnode_close(vnode, FREAD | FWRITE, vfs_context_kernel());
	}
	if (error == 0) {
		charge_kept.saved = end;
	} else if (charge_kept.failed++ < 3) {
		say("charge: the record is not written: error %d\n", error);
	}
}

static void
charge_record_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool back = false;

	for (;;) {
		uint32_t end;

		CHARGE_RECORD_WAIT(3000);
		back = back || charge_record_back();
		end = __atomic_load_n(&charge_kept.end, __ATOMIC_ACQUIRE);
		if (back && end != charge_kept.saved) {
			charge_record_save(end);
		}
		if (__atomic_exchange_n(&charge_kept.aloud, false, __ATOMIC_ACQ_REL)) {
			say("charge: the record of this run, %u bytes from %u on:\n", end - charge_kept.said, charge_kept.said);
			charge_say_lines("charge-now: ", charge_kept.text + charge_kept.said, end - charge_kept.said);
			say("charge: the record's end\n");
			charge_kept.said = end;
		}
	}
}

static void
charge_record_init(void)
{
	thread_t thread;

	charge_kept.text = kalloc_data(CHARGE_RECORD_SIZE, Z_WAITOK);
	if (charge_kept.text == NULL) {
		return;
	}
	charge_note("==== the phone is started\n");
	if (kernel_thread_start(charge_record_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

#endif /* HAKIOS_CHARGE_RECORD_H */
