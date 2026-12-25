#ifndef HAKIOS_R930_BG_FREEZE_H
#define HAKIOS_R930_BG_FREEZE_H

/*
 * R930-K46C: True-iOS Background 3-Second Non-Audio Third-Party App Freeze Policy
 *
 * Pure-C11, header-only, 0-FP/SIMD (`-mgeneral-regs-only`), bounded-stack (<= 256 B),
 * zero-allocation single-source-of-truth logic shared by:
 *   - bsd/dev/hakios.cpufreq.c (bg_duty_lock / bg_duty_thread / foreground focus hooks)
 *   - bsd/vm/vm_unix.c (sys_pid_suspend / sys_pid_resume hooks)
 *   - bsd/dev/hakios.fuxi_audio.c (hakios_fuxi_audio_is_active 2000ms tail helper)
 *   - Host O2 + ASan/UBSan test suite (`kernel/tests/test_r930_bg_freeze.c`)
 *
 * Kill-Switch (0 B default boot-args delta):
 *   - `cpufreq_k46_bg_freeze` (default 1; set `cpufreq_k46_bg_freeze=0` in boot-args
 *     or sysctl to disable and immediately thaw all frozen background apps).
 *
 * Core Safety Invariants:
 *   1. Only `uid == 501` third-party main apps (`/var/containers/Bundle/Application/`
 *      or `/private/var/containers/Bundle/Application/`, containing `.app/` and NEVER
 *      `.appex/`) are eligible; all system daemons, SpringBoard/backboardd/audio/net
 *      services, and extensions are hardcoded exempt.
 *   2. Strict 0/1 suspend/resume conservation: `slot->frozen` transitions 0 -> 1 ONLY
 *      after `task_pidsuspend(t) == KERN_SUCCESS` (`hakios_r930_bg_commit_freeze`),
 *      and 1 -> 0 upon foreground focus / `sys_pid_resume` / `gpu_denied` clear /
 *      audio start / kill-switch / exit (`hakios_r930_bg_on_foreground_or_resume` or
 *      `hakios_r930_bg_commit_thaw`). Never double-suspends or double-resumes.
 *   3. Re-entering background while already tracked NEVER resets `enter_ms`.
 *   4. During active audio playback (or 2000ms tail), audio/music apps (e.g. QQMusic)
 *      return `HAKIOS_R930_BG_ACT_EXEMPT_AUDIO` while non-audio background apps
 *      (e.g. Aweme) still freeze cleanly at 3000ms.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R930_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R930_NOFP
#endif

#define HAKIOS_R930_BG_FREEZE_BOOT_ARG       "cpufreq_k46_bg_freeze"
#define HAKIOS_R930_BG_FREEZE_DEFAULT_EN     1u
#define HAKIOS_R930_BG_FREEZE_MAX_SLOTS      16u
#define HAKIOS_R930_BG_FREEZE_GRACE_MS       3000u
#define HAKIOS_R930_BG_FREEZE_AUDIO_TAIL_MS  2000u
#define HAKIOS_R930_BG_FREEZE_MOBILE_UID     501u
#define HAKIOS_R930_BG_FREEZE_COMM_LEN       32u
#define HAKIOS_R930_BG_FREEZE_MAX_SCAN_LEN   512u

typedef enum hakios_r930_bg_action {
	HAKIOS_R930_BG_ACT_NOOP = 0,
	HAKIOS_R930_BG_ACT_FREEZE = 1,
	HAKIOS_R930_BG_ACT_THAW = 2,
	HAKIOS_R930_BG_ACT_EXEMPT_AUDIO = 3,
} hakios_r930_bg_action_t;

typedef struct hakios_r930_bg_slot {
	bool     in_use;
	int32_t  pid;
	uint64_t enter_ms;
	bool     frozen;
	bool     is_audio_app;
	bool     audio_active_hint;
	char     comm[HAKIOS_R930_BG_FREEZE_COMM_LEN];
} hakios_r930_bg_slot_t;

typedef struct hakios_r930_bg_table {
	hakios_r930_bg_slot_t slots[HAKIOS_R930_BG_FREEZE_MAX_SLOTS];
	uint32_t grace_ms;
	uint64_t freeze_count;
	uint64_t thaw_count;
	uint64_t audio_exempt_count;
} hakios_r930_bg_table_t;

/* ========================================================================== *
 * Freestanding bounded pure-integer string helpers (0 libc dependency)       *
 * ========================================================================== */

