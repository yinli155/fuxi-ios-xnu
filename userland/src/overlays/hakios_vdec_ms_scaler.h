/*
 * hakios_r918_vdec_ms_m2scaler.h — Pure C11 host-testable dual-target policy helpers
 * for R918-VDECMS-M2SCALER-V2 (`libhakios.vdec_ms.dylib`, strictly `mediaserverd` ONLY):
 *   - Closes the final 3/69 `IOServiceMatchingfailed for: AppleM2ScalerCSCDriver` hits
 *     observed in frozen r917 (`xnu-return.log:L6358-6360`, immediately preceding
 *     `BWMultiFilterThumbnailNode bypassed Metal filter prepare`).
 *   - 20F66 DSC binary proof:
 *       * `dlsym(RTLD_DEFAULT, "IOSurfaceAcceleratorCreate")` resolves to
 *         `/System/Library/Frameworks/IOSurface.framework/IOSurface + 0x4368` (`0x1a3932368`),
 *         a lazy `dispatch_once` + `br x3` forwarding thunk (caught 66/69 calls in r917).
 *       * The sole implementation in all 41 20F66 DSC subcaches that emits
 *         `"IOServiceMatchingfailed for: %s\n"` is
 *         `/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator`
 *         `+ 0xb64` (`0x1d2e29b64`), which `CMCapture` in `mediaserverd` links directly (3 calls).
 *   - Strategy: unconditionally resolve `priv_sym` from PrivateFrameworks/IOSurfaceAccelerator
 *     AND `rtld_sym` from `RTLD_DEFAULT`, deduplicate them via pure-C11 planner so the same
 *     entry address is never double-patched, and arm 16B atomic `vm_remap` hooks on both.
 *   - Zero extra `LC_LOAD_DYLIB`, zero ObjC, zero static PrivateFrameworks links.
 *   - Escape hatches: `HAKIOS_R917_MS_M2SCALER=0` or `HAKIOS_R918_MS_M2SCALER=0`.
 */
#ifndef HAKIOS_R918_VDEC_MS_M2SCALER_H
#define HAKIOS_R918_VDEC_MS_M2SCALER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hakios_r917_vdec_ms_m2scaler.h"

#define HAKIOS_R918_MS_M2SCALER_ENV "HAKIOS_R918_MS_M2SCALER"

static inline bool
hakios_r918_ms_m2scaler_enabled(const char *env_r917, const char *env_r918)
{
	if (!hakios_r917_ms_m2scaler_enabled(env_r917)) {
		return false;
	}
	if (!hakios_r917_ms_m2scaler_enabled(env_r918)) {
		return false;
	}
	return true;
}

/*
 * Plan dual atomic-entry-hook targets without ever double-patching an address:
 *   - `*out_priv`  receives `priv_sym` (real PrivateFrameworks/IOSurfaceAccelerator entry, or NULL).
 *   - `*out_thunk` receives `rtld_sym` ONLY when non-NULL and distinct from `priv_sym`.
 * Returns the number of distinct non-NULL targets (0, 1, or 2).
 */
static inline int
hakios_r918_ms_m2scaler_plan_targets(void *priv_sym, void *rtld_sym,
    void **out_priv, void **out_thunk)
{
	void *p = priv_sym;
	void *t = (rtld_sym != NULL && rtld_sym != priv_sym) ? rtld_sym : NULL;
	if (out_priv != NULL) {
		*out_priv = p;
	}
	if (out_thunk != NULL) {
		*out_thunk = t;
	}
	return (p != NULL ? 1 : 0) + (t != NULL ? 1 : 0);
}

static inline int
hakios_r918_ms_m2scaler_combine_ok(int ok_priv, int ok_thunk)
{
	return (ok_priv != 0 || ok_thunk != 0) ? 1 : 0;
}

#endif /* HAKIOS_R918_VDEC_MS_M2SCALER_H */
