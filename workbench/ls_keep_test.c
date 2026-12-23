/*
 * Host test of init/ls_keep.h (boot-arg ls_keep=1 or 2), as it is, over a small tree of names kept in memory: which files
 * are removed, when the semaphore is made, and that nothing is touched without the boot-arg.
 * Build: cc -Ilib/libmini workbench/ls_keep_test.c
 */
#ifdef __clang__
#pragma clang diagnostic ignored "-Wincompatible-library-redeclaration"  /* (libmini's strerror gives a const string) */
#endif
#define errno t_errno                   /* (the host's errno is not a plain int) */
#define open t_open
#define close t_close
#define unlink t_unlink
#define getdirentries t_getdirentries
#define sem_open t_sem_open
#define sem_close t_sem_close
#define printf(...) t_printf(__VA_ARGS__)
#include "mini.h"

static const char *mode;                /* the value of ls_keep on the boot line */

static const char *
boot_arg(const char *name)
{
	return strcmp(name, "ls_keep") == 0 ? mode : NULL;
}

/* (as init.c's) */
static const char *
join(const char *a, const char *b, const char *c)
{
	static char buf[1200];
	size_t la = strlen(a), lb = strlen(b), lc = strlen(c);

	if (la + lb + lc >= sizeof(buf)) {
		buf[0] = 0;
		return buf;
	}
	memcpy(buf, a, la);
	memcpy(buf + la, b, lb);
	memcpy(buf + la + lb, c, lc + 1);
	return buf;
}

#include "../init/ls_keep.h"
#undef printf
int     printf(const char *format, ...);
int     vsnprintf(char *buf, size_t size, const char *format, va_list ap);
char   *strstr(const char *haystack, const char *needle);

int t_errno;
static char said[8192];
static size_t said_length;

int
t_printf(const char *format, ...)
{
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(said + said_length, sizeof(said) - said_length, format, ap);
	va_end(ap);
	said_length += n > 0 && (size_t)n < sizeof(said) - said_length ? (size_t)n : 0;
	return n;
}

/* ---- the names: files only, a directory is what a name has before a '/' ---- */

#define NAMES 32
static const char *names[NAMES];
static char opened[4][1024];
static int listed[4], in_use[4];
static int unlink_error, sem_error, sems, sem_mode, sem_flags, sem_closed;
static int calls, zero_record;

int
t_open(const char *path, int flags, int perm)
{
	size_t len = strlen(path);

	(void)perm;
	calls++;
	for (int i = 0; i < NAMES; i++) {
		if ((flags & O_DIRECTORY) && names[i] != NULL && strncmp(names[i], path, len) == 0 && names[i][len] == '/') {
			for (int fd = 0; fd < 4; fd++) {
				if (!in_use[fd]) {
					in_use[fd] = 1;
					listed[fd] = 0;
					strcpy(opened[fd], path);
					return fd;
				}
			}
		}
	}
	t_errno = 2;
	return -1;
}

int
t_close(int fd)
{
	in_use[fd] = 0;
	return 0;
}

/* two records at a time, so that a walk needs several calls */
ssize_t
t_getdirentries(int fd, void *buf, size_t size, off_t *position)
{
	size_t len = strlen(opened[fd]), used = 0;

	(void)position;
	if (size < 2 * sizeof(struct dirent)) {
		return -1;
	}
	if (zero_record) {      /* (once) */
		zero_record = 0;
		memset(buf, 0, 64);
		return 64;
	}
	for (int records = 0; listed[fd] < NAMES && records < 2; listed[fd]++) {
		const char *name = names[listed[fd]], *end;
		struct dirent *de = (struct dirent *)(void *)((char *)buf + used);
		size_t n;

		if (name == NULL || strncmp(name, opened[fd], len) != 0 || name[len] != '/') {
			continue;
		}
		name += len + 1;
		end = strchr(name, '/');
		n = end != NULL ? (size_t)(end - name) : strlen(name);
		for (int i = 0; end != NULL && i < listed[fd]; i++) {   /* a directory is listed once */
			if (names[i] != NULL && strncmp(names[i], names[listed[fd]], len + 1 + n + 1) == 0) {
				name = NULL;
				break;
			}
		}
		if (name == NULL) {
			continue;
		}
		memset(de, 0, sizeof(*de));
		memcpy(de->d_name, name, n);
		de->d_namlen = (uint16_t)n;
		de->d_type = end != NULL ? DT_DIR : 8;
		de->d_reclen = (uint16_t)((offsetof(struct dirent, d_name) + n + 1 + 7) & ~(size_t)7);
		used += de->d_reclen;
		records++;
	}
	return (ssize_t)used;
}

