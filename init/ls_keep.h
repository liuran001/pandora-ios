/*
 * Boot-arg ls_keep=1 or 2: LaunchServices keeps its database across a stop that was not a clean one.
 *
 * What lsd does (CoreServices of 24A437, read in the disassembly of the shared cache; never timed on the phone):
 * while it loads or saves its database it keeps an empty file beside it, "com.apple.LaunchServices.error", and takes
 * it away when that went well. A file still there at the next start is read as "the last load crashed", so the
 * database is thrown away and every app is registered anew ("found a recovery file, so creating a new empty store").
 * A phone that lost its power, panicked or was reset meanwhile leaves the same file.
 *
 *   ls_keep=1  that file is removed here, before launchd starts. lsd makes it again before its own load: a database that
 *              really makes lsd crash is thrown away in the same boot, at lsd's second start.
 *   ls_keep=2  and, when a database was found, the named semaphore "com.apple.lsd.firstboot" is made. lsd makes it at the
 *              end of its first work of a boot and skips that work when it is there. That work is: marking
 *              the app containers of volumes other than the root, system, preboot and user volumes for removal, moving
 *              old preference files, and forgetting the "important app" restriction state.
 *
 * lsd's own mark "com.apple.LaunchServices.syncInterrupted" (a registration of all apps that was cut short) is only
 * reported: the database is not whole then, and lsd is right to go on with it as it sees fit.
 *
 * Nothing here can stop the boot: what is not there or does not work is passed over. Without the boot-arg nothing is done.
 *
 * Origin: akshaynexus/OneiOS @3a000d4, kernel/patches/oneios-hosted/0060-ls-boot-state.patch (the file, there hidden by the
 * kernel) and 0037-lsd-first-boot.patch (the semaphore, there made by the kernel). Here process 1 does both.
 */
#ifndef LS_KEEP_H
#define LS_KEEP_H

#define LS_RECOVERY     "com.apple.LaunchServices.error"
#define LS_INTERRUPTED  "com.apple.LaunchServices.syncInterrupted"
#define LS_FIRST_BOOT   "com.apple.lsd.firstboot"

/* a file of LaunchServices' database: "com.apple.LaunchServices-NNN-v2.csstore" */
static int
ls_is_store(const char *name)
{
	static const char head[] = "com.apple.LaunchServices", tail[] = ".csstore";
	size_t len = strlen(name);

	return len >= sizeof(head) - 1 + sizeof(tail) - 1 && strncmp(name, head, sizeof(head) - 1) == 0 &&
	       strcmp(name + len - (sizeof(tail) - 1), tail) == 0;
}

/* a container's Library/Caches: the recovery file taken away; how many databases are there */
static int
ls_keep_caches(const char *caches, int *removed)
{
	char buf[4096], path[1024];
	int fd = open(caches, O_RDONLY | O_DIRECTORY, 0), stores = 0, recovery = 0, interrupted = 0;
	off_t pos = 0;
	ssize_t n;

	while (fd >= 0 && (n = getdirentries(fd, buf, sizeof(buf), &pos)) > 0) {
		for (char *q = buf; q < buf + n;) {
			struct dirent *de = (struct dirent *)(void *)q;

			if (de->d_reclen == 0) {
				break;
			}
			q += de->d_reclen;
			stores += ls_is_store(de->d_name);
			recovery |= strcmp(de->d_name, LS_RECOVERY) == 0;
			interrupted |= strcmp(de->d_name, LS_INTERRUPTED) == 0;
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	if (stores > 0 || recovery || interrupted) {
		printf("  %s: %d database(s)%s%s\n", caches, stores, recovery ? ", the recovery file" : "",
		    interrupted ? ", a registration cut short" : "");
	}
	if (recovery && strlen(caches) + 1 + sizeof(LS_RECOVERY) <= sizeof(path)) {
		strcpy(path, join(caches, "/", LS_RECOVERY));
		if (unlink(path) == 0) {
			*removed += 1;
		} else {
			printf("  %s: %s\n", path, strerror(errno));
		}
	}
	return stores;
}

/* every container (a directory named by its UUID) under DIR */
static int
ls_keep_containers(const char *dir, int *removed)
{
	char buf[4096], path[1024];
	int fd = open(dir, O_RDONLY | O_DIRECTORY, 0), stores = 0;
	off_t pos = 0;
	ssize_t n;

	while (fd >= 0 && (n = getdirentries(fd, buf, sizeof(buf), &pos)) > 0) {
		for (char *q = buf; q < buf + n;) {
			struct dirent *de = (struct dirent *)(void *)q;

			if (de->d_reclen == 0) {
				break;
			}
			q += de->d_reclen;
			if (de->d_type != DT_DIR || de->d_name[0] == '.' || strlen(dir) + strlen(de->d_name) > 900) {
				continue;
			}
			strcpy(path, join(dir, "/", de->d_name));
			strcpy(path, join(path, "/Library/Caches", ""));
			stores += ls_keep_caches(path, removed);
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	return stores;
}

static void
ls_keep(void)
{
	static const char *const dirs[] = {
		"/private/var/mobile/Containers/Data/InternalDaemon",
		"/private/var/containers/Data/InternalDaemon",
		"/private/var/containers/Data/System",
	};
	const char *mode = boot_arg("ls_keep");
	int stores = 0, removed = 0, two;

	if (mode == NULL || (strcmp(mode, "1") != 0 && strcmp(mode, "2") != 0)) {
		return;
	}
	two = mode[0] == '2';           /* (boot_arg's answer lasts only until its next call) */
	printf("\n-- LaunchServices' database (ls_keep=%d) --\n", two ? 2 : 1);
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		stores += ls_keep_containers(dirs[i], &removed);
	}
	printf("  ls_keep: %d database(s), %d recovery file(s) removed\n", stores, removed);
	if (two && stores > 0) {
		/* readable by all: lsd, as mobile, only asks whether it opens. It lives until the kernel stops. */
		long sem = sem_open(LS_FIRST_BOOT, O_CREAT, 0444, 0);

		if (sem == -1) {
			printf("  ls_keep: %s: %s\n", LS_FIRST_BOOT, strerror(errno));
		} else {
			sem_close(sem);
			printf("  ls_keep: %s made: lsd skips its first work of this boot\n", LS_FIRST_BOOT);
		}
	}
}

#endif /* LS_KEEP_H */
