/*
 * Host tests for the ported services fixes:
 *   1. Whole-word boot-arg matching (locd_pidpath=1, maps_widget=1).
 *   2. locationd dead-client proc_pidpath_audittoken() stand-in fallback bounds & gating.
 *   3. NECP Darwin 27 CHECK_SIGNING_IDENTIFIER (0x08) drop-triggered session retry model
 *      and LOCAL_NETWORKS kernel vs policy bitmask separation.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- 1. Boot-arg whole-word =1 matcher (same logic as inject_locationd.c / inject_maps_widget.m) ---- */

static bool
boot_arg_is_one_in(const char *args, const char *name)
{
	size_t nlen = strlen(name);

	for (const char *p = args; (p = strstr(p, name)) != NULL; p += nlen) {
		if ((p == args || p[-1] == ' ') && p[nlen] == '=' && p[nlen + 1] == '1' &&
		    (p[nlen + 2] == '\0' || p[nlen + 2] == ' ')) {
			return true;
		}
	}
	return false;
}

static void
test_boot_args(void)
{
	assert(!boot_arg_is_one_in("", "locd_pidpath"));
	assert(!boot_arg_is_one_in("wifi=1 batthealth=1", "locd_pidpath"));
	assert(!boot_arg_is_one_in("locd_pidpath=0", "locd_pidpath"));
	assert(!boot_arg_is_one_in("locd_pidpath=2", "locd_pidpath"));
	assert(!boot_arg_is_one_in("locd_pidpath=10", "locd_pidpath"));
	assert(!boot_arg_is_one_in("xlocd_pidpath=1", "locd_pidpath"));
	assert(!boot_arg_is_one_in("locd_pidpath=1a", "locd_pidpath"));
	assert(boot_arg_is_one_in("locd_pidpath=1", "locd_pidpath"));
	assert(boot_arg_is_one_in("locd_pidpath=1 wifi=1", "locd_pidpath"));
	assert(boot_arg_is_one_in("wifi=1 locd_pidpath=1 debug=0", "locd_pidpath"));
	assert(boot_arg_is_one_in("wifi=1 locd_pidpath=1", "locd_pidpath"));
	assert(boot_arg_is_one_in("maps_widget=0 maps_widget=1", "maps_widget"));
	assert(!boot_arg_is_one_in("my_maps_widget=1", "maps_widget"));
}

/* ---- 2. locationd proc_pidpath_audittoken stand-in fallback ---- */

static const char stand_in_path[] = "/usr/libexec/hakios-client-gone";

static int
apply_pidpath_guard(bool enabled, int real_ret, void *buffer, uint32_t buffersize)
{
	if (!enabled || real_ret > 0 || buffer == NULL || buffersize <= sizeof(stand_in_path)) {
		return real_ret;
	}
	memcpy(buffer, stand_in_path, sizeof(stand_in_path));
	return (int)(sizeof(stand_in_path) - 1);
}

static void
test_pidpath_guard(void)
{
	char buf[128];

	/* Disabled: never alters failed lookup */
	strcpy(buf, "untouched");
	assert(apply_pidpath_guard(false, 0, buf, sizeof(buf)) == 0);
	assert(strcmp(buf, "untouched") == 0);

	/* Enabled + live client: real path preserved */
	strcpy(buf, "/usr/libexec/real");
	assert(apply_pidpath_guard(true, 17, buf, sizeof(buf)) == 17);
	assert(strcmp(buf, "/usr/libexec/real") == 0);

	/* Enabled + dead client: stand-in filled */
	memset(buf, 0xaa, sizeof(buf));
	int r = apply_pidpath_guard(true, 0, buf, sizeof(buf));
	assert(r == (int)(sizeof(stand_in_path) - 1));
	assert(strcmp(buf, stand_in_path) == 0);

	/* Enabled + dead client + too-small or NULL buffer: safe failure */
	char tiny[8] = "abcdefg";
	assert(apply_pidpath_guard(true, -1, tiny, sizeof(tiny)) == -1);
	assert(strcmp(tiny, "abcdefg") == 0);
	assert(apply_pidpath_guard(true, 0, NULL, 128) == 0);
}

/* ---- 3. NECP CHECK_SIGNING_IDENTIFIER session-retry model & LOCAL_NETWORKS mask ---- */

