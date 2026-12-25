/*
 * MiniAppleIDDiagnostics: opt-in, PII-free Apple ID process and IOKit diagnostics.
 * Ideas from OneiOS runtime/ikernel/src/appleid.rs; native XNU integration is new.
 *
 * Boot-arg appleid_diag=1 (default 0: off) logs an account process's exit status and a failed
 * singular IOKit service lookup. The lookup log carries only a hash of the serialized matching
 * dictionary (never its values, account data, paths or device identifiers), deduplicated per PID+hash.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSerialize.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/systm.h>
#include <sys/wait.h>

#include "MiniDrivers.h"

static TUNABLE(bool, gAppleIDDiagEnabled, "appleid_diag", false);

static bool
accountProcess(const char * name)
{
	static const char * const names[] = {
		"akd", "adid", "accountsd", "appleaccountd", "appleidsetupd", "amsaccountsd",
		"fairplayd.H2", "fairplaydeviceid", "mobileactivation", "ctkd", "cdpd", "followupd",
		"itunesstored", "appstored", "AuthKitUIService", "AppleIDSetupUISe", "Preferences", "Setup",
	};
	if (name == NULL) return false;
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
		if (strcmp(name, names[i]) == 0) return true;
	}
	return false;
}

struct AppleIDSeen {
	pid_t pid;
	uint64_t hash;
};
static AppleIDSeen gAppleIDSeen[32];
static uint32_t gAppleIDSeenLength;

extern "C" void
MiniAppleIDNoteIOKitMiss(OSDictionary * matching)
{
	if (!gAppleIDDiagEnabled || matching == NULL) return;
	char name[32] = "?";
	proc_selfname(name, sizeof(name));
	if (!accountProcess(name)) return;

	uint64_t hash = 0xcbf29ce484222325ULL;
	OSSerialize * serialized = OSSerialize::withCapacity(128);
	if (serialized != NULL) {
		if (matching->serialize(serialized)) {
			const char * text = serialized->text();
			for (size_t i = 0; text[i] != '\0'; ++i) {
				hash ^= (uint8_t)text[i];
				hash *= 0x100000001b3ULL;
			}
		}
		serialized->release();
	}
	hash |= 1ULL;
	pid_t pid = proc_selfpid();
	uint32_t length = __atomic_load_n(&gAppleIDSeenLength, __ATOMIC_ACQUIRE);
	if (length > 32) length = 32;
	for (uint32_t i = 0; i < length; ++i) {
		if (__atomic_load_n(&gAppleIDSeen[i].pid, __ATOMIC_ACQUIRE) == pid && gAppleIDSeen[i].hash == hash) return;
	}
	uint32_t slot = __atomic_load_n(&gAppleIDSeenLength, __ATOMIC_RELAXED);
	while (slot < 32 && !__atomic_compare_exchange_n(&gAppleIDSeenLength, &slot, slot + 1,
	    false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
	}
	if (slot >= 32) return;
	gAppleIDSeen[slot].hash = hash;
	__atomic_store_n(&gAppleIDSeen[slot].pid, pid, __ATOMIC_RELEASE);
	IOLog("hakios: appleid: %s[%d] IOKit lookup failed: no service (match=%016llx)\n",
	    name, pid, (unsigned long long)hash);
}

extern "C" void
MiniAppleIDNoteExit(proc_t p, int rv)
{
	if (!gAppleIDDiagEnabled || p == NULL) return;
	const char * name = proc_best_name(p);
	if (!accountProcess(name)) return;
	int status = WIFSIGNALED(rv) ? WTERMSIG(rv) : WEXITSTATUS(rv);
	IOLog("hakios: appleid: %s[%d] exit(%d)%s\n", name, proc_pid(p), status,
	    WIFSIGNALED(rv) ? " (signal)" : "");
}