static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_R930_BG_FREEZE_MAX_SCAN_LEN; i++) {
		char ca = a[i];
		char cb = b[i];
		if (ca != cb) {
			return false;
		}
		if (ca == '\0') {
			return true;
		}
	}
	return false;
}

static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_starts_with(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_R930_BG_FREEZE_MAX_SCAN_LEN; i++) {
		char cp = prefix[i];
		if (cp == '\0') {
			return true;
		}
		if (s[i] != cp) {
			return false;
		}
	}
	return false;
}

static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_contains(const char *haystack, const char *needle)
{
	if (haystack == NULL || needle == NULL || needle[0] == '\0') {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_R930_BG_FREEZE_MAX_SCAN_LEN && haystack[i] != '\0'; i++) {
		uint32_t j = 0u;
		while (j < HAKIOS_R930_BG_FREEZE_MAX_SCAN_LEN &&
		       needle[j] != '\0' &&
		       (i + j) < HAKIOS_R930_BG_FREEZE_MAX_SCAN_LEN &&
		       haystack[i + j] == needle[j]) {
			j++;
		}
		if (needle[j] == '\0') {
			return true;
		}
	}
	return false;
}

static inline void HAKIOS_R930_NOFP
hakios_r930_bg_copy_comm(char dst[HAKIOS_R930_BG_FREEZE_COMM_LEN], const char *src)
{
	uint32_t i = 0u;
	if (src != NULL) {
		for (; i + 1u < HAKIOS_R930_BG_FREEZE_COMM_LEN && src[i] != '\0'; i++) {
			dst[i] = src[i];
		}
	}
	for (; i < HAKIOS_R930_BG_FREEZE_COMM_LEN; i++) {
		dst[i] = '\0';
	}
}

/* ========================================================================== *
 * Process classification, system whitelist & audio-app helpers               *
 * ========================================================================== */

/*
 * Hardcoded never-freeze list for critical system daemons, UI shells, audio/network
 * services, and app extensions. Never matches third-party main apps like Aweme,
 * CoolMarket, Chrome, QQ, or QQMusic.
 */
/*
 * R953 VPN/NetworkExtension exemption: never freeze VPN tunnel providers, VPN
 * host apps (shared AppGroup/IPC with tunnel), or core networking/NE daemons.
 * p_comm is truncated to MAXCOMLEN (16) chars, so exact names plus substring
 * fallbacks for PacketTunnel/.tunnel/Tunnel cover bundled extensions.
 */
static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_is_vpn_or_net_comm(const char *comm)
{
	static const char *const k_vpn_exact[] = {
		"PacketTunnel",
		"NEProvider",
		"NEPacketTunnel",
		"nesessionmanager",
		"nehelper",
		"neagent",
		"configd",
		"mDNSResponder",
		"followupd",
		"profiled",
		"coreauthd",
		"SHProcess",
		"SCHelper",
		"Shadowrocket",
		"Surge",
		"Stash",
		"Quantumult",
		"Loon",
		"Potatso",
		"Karing",
		"V2Box",
		"Streisand",
		"Hiddify",
		"WireGuard",
		"OpenVPN",
		"SingBox",
		"Clash",
		"Mihomo",
		"Tailscale",
	};

	if (comm == NULL || comm[0] == '\0') {
		return true; /* Fail-closed: never freeze unidentified processes */
	}
	for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_vpn_exact) / sizeof(k_vpn_exact[0])); i++) {
		if (hakios_r930_bg_streq(comm, k_vpn_exact[i])) {
			return true;
		}
	}
	if (hakios_r930_bg_contains(comm, "PacketTunnel") ||
	    hakios_r930_bg_contains(comm, ".tunnel") ||
	    hakios_r930_bg_contains(comm, "Tunnel")) {
		return true;
	}
	return false;
}

