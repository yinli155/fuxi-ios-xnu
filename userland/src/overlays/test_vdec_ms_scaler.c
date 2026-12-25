/*
 * test_r918_vdec_ms_m2scaler.c — Host C11 unit test suite for R918-VDECMS-M2SCALER-V2.
 * Runs under both -O2 and -O1 -fsanitize=address,undefined in WSL1 build gate.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hakios_r918_vdec_ms_m2scaler.h"

static void
test_dual_kill_switch(void)
{
	assert(hakios_r918_ms_m2scaler_enabled(NULL, NULL) == true);
	assert(hakios_r918_ms_m2scaler_enabled("", "") == true);
	assert(hakios_r918_ms_m2scaler_enabled("1", "1") == true);
	assert(hakios_r918_ms_m2scaler_enabled("0", NULL) == false);
	assert(hakios_r918_ms_m2scaler_enabled(NULL, "0") == false);
	assert(hakios_r918_ms_m2scaler_enabled("1", "0") == false);
	assert(hakios_r918_ms_m2scaler_enabled("0", "1") == false);
	assert(hakios_r918_ms_m2scaler_enabled("0", "0") == false);
	assert(hakios_r918_ms_m2scaler_enabled("01", "01") == true);
	assert(strcmp(HAKIOS_R918_MS_M2SCALER_ENV, "HAKIOS_R918_MS_M2SCALER") == 0);
	assert((uint32_t)HAKIOS_R917_IORETURN_NO_DEVICE == 0xe00002c0u);
}

static void
test_dual_target_planner(void)
{
	int priv_dummy = 1;
	int thunk_dummy = 2;
	void *p = NULL;
	void *t = NULL;

	/* 1. Standard 20F66 case: PrivateFrameworks entry != IOSurface.framework thunk */
	assert(hakios_r918_ms_m2scaler_plan_targets(&priv_dummy, &thunk_dummy, &p, &t) == 2);
	assert(p == &priv_dummy);
	assert(t == &thunk_dummy);

	/* 2. Identical pointers must deduplicate so target is never double-patched */
	assert(hakios_r918_ms_m2scaler_plan_targets(&priv_dummy, &priv_dummy, &p, &t) == 1);
	assert(p == &priv_dummy);
	assert(t == NULL);

	/* 3. PrivateFrameworks only (RTLD_DEFAULT missed) */
	assert(hakios_r918_ms_m2scaler_plan_targets(&priv_dummy, NULL, &p, &t) == 1);
	assert(p == &priv_dummy);
	assert(t == NULL);

	/* 4. Thunk only (PrivateFrameworks dlopen failed) */
	assert(hakios_r918_ms_m2scaler_plan_targets(NULL, &thunk_dummy, &p, &t) == 1);
	assert(p == NULL);
	assert(t == &thunk_dummy);

	/* 5. Both NULL */
	p = &priv_dummy;
	t = &thunk_dummy;
	assert(hakios_r918_ms_m2scaler_plan_targets(NULL, NULL, &p, &t) == 0);
	assert(p == NULL);
	assert(t == NULL);

	/* 6. NULL output pointers tolerated */
	assert(hakios_r918_ms_m2scaler_plan_targets(&priv_dummy, &thunk_dummy, NULL, NULL) == 2);
	assert(hakios_r918_ms_m2scaler_plan_targets(&priv_dummy, &priv_dummy, &p, NULL) == 1);
	assert(p == &priv_dummy);
}

static void
test_combine_ok_and_both_20f66_prologues(void)
{
	assert(hakios_r918_ms_m2scaler_combine_ok(0, 0) == 0);
	assert(hakios_r918_ms_m2scaler_combine_ok(1, 0) == 1);
	assert(hakios_r918_ms_m2scaler_combine_ok(0, 1) == 1);
	assert(hakios_r918_ms_m2scaler_combine_ok(1, 1) == 1);

	/* Exact 20F66 PrivateFrameworks/IOSurfaceAccelerator @ 0x1d2e29b64 (.25 @ 0x1e1db64) */
	const uint32_t priv_20f66[4] = {
		0xd10143ffu, /* sub sp, sp, #0x50 */
		0xa9015ff8u, /* stp x24, x23, [sp, #0x10] */
		0xa90257f6u, /* stp x22, x21, [sp, #0x20] */
		0xa9034ff4u, /* stp x20, x19, [sp, #0x30] */
	};
	/* Exact 20F66 Frameworks/IOSurface forwarding thunk @ 0x1a3932368 (.11 @ 0x139e368) */
	const uint32_t thunk_20f66[4] = {
		0xa9bd57f6u, /* stp x22, x21, [sp, #-0x30]! */
		0xa9014ff4u, /* stp x20, x19, [sp, #0x10] */
		0xa9027bfdu, /* stp x29, x30, [sp, #0x20] */
		0x910083fdu, /* add x29, sp, #0x20 */
	};
	assert(hakios_r917_ms_m2scaler_prologue_safe(priv_20f66) == true);
	assert(hakios_r917_ms_m2scaler_prologue_safe(thunk_20f66) == true);
	assert(hakios_r917_ms_m2scaler_page_safe((uintptr_t)0x1d2e29b64ULL, 16384u) == true);
	assert(hakios_r917_ms_m2scaler_page_safe((uintptr_t)0x1a3932368ULL, 16384u) == true);

	/* Verify patching an already-patched jump word[0] (`ldr x16, #8`) is rejected */
	uint32_t patched[4] = { 0, 0, 0, 0 };
	assert(hakios_r917_ms_m2scaler_encode_jump(patched, (uintptr_t)0x10456789cULL) == true);
	assert(hakios_r917_ms_m2scaler_prologue_safe(patched) == false);
}

int
main(void)
{
	test_dual_kill_switch();
	test_dual_target_planner();
	test_combine_ok_and_both_20f66_prologues();
	printf("TEST_R918_VDEC_MS_M2SCALER_PASS (dual_kill+dedup_plan+both_20F66_prologues)\n");
	return 0;
}