int
t_unlink(const char *path)
{
	if (unlink_error) {
		t_errno = unlink_error;
		return -1;
	}
	for (int i = 0; i < NAMES; i++) {
		if (names[i] != NULL && strcmp(names[i], path) == 0) {
			names[i] = NULL;
			return 0;
		}
	}
	t_errno = 2;
	return -1;
}

long
t_sem_open(const char *name, int flags, int perm, unsigned value)
{
	if (sem_error || strcmp(name, "com.apple.lsd.firstboot") != 0 || value != 0) {
		t_errno = sem_error;
		return -1;
	}
	sems++;
	sem_flags = flags;
	sem_mode = perm;
	return 7;
}

int
t_sem_close(long sem)
{
	sem_closed += sem == 7;
	return 0;
}

/* ---- the scenarios ---- */

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define C1 "/private/var/containers/Data/System/11111111-AAAA/Library/Caches/"
#define C2 "/private/var/mobile/Containers/Data/InternalDaemon/22222222-BBBB/Library/Caches/"

static int
there(const char *path)
{
	for (int i = 0; i < NAMES; i++) {
		if (names[i] != NULL && strcmp(names[i], path) == 0) {
			return 1;
		}
	}
	return 0;
}

static void
begin(const char *value, int databases)
{
	int n = 0;

	memset(names, 0, sizeof(names));
	said[0] = 0;
	said_length = 0;
	unlink_error = sem_error = sems = sem_closed = calls = zero_record = 0;
	mode = value;
	names[n++] = "/private/var/containers/Data/System/00000000-0000/Library/Preferences/a.plist";
	names[n++] = "/private/var/containers/Data/System/00000001-0000/com.apple.LaunchServices.error";
	names[n++] = C1 "com.apple.LaunchServices.error";
	names[n++] = C1 "com.apple.LaunchServices.error.txt";
	names[n++] = C1 "other.error";
	names[n++] = C2 "com.apple.LaunchServices.syncInterrupted";
	if (databases) {
		names[n++] = C1 "com.apple.LaunchServices-5019-v2.csstore";
		names[n++] = C2 "com.apple.LaunchServices-5019-v2.csstore";
	}
	names[n++] = "/private/var/mobile/Library/Caches/com.apple.LaunchServices.error";
}

static int
count(void)
{
	int n = 0;

	for (int i = 0; i < NAMES; i++) {
		n += names[i] != NULL;
	}
	return n;
}

int
main(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;
	(void)envp;

	/* off, or a value nobody defined: not one call */
	static const char *const off[] = { NULL, "", "0", "3", "12", "yes" };
	for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
		begin(off[i], 1);
		ls_keep();
		CHECK(calls == 0 && count() == 9 && sems == 0 && said_length == 0);
	}

	/* 1: the recovery file and no other name goes; no semaphore */
	begin("1", 1);
	ls_keep();
	CHECK(!there(C1 "com.apple.LaunchServices.error"));
	CHECK(count() == 8 && sems == 0);
	CHECK(strstr(said, "ls_keep: 2 database(s), 1 recovery file(s) removed") != NULL);
	CHECK(strstr(said, "a registration cut short") != NULL);

	/* 2: the same, and the semaphore, readable by lsd's user and closed again */
	begin("2", 1);
	ls_keep();
	CHECK(count() == 8 && sems == 1 && sem_closed == 1);
	CHECK((sem_flags & O_CREAT) != 0 && (sem_mode & 0444) == 0444);

	/* 2 on a data volume without a database: lsd is to do its first work */
	begin("2", 0);
	ls_keep();
	CHECK(count() == 6 && sems == 0);

	/* what fails is said and passed over */
	begin("2", 1);
	unlink_error = 1;
	sem_error = 13;
	ls_keep();
	CHECK(count() == 9 && sems == 0 && sem_closed == 0);
	CHECK(strstr(said, "0 recovery file(s) removed") != NULL);

	/* a record whose length is 0 does not hold the boot up */
	begin("1", 1);
	zero_record = 1;
	ls_keep();
	CHECK(count() == 8 && zero_record == 0);

	/* no such directories */
	begin("2", 1);
	memset(names, 0, sizeof(names));
	ls_keep();
	CHECK(sems == 0 && strstr(said, "ls_keep: 0 database(s), 0 recovery file(s) removed") != NULL);
	for (int fd = 0; fd < 4; fd++) {
		CHECK(!in_use[fd]);
	}

	CHECK(ls_is_store("com.apple.LaunchServices-5019-v2.csstore"));
	CHECK(!ls_is_store("com.apple.LaunchServices.csstor") && !ls_is_store("x.csstore") && !ls_is_store(""));
	printf("%s: ls_keep_test\n", failures ? "FAIL" : "ok");
	return failures != 0;
}

const char *
strerror(int error)
{
	(void)error;
	return "error";
}