static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_is_system_exempt_comm(const char *comm)
{
	static const char *const k_exempt_exact[] = {
		"launchd",
		"kernel_task",
		"SpringBoard",
		"backboardd",
		"mediaserverd",
		"audiomxd",
		"coreaudiod",
		"apsd",
		"runningboardd",
		"wifid",
		"CommCenter",
		"nsurlsessiond",
		"mDNSResponder",
		"ReportCrash",
		"Preferences",
		"MobileSafari",
		"amfid",
		"installd",
		"locationd",
		"lsd",
		"cfprefsd",
		"UserEventAgent",
		"tccd",
		"securityd",
		"WindowServer",
		"MediaRemoteUI",
		"ClockAngel",
		"PosterBoard",
		"AegirPoster",
		"Carousel",
		"containermanager",
		"containermanagerd",
		"com.apple.WebKit",
	};

	if (comm == NULL || comm[0] == '\0') {
		return true; /* Fail-closed: never freeze unidentified processes */
	}
	for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_exempt_exact) / sizeof(k_exempt_exact[0])); i++) {
		if (hakios_r930_bg_streq(comm, k_exempt_exact[i])) {
			return true;
		}
	}
	if (hakios_r930_bg_is_vpn_or_net_comm(comm)) {
		return true;
	}
	if (hakios_r930_bg_starts_with(comm, "com.apple.")) {
		return true;
	}
	if (hakios_r930_bg_contains(comm, ".appex") ||
	    hakios_r930_bg_contains(comm, "Extension") ||
	    hakios_r930_bg_contains(comm, "Exten") ||
	    hakios_r930_bg_contains(comm, "exten") ||
	    hakios_r930_bg_contains(comm, "Widget") ||
	    hakios_r930_bg_contains(comm, "Poster")) {
		return true;
	}
	return false;
}

/*
 * Returns true iff `exec_path` belongs to a third-party main application bundle
 * under `/var/containers/Bundle/Application/` or `/private/var/containers/Bundle/Application/`,
 * contains `.app/`, and is NOT an `.appex` extension binary.
 */
static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_is_third_party_app_path(const char *exec_path)
{
	if (exec_path == NULL || exec_path[0] == '\0') {
		return false;
	}
	bool under_bundle =
	    hakios_r930_bg_starts_with(exec_path, "/var/containers/Bundle/Application/") ||
	    hakios_r930_bg_starts_with(exec_path, "/private/var/containers/Bundle/Application/");
	if (!under_bundle) {
		return false;
	}
	if (!hakios_r930_bg_contains(exec_path, ".app/")) {
		return false;
	}
	if (hakios_r930_bg_contains(exec_path, ".appex/") ||
	    hakios_r930_bg_contains(exec_path, ".appex")) {
		return false;
	}
	return true;
}

/*
 * Full eligibility gate combining uid == 501, system comm exemption, and
 * third-party bundle path check (fail-closed when exec_path is missing).
 */
static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_is_eligible_third_party(uint32_t uid, const char *comm, const char *exec_path)
{
	if (uid != HAKIOS_R930_BG_FREEZE_MOBILE_UID) {
		return false;
	}
	if (hakios_r930_bg_is_system_exempt_comm(comm)) {
		return false;
	}
	return hakios_r930_bg_is_third_party_app_path(exec_path);
}

/*
 * Known background music/audio playback apps exempted while hardware audio
 * playback (including 2000ms tail grace) is active.
 */
static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_is_audio_app_comm(const char *comm)
{
	static const char *const k_audio_apps[] = {
		"QQMusic",
		"NeteaseMusic",
		"CloudMusic",
		"Music",
		"AppleMusic",
		"Spotify",
		"Podcasts",
		"KuGou",
		"KugouMusic",
		"Kuwo",
		"MiguMusic",
		"Ximalaya",
		"Himalaya",
		"QingTing",
	};

	if (comm == NULL || comm[0] == '\0') {
		return false;
	}
	for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_audio_apps) / sizeof(k_audio_apps[0])); i++) {
		if (hakios_r930_bg_streq(comm, k_audio_apps[i])) {
			return true;
		}
	}
	return false;
}

