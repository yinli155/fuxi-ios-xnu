// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_auth_mkb_mc.h — Shared MobileKeyBag + ManagedConfiguration +
 * LocalAuthentication Passcode Bridge for libhakios.vpnfix.dylib and
 * libhakios.auth.dylib (CoreFoundation + libobjc + libSystem ONLY).
 */
#ifndef HAKIOS_AUTH_MKB_MC_H
#define HAKIOS_AUTH_MKB_MC_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct hakios_auth_mkb_mc_stats {
    int mkb_hooks;
    int mc_conn_hooks;
    int mc_mgr_hooks;
    int la_hooks;
};

/*
 * Arm MobileKeyBag C trampolines + MCProfileConnection / MCPasscodeManager
 * (+ optional LAPasscodeHelper) ObjC hooks.
 * Safe to call repeatedly (idempotent).
 * Never calls dlopen() for heavy frameworks during constructor when lazy=true.
 */
struct hakios_auth_mkb_mc_stats
hakios_auth_arm_mkb_and_mc(bool hook_mkb, bool hook_mc, bool hook_la, bool allow_dlopen);

/* Publish keybag/passcode/lockstatus Darwin notifications cleanly */
void hakios_auth_broadcast_state(bool passcode_set, bool locked, bool passcode_changed);

/* Get process-global default auth paths */
const struct hakios_auth_paths *hakios_auth_default_paths(void);

/* Shared arm64 absolute branch trampoline installer (vm_remap + vm_protect fallback) */
int hakios_auth_redirect_c_symbol(const char *sym_name, const char *dl_path,
                                  const char *needle1, const char *needle2,
                                  const void *replacement_fn, bool allow_dlopen);

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_AUTH_MKB_MC_H */