#define T_POLICY_COND_LOCAL_NETWORKS    24u
#define T_KERNEL_COND_APP_ID            0x000008u
#define T_KERNEL_COND_LOCAL_NETWORKS    0x400000u
#define T_KERNEL_COND_SIGNING_ID        0x10000000u
#define T_DROP_FLAG_CHECK_SIGNING_ID    0x08u

enum { T_RES_PASS = 1, T_RES_DROP = 3 };

struct t_policy {
	uint32_t session_order;
	uint64_t cond_mask;
	const char *signing_id;
	int result;
	uint32_t drop_flags;
};

static int
eval_necp(const struct t_policy *pols, int n, const char *proc_sid, bool necp_signid_retry, int *retries_out)
{
	bool has_session = false;
	uint32_t cur_session = 0;
	int session_start = 0;
	bool check_sid_no_app = false;
	bool skipped_sid_only = false;
	int retries = 0;

	for (int i = 0; i < n; i++) {
		if (necp_signid_retry && (!has_session || pols[i].session_order != cur_session)) {
			has_session = true;
			cur_session = pols[i].session_order;
			session_start = i;
			check_sid_no_app = false;
			skipped_sid_only = false;
		}
		bool matched = true;
		if (pols[i].cond_mask & T_KERNEL_COND_SIGNING_ID) {
			bool has_app = (pols[i].cond_mask & T_KERNEL_COND_APP_ID) != 0;
			if (!has_app && !necp_signid_retry) {
				/* upstream: ignored when APP_ID is absent */
			} else if (!has_app && !check_sid_no_app) {
				skipped_sid_only = true;
				matched = false;
			} else {
				matched = (proc_sid != NULL && pols[i].signing_id != NULL &&
				    strcmp(proc_sid, pols[i].signing_id) == 0);
			}
		}
		if (!matched) {
			continue;
		}
		if (necp_signid_retry && pols[i].result == T_RES_DROP && skipped_sid_only &&
		    (pols[i].drop_flags & T_DROP_FLAG_CHECK_SIGNING_ID)) {
			skipped_sid_only = false;
			check_sid_no_app = true;
			retries++;
			i = session_start - 1;
			continue;
		}
		if (retries_out != NULL) {
			*retries_out = retries;
		}
		return pols[i].result;
	}
	if (retries_out != NULL) {
		*retries_out = retries;
	}
	return 0;
}

static void
test_necp_model(void)
{
	/* Upstream bug guard: policy enum value (24 = 0x18) is NOT kernel mask bit (0x400000) */
	assert(T_POLICY_COND_LOCAL_NETWORKS != T_KERNEL_COND_LOCAL_NETWORKS);

	struct t_policy rules[] = {
		{ 1, T_KERNEL_COND_SIGNING_ID, "com.apple.allowed", T_RES_PASS, 0 },
		{ 1, 0, NULL, T_RES_DROP, T_DROP_FLAG_CHECK_SIGNING_ID },
	};
	int retries = 0;

	/* necp_signid=1 + matching signing ID: skips on pass 1, DROP(0x08) triggers 1 rewind, matches PASS */
	assert(eval_necp(rules, 2, "com.apple.allowed", true, &retries) == T_RES_PASS);
	assert(retries == 1);

	/* necp_signid=1 + non-matching signing ID: rewinds once, still misses PASS, ends at DROP */
	assert(eval_necp(rules, 2, "com.other.app", true, &retries) == T_RES_DROP);
	assert(retries == 1);

	/* necp_signid=1 + DROP without 0x08 flag: no rewind, drops immediately */
	struct t_policy no_flag[] = {
		{ 1, T_KERNEL_COND_SIGNING_ID, "com.apple.allowed", T_RES_PASS, 0 },
		{ 1, 0, NULL, T_RES_DROP, 0 },
	};
	assert(eval_necp(no_flag, 2, "com.apple.allowed", true, &retries) == T_RES_DROP);
	assert(retries == 0);

	/* necp_signid=0 (default): no retry triggered */
	assert(eval_necp(rules, 2, "com.other.app", false, &retries) == T_RES_PASS);
	assert(retries == 0);
}

int
main(void)
{
	test_boot_args();
	test_pidpath_guard();
	test_necp_model();
	puts("services_port_test: ok");
	return 0;
}