/*
 * Pure helper for `hakios.fuxi_audio.c::hakios_fuxi_audio_is_active()`:
 * Returns true if audio hardware is currently playing OR stopped less than
 * `tail_ms` (default 2000ms) ago.
 */
static inline bool HAKIOS_R930_NOFP
hakios_r930_audio_is_active_window(bool hw_playing, uint64_t now_ms,
    uint64_t last_stop_ms, uint32_t tail_ms)
{
	if (hw_playing) {
		return true;
	}
	if (last_stop_ms == 0ull || now_ms < last_stop_ms) {
		return false;
	}
	uint32_t eff_tail = (tail_ms > 0u) ? tail_ms : HAKIOS_R930_BG_FREEZE_AUDIO_TAIL_MS;
	return ((now_ms - last_stop_ms) < (uint64_t)eff_tail);
}

/* ========================================================================== *
 * 16-slot 0/1-conserving background freeze state machine                     *
 * ========================================================================== */

static inline void HAKIOS_R930_NOFP
hakios_r930_bg_slot_clear(hakios_r930_bg_slot_t *slot)
{
	if (slot == NULL) {
		return;
	}
	slot->in_use = false;
	slot->pid = 0;
	slot->enter_ms = 0ull;
	slot->frozen = false;
	slot->is_audio_app = false;
	slot->audio_active_hint = false;
	for (uint32_t i = 0u; i < HAKIOS_R930_BG_FREEZE_COMM_LEN; i++) {
		slot->comm[i] = '\0';
	}
}

static inline void HAKIOS_R930_NOFP
hakios_r930_bg_table_init(hakios_r930_bg_table_t *tbl, uint32_t grace_ms)
{
	if (tbl == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_R930_BG_FREEZE_MAX_SLOTS; i++) {
		hakios_r930_bg_slot_clear(&tbl->slots[i]);
	}
	tbl->grace_ms = (grace_ms > 0u) ? grace_ms : HAKIOS_R930_BG_FREEZE_GRACE_MS;
	tbl->freeze_count = 0ull;
	tbl->thaw_count = 0ull;
	tbl->audio_exempt_count = 0ull;
}

static inline int32_t HAKIOS_R930_NOFP
hakios_r930_bg_find_slot(const hakios_r930_bg_table_t *tbl, int32_t pid)
{
	if (tbl == NULL || pid <= 0) {
		return -1;
	}
	for (uint32_t i = 0u; i < HAKIOS_R930_BG_FREEZE_MAX_SLOTS; i++) {
		if (tbl->slots[i].in_use && tbl->slots[i].pid == pid) {
			return (int32_t)i;
		}
	}
	return -1;
}

/*
 * Register a backgrounded third-party app into the 16-slot table.
 * - Rejects pid <= 0, !is_third_party, or any system-exempt comm (returns -1).
 * - If `pid` is already tracked, NEVER resets `enter_ms` or `frozen` (returns
 *   existing slot index).
 * - Otherwise inserts into the first free slot with `frozen = false` and returns
 *   its index (`0..15`), or `-1` if all 16 slots are occupied.
 */
static inline int32_t HAKIOS_R930_NOFP
hakios_r930_bg_on_enter_bg(hakios_r930_bg_table_t *tbl, int32_t pid,
    const char *comm, bool is_third_party, uint64_t now_ms)
{
	if (tbl == NULL || pid <= 0 || !is_third_party) {
		return -1;
	}
	if (hakios_r930_bg_is_system_exempt_comm(comm)) {
		return -1;
	}
	int32_t free_idx = -1;
	for (uint32_t i = 0u; i < HAKIOS_R930_BG_FREEZE_MAX_SLOTS; i++) {
		if (tbl->slots[i].in_use) {
			if (tbl->slots[i].pid == pid) {
				/* Already tracked: NEVER reset enter_ms or frozen! */
				return (int32_t)i;
			}
		} else if (free_idx < 0) {
			free_idx = (int32_t)i;
		}
	}
	if (free_idx < 0) {
		return -1;
	}
	hakios_r930_bg_slot_t *s = &tbl->slots[(uint32_t)free_idx];
	s->in_use = true;
	s->pid = pid;
	s->enter_ms = now_ms;
	s->frozen = false;
	s->is_audio_app = hakios_r930_bg_is_audio_app_comm(comm);
	s->audio_active_hint = false;
	hakios_r930_bg_copy_comm(s->comm, comm);
	return free_idx;
}

/*
 * Optional per-process active audio ownership marker (e.g., if a non-default
 * audio player holds an active audio session).
 */
static inline void HAKIOS_R930_NOFP
hakios_r930_bg_set_audio_hint(hakios_r930_bg_table_t *tbl, int32_t pid, bool holds_audio)
{
	int32_t idx = hakios_r930_bg_find_slot(tbl, pid);
	if (idx >= 0) {
		tbl->slots[(uint32_t)idx].audio_active_hint = holds_audio;
	}
}

/*
 * Call on foreground focus transition, `sys_pid_resume`, `gpu_denied` clear,
 * memorystatus promotion, or process exit (< 1 ms synchronous thaw path).
 *
 * Atomically clears `frozen` and frees the slot. Returns `true` IFF the slot
 * was previously frozen (`frozen == true`) and the caller MUST invoke exactly
 * one `task_pidresume(t)`. Repeated calls for the same PID always return `false`,
 * guaranteeing strict 0/1 suspend/resume conservation.
 */
static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_on_foreground_or_resume(hakios_r930_bg_table_t *tbl, int32_t pid)
{
	int32_t idx = hakios_r930_bg_find_slot(tbl, pid);
	if (idx < 0) {
		return false;
	}
	hakios_r930_bg_slot_t *s = &tbl->slots[(uint32_t)idx];
	bool need_resume = s->frozen;
	if (need_resume) {
		tbl->thaw_count++;
	}
	hakios_r930_bg_slot_clear(s);
	return need_resume;
}

/*
 * Alias for process-exit cleanup: removes the slot and returns whether it had
 * been frozen (caller need not call task_pidresume on an already-exiting task,
 * or may do so safely before task teardown; slot is freed immediately so a
 * recycled PID can never inherit stale frozen state).
 */
static inline bool HAKIOS_R930_NOFP
hakios_r930_bg_on_proc_exit(hakios_r930_bg_table_t *tbl, int32_t pid)
{
	return hakios_r930_bg_on_foreground_or_resume(tbl, pid);
}

/*
 * Pure slot policy evaluation for `bg_duty_thread` periodic tick.
 * Does NOT mutate `slot->frozen` directly — caller invokes:
 *   - `HAKIOS_R930_BG_ACT_FREEZE`: call `task_pidsuspend(t)`, then if
 *     `KERN_SUCCESS` call `hakios_r930_bg_commit_freeze(tbl, slot)`.
 *   - `HAKIOS_R930_BG_ACT_THAW`: call `task_pidresume(t)`, then call
 *     `hakios_r930_bg_commit_thaw(tbl, slot, clear_slot)`.
 *   - `HAKIOS_R930_BG_ACT_EXEMPT_AUDIO`: keep running (caller may bump
 *     `tbl->audio_exempt_count`).
 *   - `HAKIOS_R930_BG_ACT_NOOP`: do nothing.
 *
 * Guarantees at most 1 `FREEZE` per slot until `THAW`.
 */
static inline hakios_r930_bg_action_t HAKIOS_R930_NOFP
hakios_r930_bg_tick_eval_slot(const hakios_r930_bg_slot_t *slot,
    uint64_t now_ms, int32_t fg_pid, bool audio_active,
    bool enabled, uint32_t grace_ms)
{
	if (slot == NULL || !slot->in_use || slot->pid <= 0) {
		return HAKIOS_R930_BG_ACT_NOOP;
	}
	/* Kill-Switch off -> thaw any frozen slot immediately */
	if (!enabled) {
		return slot->frozen ? HAKIOS_R930_BG_ACT_THAW : HAKIOS_R930_BG_ACT_NOOP;
	}
	/* Process became foreground -> thaw immediately */
	if (fg_pid > 0 && slot->pid == fg_pid) {
		return slot->frozen ? HAKIOS_R930_BG_ACT_THAW : HAKIOS_R930_BG_ACT_NOOP;
	}
	/* Defense-in-depth: never leave a system-exempt comm frozen */
	if (hakios_r930_bg_is_system_exempt_comm(slot->comm)) {
		return slot->frozen ? HAKIOS_R930_BG_ACT_THAW : HAKIOS_R930_BG_ACT_NOOP;
	}
	/* Active audio playback exemption (audio apps only; non-audio apps still freeze!) */
	if (audio_active && (slot->is_audio_app || slot->audio_active_hint)) {
		return slot->frozen ? HAKIOS_R930_BG_ACT_THAW : HAKIOS_R930_BG_ACT_EXEMPT_AUDIO;
	}
	/* 3000ms background grace threshold */
	uint32_t eff_grace = (grace_ms > 0u) ? grace_ms : HAKIOS_R930_BG_FREEZE_GRACE_MS;
	uint64_t elapsed_ms = (now_ms >= slot->enter_ms) ? (now_ms - slot->enter_ms) : 0ull;
	if (elapsed_ms < (uint64_t)eff_grace) {
		return slot->frozen ? HAKIOS_R930_BG_ACT_THAW : HAKIOS_R930_BG_ACT_NOOP;
	}
	/* Grace elapsed, not fg, not audio-exempt: freeze at most once */
	if (!slot->frozen) {
		return HAKIOS_R930_BG_ACT_FREEZE;
	}
	return HAKIOS_R930_BG_ACT_NOOP;
}

static inline void HAKIOS_R930_NOFP
hakios_r930_bg_commit_freeze(hakios_r930_bg_table_t *tbl, hakios_r930_bg_slot_t *slot)
{
	if (slot == NULL || !slot->in_use || slot->frozen) {
		return;
	}
	slot->frozen = true;
	if (tbl != NULL) {
		tbl->freeze_count++;
	}
}

static inline void HAKIOS_R930_NOFP
hakios_r930_bg_commit_thaw(hakios_r930_bg_table_t *tbl, hakios_r930_bg_slot_t *slot,
    bool clear_slot)
{
	if (slot == NULL) {
		return;
	}
	if (slot->frozen) {
		slot->frozen = false;
		if (tbl != NULL) {
			tbl->thaw_count++;
		}
	}
	if (clear_slot) {
		hakios_r930_bg_slot_clear(slot);
	}
}

/*
 * Bulk-thaw helper for Kill-Switch (`cpufreq_k46_bg_freeze=0`) or shutdown:
 * Clears `frozen` on every frozen slot, appends its PID to `out_pids` (up to
 * `max_pids`), increments `thaw_count`, optionally clears all slots, and returns
 * the number of PIDs for which the caller must invoke `task_pidresume(t)`.
 */
static inline uint32_t HAKIOS_R930_NOFP
hakios_r930_bg_thaw_all_collect(hakios_r930_bg_table_t *tbl, int32_t *out_pids,
    uint32_t max_pids, bool clear_slots)
{
	if (tbl == NULL) {
		return 0u;
	}
	uint32_t count = 0u;
	for (uint32_t i = 0u; i < HAKIOS_R930_BG_FREEZE_MAX_SLOTS; i++) {
		hakios_r930_bg_slot_t *s = &tbl->slots[i];
		if (!s->in_use) {
			continue;
		}
		if (s->frozen) {
			if (out_pids != NULL) {
				if (count >= max_pids) {
					break;
				}
				out_pids[count] = s->pid;
			}
			count++;
			s->frozen = false;
			tbl->thaw_count++;
		}
		if (clear_slots) {
			hakios_r930_bg_slot_clear(s);
		}
	}
	return count;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R930_BG_FREEZE_H */
