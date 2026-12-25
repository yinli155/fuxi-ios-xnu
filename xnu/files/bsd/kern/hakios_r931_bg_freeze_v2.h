#ifndef HAKIOS_R931_BG_FREEZE_V2_H
#define HAKIOS_R931_BG_FREEZE_V2_H

/*
 * R931-K47B: True-iOS Background 3-Second Non-Audio Third-Party App Freeze Policy v2
 *
 * Pure-C11, header-only, freestanding (0 libc deps), 0-FP/SIMD (`-mgeneral-regs-only`),
 * bounded-stack (<= 256 B), zero-allocation single-source-of-truth logic shared by:
 *   - bsd/dev/hakios.cpufreq.c (bg_duty_lock / bg_duty_thread / focus switch / 500ms patrol)
 *   - bsd/kern/kern_exec.c (64-slot third-party app registry on exec)
 *   - bsd/vm/vm_unix.c (sys_pid_suspend / sys_pid_resume hooks)
 *   - iokit/Kernel/hakios.gpu.cpp (gpu_denied hooks)
 *   - bsd/kern/kern_exit.c (proc_exit cleanup)
 *   - bsd/dev/hakios.fuxi_audio.c (5000ms audio tail window helper)
 *   - Host O2 + ASan/UBSan test suite (`kernel/tests/test_r931_bg_freeze_v2.c`)
 *
 * Upgrades over r930 K46C:
 *   1. 64-slot third-party app registry (`HAKIOS_K47_TP_REG_MAX = 64`) with PID-reuse
 *      generation tracking (`gen_id`) and safe eviction (evicts oldest inactive slot
 *      first, NEVER evicts any currently frozen slot).
 *   2. Dual background-entry triggers eliminating the `runningboardd` freeze-assertion
 *      & CPU-only background escape blindspot (e.g. `Aweme[271]` burning 92% CPU):
 *        - Trigger 1 (`hakios_k47_note_fg_switch`): instant `< 1 ms` thaw of `new_fg_pid`
 *          + immediate idempotent background timer start for `prev_fg_pid`.
 *        - Trigger 2 (`hakios_k47_patrol_candidate`): 500ms `bg_duty_thread` patrol
 *          idempotently registers any `pid != current_fg_pid && is_gpu_denied` third-party
 *          app without ever resetting an existing `enter_ms`.
 *   3. Strict `#2606` unlocked `task_pidsuspend`/`task_pidresume` conservation with
 *      `hakios_k47_verify_post_suspend_commit()` race-window rollback detection.
 *   4. 5000ms active audio tail exemption (`QQMusic` zero false freeze while non-audio
 *      background apps like `Aweme` still freeze cleanly at 3000ms).
 *
 * Kill-Switches (0 B default boot-args delta):
 *   - `cpufreq_k46_bg_freeze=0` or `hakios_k47_bgfreeze=0` disables and thaws all slots.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R931_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R931_NOFP
#endif

#define HAKIOS_K47_BOOT_ARG_K46       "cpufreq_k46_bg_freeze"
#define HAKIOS_K47_BOOT_ARG_K47       "hakios_k47_bgfreeze"
#define HAKIOS_K47_DEFAULT_EN         1u
#define HAKIOS_K47_TP_REG_MAX         64u
#define HAKIOS_K47_BG_MAX_SLOTS       16u
#define HAKIOS_K47_GRACE_MS           3000u
#define HAKIOS_K47_PATROL_MS          500u
#define HAKIOS_K47_AUDIO_TAIL_MS      5000u
#define HAKIOS_K47_MOBILE_UID         501u
#define HAKIOS_K47_COMM_LEN           32u
#define HAKIOS_K47_MAX_SCAN_LEN       512u

/* Background-entry source bitmask */
#define HAKIOS_K47_SRC_NONE           0u
#define HAKIOS_K47_SRC_FG_SWITCH      (1u << 0)
#define HAKIOS_K47_SRC_PATROL_GPU     (1u << 1)
#define HAKIOS_K47_SRC_PID_SUSPEND    (1u << 2)
#define HAKIOS_K47_SRC_GPU_DENIED_CB  (1u << 3)

typedef enum hakios_k47_bg_action {
	HAKIOS_K47_ACT_NOOP = 0,
	HAKIOS_K47_ACT_FREEZE = 1,
	HAKIOS_K47_ACT_THAW = 2,
	HAKIOS_K47_ACT_EXEMPT_AUDIO = 3,
} hakios_k47_bg_action_t;

typedef enum hakios_k47_patrol_result {
	HAKIOS_K47_PATROL_NOOP = 0,
	HAKIOS_K47_PATROL_ENTERED = 1,
	HAKIOS_K47_PATROL_ALREADY_TRACKED = 2,
	HAKIOS_K47_PATROL_NEED_THAW = 3,
} hakios_k47_patrol_result_t;

typedef struct hakios_k47_tp_reg {
	bool     in_use;
	int32_t  pid;
	uint64_t gen_id;
	uint64_t last_seen_ms;
	bool     is_third_party;
	bool     is_system_exempt;
	bool     is_audio_app;
	char     comm[HAKIOS_K47_COMM_LEN];
} hakios_k47_tp_reg_t;

typedef struct hakios_k47_bg_slot {
	bool     in_use;
	int32_t  pid;
	uint64_t gen_id;
	uint64_t enter_ms;
	bool     frozen;
	bool     is_audio_app;
	bool     audio_active_hint;
	uint32_t source_mask;
	char     comm[HAKIOS_K47_COMM_LEN];
} hakios_k47_bg_slot_t;

typedef struct hakios_k47_state {
	hakios_k47_tp_reg_t  tp_reg[HAKIOS_K47_TP_REG_MAX];
	hakios_k47_bg_slot_t bg_slots[HAKIOS_K47_BG_MAX_SLOTS];
	int32_t  current_fg_pid;
	uint32_t grace_ms;
	uint32_t audio_tail_ms;
	uint64_t freeze_count;
	uint64_t thaw_count;
	uint64_t rollback_thaw_count;
	uint64_t audio_exempt_count;
	uint64_t fg_switch_entries;
	uint64_t patrol_entries;
	uint64_t reg_evictions;
} hakios_k47_state_t;

/* ========================================================================== *
 * Freestanding bounded pure-integer string helpers (0 libc dependency)       *
 * ========================================================================== */

static inline bool HAKIOS_R931_NOFP
hakios_k47_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_K47_MAX_SCAN_LEN; i++) {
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

static inline bool HAKIOS_R931_NOFP
hakios_k47_starts_with(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_K47_MAX_SCAN_LEN; i++) {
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

static inline bool HAKIOS_R931_NOFP
hakios_k47_contains(const char *haystack, const char *needle)
{
	if (haystack == NULL || needle == NULL || needle[0] == '\0') {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_K47_MAX_SCAN_LEN && haystack[i] != '\0'; i++) {
		uint32_t j = 0u;
		while (j < HAKIOS_K47_MAX_SCAN_LEN &&
		       needle[j] != '\0' &&
		       (i + j) < HAKIOS_K47_MAX_SCAN_LEN &&
		       haystack[i + j] == needle[j]) {
			j++;
		}
		if (needle[j] == '\0') {
			return true;
		}
	}
	return false;
}

static inline void HAKIOS_R931_NOFP
hakios_k47_copy_comm(char dst[HAKIOS_K47_COMM_LEN], const char *src)
{
	uint32_t i = 0u;
	if (src != NULL) {
		for (; i + 1u < HAKIOS_K47_COMM_LEN && src[i] != '\0'; i++) {
			dst[i] = src[i];
		}
	}
	for (; i < HAKIOS_K47_COMM_LEN; i++) {
		dst[i] = '\0';
	}
}

/* ========================================================================== *
 * Process classification, system whitelist & audio-app helpers               *
 * ========================================================================== */

/*
 * R953 VPN/NetworkExtension exemption: never freeze VPN tunnel providers, VPN
 * host apps (shared AppGroup/IPC with tunnel), or core networking/NE daemons.
 * p_comm is truncated to MAXCOMLEN (16) chars, so exact names plus substring
 * fallbacks for PacketTunnel/.tunnel/Tunnel cover bundled extensions.
 */
static inline bool HAKIOS_R931_NOFP
hakios_k47_is_vpn_or_net_comm(const char *comm)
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
		if (hakios_k47_streq(comm, k_vpn_exact[i])) {
			return true;
		}
	}
	if (hakios_k47_contains(comm, "PacketTunnel") ||
	    hakios_k47_contains(comm, ".tunnel") ||
	    hakios_k47_contains(comm, "Tunnel")) {
		return true;
	}
	return false;
}

static inline bool HAKIOS_R931_NOFP
hakios_k47_is_system_exempt_comm(const char *comm)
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
		"ReplayKitAngel",
		"containermanager",
		"containermanagerd",
		"com.apple.WebKit",
	};

	if (comm == NULL || comm[0] == '\0') {
		return true;
	}
	for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_exempt_exact) / sizeof(k_exempt_exact[0])); i++) {
		if (hakios_k47_streq(comm, k_exempt_exact[i])) {
			return true;
		}
	}
	if (hakios_k47_is_vpn_or_net_comm(comm)) {
		return true;
	}
	if (hakios_k47_starts_with(comm, "com.apple.")) {
		return true;
	}
	if (hakios_k47_contains(comm, ".appex") ||
	    hakios_k47_contains(comm, "Extension") ||
	    hakios_k47_contains(comm, "Exten") ||
	    hakios_k47_contains(comm, "exten") ||
	    hakios_k47_contains(comm, "Widget") ||
	    hakios_k47_contains(comm, "Poster")) {
		return true;
	}
	return false;
}

static inline bool HAKIOS_R931_NOFP
hakios_k47_is_third_party_app_path(const char *exec_path)
{
	if (exec_path == NULL || exec_path[0] == '\0') {
		return false;
	}
	if (hakios_k47_contains(exec_path, ".appex/") ||
	    hakios_k47_contains(exec_path, ".appex")) {
		return false;
	}
	if (!hakios_k47_contains(exec_path, "/Bundle/Application/")) {
		return false;
	}
	if (!hakios_k47_contains(exec_path, ".app/")) {
		return false;
	}
	return true;
}

/*
 * Relaxed R931 third-party registration predicate:
 *   uid == 501 && (IMGPF_R865_APP_BUNDLE || path contains /Bundle/Application/)
 *   && not .appex && not system_exempt && not system root directory.
 */
static inline bool HAKIOS_R931_NOFP
hakios_k47_is_eligible_third_party(uint32_t uid, const char *comm,
    const char *exec_path, bool is_app_bundle_flag)
{
	if (uid != HAKIOS_K47_MOBILE_UID) {
		return false;
	}
	if (hakios_k47_is_system_exempt_comm(comm)) {
		return false;
	}
	if (exec_path != NULL && exec_path[0] != '\0') {
		if (hakios_k47_contains(exec_path, ".appex/") ||
		    hakios_k47_contains(exec_path, ".appex")) {
			return false;
		}
		if (hakios_k47_starts_with(exec_path, "/System/") ||
		    hakios_k47_starts_with(exec_path, "/usr/") ||
		    hakios_k47_starts_with(exec_path, "/Applications/") ||
		    hakios_k47_starts_with(exec_path, "/sbin/") ||
		    hakios_k47_starts_with(exec_path, "/bin/")) {
			return false;
		}
		if (hakios_k47_contains(exec_path, "/Bundle/Application/")) {
			return true;
		}
	}
	return is_app_bundle_flag;
}

static inline bool HAKIOS_R931_NOFP
hakios_k47_is_audio_app_comm(const char *comm)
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
		if (hakios_k47_streq(comm, k_audio_apps[i])) {
			return true;
		}
	}
	return false;
}

static inline bool HAKIOS_R931_NOFP
hakios_k47_audio_is_active_window(bool hw_playing, uint64_t now_ms,
    uint64_t last_stop_ms, uint32_t tail_ms)
{
	if (hw_playing) {
		return true;
	}
	if (last_stop_ms == 0ull || now_ms < last_stop_ms) {
		return false;
	}
	uint32_t eff_tail = (tail_ms > 0u) ? tail_ms : HAKIOS_K47_AUDIO_TAIL_MS;
	return ((now_ms - last_stop_ms) < (uint64_t)eff_tail);
}

/* ========================================================================== *
 * Internal slot helpers                                                      *
 * ========================================================================== */

static inline void HAKIOS_R931_NOFP
hakios_k47_tp_reg_clear(hakios_k47_tp_reg_t *r)
{
	if (r == NULL) {
		return;
	}
	r->in_use = false;
	r->pid = 0;
	r->gen_id = 0ull;
	r->last_seen_ms = 0ull;
	r->is_third_party = false;
	r->is_system_exempt = false;
	r->is_audio_app = false;
	for (uint32_t i = 0u; i < HAKIOS_K47_COMM_LEN; i++) {
		r->comm[i] = '\0';
	}
}

static inline void HAKIOS_R931_NOFP
hakios_k47_bg_slot_clear(hakios_k47_bg_slot_t *s)
{
	if (s == NULL) {
		return;
	}
	s->in_use = false;
	s->pid = 0;
	s->gen_id = 0ull;
	s->enter_ms = 0ull;
	s->frozen = false;
	s->is_audio_app = false;
	s->audio_active_hint = false;
	s->source_mask = HAKIOS_K47_SRC_NONE;
	for (uint32_t i = 0u; i < HAKIOS_K47_COMM_LEN; i++) {
		s->comm[i] = '\0';
	}
}

static inline void HAKIOS_R931_NOFP
hakios_k47_state_init(hakios_k47_state_t *st, uint32_t grace_ms, uint32_t audio_tail_ms)
{
	if (st == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_K47_TP_REG_MAX; i++) {
		hakios_k47_tp_reg_clear(&st->tp_reg[i]);
	}
	for (uint32_t i = 0u; i < HAKIOS_K47_BG_MAX_SLOTS; i++) {
		hakios_k47_bg_slot_clear(&st->bg_slots[i]);
	}
	st->current_fg_pid = 0;
	st->grace_ms = (grace_ms > 0u) ? grace_ms : HAKIOS_K47_GRACE_MS;
	st->audio_tail_ms = (audio_tail_ms > 0u) ? audio_tail_ms : HAKIOS_K47_AUDIO_TAIL_MS;
	st->freeze_count = 0ull;
	st->thaw_count = 0ull;
	st->rollback_thaw_count = 0ull;
	st->audio_exempt_count = 0ull;
	st->fg_switch_entries = 0ull;
	st->patrol_entries = 0ull;
	st->reg_evictions = 0ull;
}

static inline int32_t HAKIOS_R931_NOFP
hakios_k47_find_tp_reg(const hakios_k47_state_t *st, int32_t pid)
{
	if (st == NULL || pid <= 0) {
		return -1;
	}
	for (uint32_t i = 0u; i < HAKIOS_K47_TP_REG_MAX; i++) {
		if (st->tp_reg[i].in_use && st->tp_reg[i].pid == pid) {
			return (int32_t)i;
		}
	}
	return -1;
}

static inline int32_t HAKIOS_R931_NOFP
hakios_k47_find_bg_slot(const hakios_k47_state_t *st, int32_t pid)
{
	if (st == NULL || pid <= 0) {
		return -1;
	}
	for (uint32_t i = 0u; i < HAKIOS_K47_BG_MAX_SLOTS; i++) {
		if (st->bg_slots[i].in_use && st->bg_slots[i].pid == pid) {
			return (int32_t)i;
		}
	}
	return -1;
}

static inline bool HAKIOS_R931_NOFP
hakios_k47_pid_is_frozen(const hakios_k47_state_t *st, int32_t pid)
{
	int32_t idx = hakios_k47_find_bg_slot(st, pid);
	return (idx >= 0 && st->bg_slots[(uint32_t)idx].frozen);
}

/* ========================================================================== *
 * 64-slot Third-Party App Registry (eviction NEVER touches frozen slots!)    *
 * ========================================================================== */

static inline int32_t HAKIOS_R931_NOFP
hakios_k47_tp_register(hakios_k47_state_t *st, int32_t pid, uint64_t gen_id,
    const char *comm, bool is_third_party, bool is_system_exempt, uint64_t now_ms)
{
	if (st == NULL || pid <= 0) {
		return -1;
	}
	bool eff_exempt = is_system_exempt || hakios_k47_is_system_exempt_comm(comm);
	bool eff_tp = is_third_party && !eff_exempt;

	int32_t existing = hakios_k47_find_tp_reg(st, pid);
	if (existing >= 0) {
		hakios_k47_tp_reg_t *r = &st->tp_reg[(uint32_t)existing];
		bool reused_pid = (gen_id != 0ull && r->gen_id != 0ull && r->gen_id != gen_id);
		if (reused_pid) {
			/* PID reused by a new process: clear stale non-frozen bg tracking */
			int32_t bg_idx = hakios_k47_find_bg_slot(st, pid);
			if (bg_idx >= 0 && !st->bg_slots[(uint32_t)bg_idx].frozen) {
				hakios_k47_bg_slot_clear(&st->bg_slots[(uint32_t)bg_idx]);
			}
		}
		if (gen_id != 0ull) {
			r->gen_id = gen_id;
		}
		r->last_seen_ms = now_ms;
		r->is_third_party = eff_tp;
		r->is_system_exempt = eff_exempt;
		r->is_audio_app = eff_tp && hakios_k47_is_audio_app_comm(comm);
		hakios_k47_copy_comm(r->comm, comm);
		return existing;
	}

	/* Find first free slot */
	int32_t target = -1;
	for (uint32_t i = 0u; i < HAKIOS_K47_TP_REG_MAX; i++) {
		if (!st->tp_reg[i].in_use) {
			target = (int32_t)i;
			break;
		}
	}

	/* Table full: evict oldest inactive slot (Pass 1: not in bg_slots; Pass 2: not frozen) */
	if (target < 0) {
		int32_t pass1_idx = -1;
		uint64_t pass1_ts = (~(uint64_t)0ull);
		int32_t pass2_idx = -1;
		uint64_t pass2_ts = (~(uint64_t)0ull);

		for (uint32_t i = 0u; i < HAKIOS_K47_TP_REG_MAX; i++) {
			const hakios_k47_tp_reg_t *cand = &st->tp_reg[i];
			int32_t bg_idx = hakios_k47_find_bg_slot(st, cand->pid);
			if (bg_idx >= 0 && st->bg_slots[(uint32_t)bg_idx].frozen) {
				continue; /* HARD RULE: NEVER evict any frozen slot! */
			}
			if (bg_idx < 0 && cand->pid != st->current_fg_pid) {
				if (pass1_idx < 0 || cand->last_seen_ms < pass1_ts) {
					pass1_idx = (int32_t)i;
					pass1_ts = cand->last_seen_ms;
				}
			} else {
				if (pass2_idx < 0 || cand->last_seen_ms < pass2_ts) {
					pass2_idx = (int32_t)i;
					pass2_ts = cand->last_seen_ms;
				}
			}
		}
		target = (pass1_idx >= 0) ? pass1_idx : pass2_idx;
		if (target < 0) {
			return -1;
		}
		st->reg_evictions++;
	}

	hakios_k47_tp_reg_t *slot = &st->tp_reg[(uint32_t)target];
	slot->in_use = true;
	slot->pid = pid;
	slot->gen_id = gen_id;
	slot->last_seen_ms = now_ms;
	slot->is_third_party = eff_tp;
	slot->is_system_exempt = eff_exempt;
	slot->is_audio_app = eff_tp && hakios_k47_is_audio_app_comm(comm);
	hakios_k47_copy_comm(slot->comm, comm);
	return target;
}

static inline void HAKIOS_R931_NOFP
hakios_k47_tp_unregister(hakios_k47_state_t *st, int32_t pid)
{
	int32_t idx = hakios_k47_find_tp_reg(st, pid);
	if (idx >= 0) {
		hakios_k47_tp_reg_clear(&st->tp_reg[(uint32_t)idx]);
	}
}

/* ========================================================================== *
 * Background entry, foreground thaw, dual triggers & 0/1 conservation        *
 * ========================================================================== */

static inline int32_t HAKIOS_R931_NOFP
hakios_k47_bg_enter_internal(hakios_k47_state_t *st, int32_t pid, uint64_t gen_id,
    const char *comm, bool is_third_party, uint32_t src_bit, uint64_t now_ms,
    bool *out_was_new)
{
	if (out_was_new != NULL) {
		*out_was_new = false;
	}
	if (st == NULL || pid <= 0 || !is_third_party) {
		return -1;
	}
	if (hakios_k47_is_system_exempt_comm(comm)) {
		return -1;
	}
	int32_t free_idx = -1;
	for (uint32_t i = 0u; i < HAKIOS_K47_BG_MAX_SLOTS; i++) {
		if (st->bg_slots[i].in_use) {
			if (st->bg_slots[i].pid == pid) {
				/* Idempotent: NEVER reset enter_ms or frozen! */
				st->bg_slots[i].source_mask |= src_bit;
				return (int32_t)i;
			}
		} else if (free_idx < 0) {
			free_idx = (int32_t)i;
		}
	}
	if (free_idx < 0) {
		return -1;
	}
	hakios_k47_bg_slot_t *s = &st->bg_slots[(uint32_t)free_idx];
	s->in_use = true;
	s->pid = pid;
	s->gen_id = gen_id;
	s->enter_ms = now_ms;
	s->frozen = false;
	s->is_audio_app = hakios_k47_is_audio_app_comm(comm);
	s->audio_active_hint = false;
	s->source_mask = src_bit;
	hakios_k47_copy_comm(s->comm, comm);
	if (out_was_new != NULL) {
		*out_was_new = true;
	}
	return free_idx;
}

static inline int32_t HAKIOS_R931_NOFP
hakios_k47_on_enter_bg(hakios_k47_state_t *st, int32_t pid, const char *comm,
    bool is_third_party, uint32_t src_bit, uint64_t now_ms)
{
	uint64_t gid = 0ull;
	int32_t ridx = hakios_k47_find_tp_reg(st, pid);
	if (ridx >= 0) {
		gid = st->tp_reg[(uint32_t)ridx].gen_id;
		st->tp_reg[(uint32_t)ridx].last_seen_ms = now_ms;
	}
	return hakios_k47_bg_enter_internal(st, pid, gid, comm, is_third_party, src_bit, now_ms, NULL);
}

static inline void HAKIOS_R931_NOFP
hakios_k47_set_audio_hint(hakios_k47_state_t *st, int32_t pid, bool holds_audio)
{
	int32_t idx = hakios_k47_find_bg_slot(st, pid);
	if (idx >= 0) {
		st->bg_slots[(uint32_t)idx].audio_active_hint = holds_audio;
	}
}

/*
 * Immediate `< 1 ms` thaw predicate upon foreground focus, `sys_pid_resume`,
 * `gpu_denied` clear, or memorystatus promotion.
 * Returns true IFF the PID was frozen and caller MUST call `task_pidresume(t)`
 * OUTSIDE `bg_duty_lock`. Always clears the bg slot idempotently.
 */
static inline bool HAKIOS_R931_NOFP
hakios_k47_on_foreground_or_resume(hakios_k47_state_t *st, int32_t pid)
{
	int32_t idx = hakios_k47_find_bg_slot(st, pid);
	if (idx < 0) {
		return false;
	}
	hakios_k47_bg_slot_t *s = &st->bg_slots[(uint32_t)idx];
	bool need_resume = s->frozen;
	if (need_resume) {
		st->thaw_count++;
	}
	hakios_k47_bg_slot_clear(s);
	return need_resume;
}

/*
 * Process exit cleanup: clears BOTH the 64-slot registry entry AND any bg slot
 * so recycled PIDs never inherit stale state. Returns whether it had been frozen.
 */
static inline bool HAKIOS_R931_NOFP
hakios_k47_on_proc_exit(hakios_k47_state_t *st, int32_t pid)
{
	if (st == NULL || pid <= 0) {
		return false;
	}
	if (st->current_fg_pid == pid) {
		st->current_fg_pid = 0;
	}
	hakios_k47_tp_unregister(st, pid);
	return hakios_k47_on_foreground_or_resume(st, pid);
}

/*
 * Trigger 1 (Foreground Focus Switch):
 *   - If `new_fg_pid` is in bg/frozen state, clears its bg slot and writes
 *     `*out_thaw_pid = new_fg_pid` (when it was frozen) so caller thaws it
 *     synchronously OUTSIDE `bg_duty_lock` in `< 1 ms`.
 *   - If `prev_fg_pid > 0 && prev_fg_pid != new_fg_pid` and `prev_fg_pid` is in
 *     the 64-slot third-party registry (non-exempt), idempotently starts its
 *     3000ms background countdown (preserving `enter_ms` if already tracked).
 * Returns true iff `*out_thaw_pid > 0`.
 */
static inline bool HAKIOS_R931_NOFP
hakios_k47_note_fg_switch(hakios_k47_state_t *st, int32_t prev_fg_pid,
    int32_t new_fg_pid, uint64_t now_ms, int32_t *out_thaw_pid)
{
	if (out_thaw_pid != NULL) {
		*out_thaw_pid = 0;
	}
	if (st == NULL) {
		return false;
	}
	if (new_fg_pid >= 0) {
		st->current_fg_pid = new_fg_pid;
	}

	bool need_thaw = false;
	if (new_fg_pid > 0) {
		int32_t new_ridx = hakios_k47_find_tp_reg(st, new_fg_pid);
		if (new_ridx >= 0) {
			st->tp_reg[(uint32_t)new_ridx].last_seen_ms = now_ms;
		}
		if (hakios_k47_on_foreground_or_resume(st, new_fg_pid)) {
			need_thaw = true;
			if (out_thaw_pid != NULL) {
				*out_thaw_pid = new_fg_pid;
			}
		}
	}

	if (prev_fg_pid > 0 && prev_fg_pid != new_fg_pid) {
		int32_t prev_ridx = hakios_k47_find_tp_reg(st, prev_fg_pid);
		if (prev_ridx >= 0) {
			hakios_k47_tp_reg_t *r = &st->tp_reg[(uint32_t)prev_ridx];
			r->last_seen_ms = now_ms;
			if (r->is_third_party && !r->is_system_exempt) {
				bool was_new = false;
				(void)hakios_k47_bg_enter_internal(
				    st, prev_fg_pid, r->gen_id, r->comm,
				    true, HAKIOS_K47_SRC_FG_SWITCH, now_ms, &was_new);
				if (was_new) {
					st->fg_switch_entries++;
				}
			}
		}
	}
	return need_thaw;
}

/*
 * Trigger 2 (500ms Periodic `bg_duty_thread` Patrol):
 *   - For any non-exempt third-party PID in the 64-slot registry:
 *     * If `pid == current_fg_pid`: clears bg slot; returns `PATROL_NEED_THAW`
 *       iff it was frozen (caller thaws outside lock).
 *     * If `pid != current_fg_pid && is_gpu_denied`: idempotently registers in
 *       bg_slots without resetting an existing `enter_ms`.
 *     * If `pid != current_fg_pid && !is_gpu_denied`: if it was entered ONLY by
 *       `SRC_PATROL_GPU` and not yet frozen, clears the slot (no false freeze);
 *       never falsely thaws a frozen slot or drops an `FG_SWITCH` timer.
 */
static inline hakios_k47_patrol_result_t HAKIOS_R931_NOFP
hakios_k47_patrol_candidate(hakios_k47_state_t *st, int32_t pid,
    bool is_gpu_denied, int32_t current_fg_pid, uint64_t now_ms)
{
	if (st == NULL || pid <= 0) {
		return HAKIOS_K47_PATROL_NOOP;
	}
	int32_t ridx = hakios_k47_find_tp_reg(st, pid);
	if (ridx < 0) {
		return HAKIOS_K47_PATROL_NOOP;
	}
	hakios_k47_tp_reg_t *r = &st->tp_reg[(uint32_t)ridx];
	if (!r->is_third_party || r->is_system_exempt ||
	    hakios_k47_is_system_exempt_comm(r->comm)) {
		return HAKIOS_K47_PATROL_NOOP;
	}

	if (current_fg_pid > 0 && pid == current_fg_pid) {
		r->last_seen_ms = now_ms;
		if (hakios_k47_on_foreground_or_resume(st, pid)) {
			return HAKIOS_K47_PATROL_NEED_THAW;
		}
		return HAKIOS_K47_PATROL_NOOP;
	}

	if (is_gpu_denied) {
		r->last_seen_ms = now_ms;
		bool was_new = false;
		int32_t bidx = hakios_k47_bg_enter_internal(
		    st, pid, r->gen_id, r->comm, true,
		    HAKIOS_K47_SRC_PATROL_GPU, now_ms, &was_new);
		if (bidx < 0) {
			return HAKIOS_K47_PATROL_NOOP;
		}
		if (was_new) {
			st->patrol_entries++;
			return HAKIOS_K47_PATROL_ENTERED;
		}
		return HAKIOS_K47_PATROL_ALREADY_TRACKED;
	}

	/* !is_gpu_denied && pid != current_fg_pid */
	int32_t bidx = hakios_k47_find_bg_slot(st, pid);
	if (bidx >= 0) {
		hakios_k47_bg_slot_t *s = &st->bg_slots[(uint32_t)bidx];
		if (!s->frozen && s->source_mask == HAKIOS_K47_SRC_PATROL_GPU) {
			hakios_k47_bg_slot_clear(s);
		}
	}
	return HAKIOS_K47_PATROL_NOOP;
}

/* ========================================================================== *
 * Periodic tick evaluation, post-suspend race rollback & bulk thaw           *
 * ========================================================================== */

static inline hakios_k47_bg_action_t HAKIOS_R931_NOFP
hakios_k47_tick_eval_slot(const hakios_k47_bg_slot_t *slot, uint64_t now_ms,
    int32_t fg_pid, bool audio_active, bool enabled, uint32_t grace_ms)
{
	if (slot == NULL || !slot->in_use || slot->pid <= 0) {
		return HAKIOS_K47_ACT_NOOP;
	}
	if (!enabled) {
		return slot->frozen ? HAKIOS_K47_ACT_THAW : HAKIOS_K47_ACT_NOOP;
	}
	if (fg_pid > 0 && slot->pid == fg_pid) {
		return slot->frozen ? HAKIOS_K47_ACT_THAW : HAKIOS_K47_ACT_NOOP;
	}
	if (hakios_k47_is_system_exempt_comm(slot->comm)) {
		return slot->frozen ? HAKIOS_K47_ACT_THAW : HAKIOS_K47_ACT_NOOP;
	}
	if (audio_active && (slot->is_audio_app || slot->audio_active_hint)) {
		return slot->frozen ? HAKIOS_K47_ACT_THAW : HAKIOS_K47_ACT_EXEMPT_AUDIO;
	}
	uint32_t eff_grace = (grace_ms > 0u) ? grace_ms : HAKIOS_K47_GRACE_MS;
	uint64_t elapsed_ms = (now_ms >= slot->enter_ms) ? (now_ms - slot->enter_ms) : 0ull;
	if (elapsed_ms < (uint64_t)eff_grace) {
		return slot->frozen ? HAKIOS_K47_ACT_THAW : HAKIOS_K47_ACT_NOOP;
	}
	if (!slot->frozen) {
		return HAKIOS_K47_ACT_FREEZE;
	}
	return HAKIOS_K47_ACT_NOOP;
}

/*
 * `#2606` Unlocked `task_pidsuspend` Post-Commit / Race-Rollback Gate:
 * Call after re-acquiring `bg_duty_lock` once unlocked `task_pidsuspend(t)`
 * returned `KERN_SUCCESS`.
 *   - Returns `true` if the slot is still valid, unfrozen, enabled, not foreground,
 *     and not audio-exempt -> commits `slot->frozen = true` and `freeze_count++`.
 *   - Returns `false` if a race occurred while unlocked (e.g., foreground switch,
 *     `sys_pid_resume`, `proc_exit`, kill-switch off, or audio started) -> leaves
 *     slot unfrozen, increments `rollback_thaw_count++`, and caller MUST release
 *     `bg_duty_lock` and immediately invoke `task_pidresume(t)` to maintain strict
 *     `0/1` suspend/resume conservation!
 */
static inline bool HAKIOS_R931_NOFP
hakios_k47_verify_post_suspend_commit(hakios_k47_state_t *st, int32_t pid,
    uint64_t expected_gen_id, int32_t current_fg_pid, bool audio_active, bool enabled)
{
	if (st == NULL || pid <= 0) {
		return false;
	}
	int32_t idx = hakios_k47_find_bg_slot(st, pid);
	if (idx < 0) {
		st->rollback_thaw_count++;
		return false;
	}
	hakios_k47_bg_slot_t *s = &st->bg_slots[(uint32_t)idx];
	if (s->frozen ||
	    (expected_gen_id != 0ull && s->gen_id != expected_gen_id) ||
	    !enabled ||
	    (current_fg_pid > 0 && pid == current_fg_pid) ||
	    (st->current_fg_pid > 0 && pid == st->current_fg_pid) ||
	    hakios_k47_is_system_exempt_comm(s->comm) ||
	    (audio_active && (s->is_audio_app || s->audio_active_hint))) {
		st->rollback_thaw_count++;
		return false;
	}
	s->frozen = true;
	st->freeze_count++;
	return true;
}

static inline void HAKIOS_R931_NOFP
hakios_k47_commit_thaw(hakios_k47_state_t *st, hakios_k47_bg_slot_t *slot,
    bool clear_slot)
{
	if (slot == NULL) {
		return;
	}
	if (slot->frozen) {
		slot->frozen = false;
		if (st != NULL) {
			st->thaw_count++;
		}
	}
	if (clear_slot) {
		hakios_k47_bg_slot_clear(slot);
	}
}

static inline uint32_t HAKIOS_R931_NOFP
hakios_k47_thaw_all_collect(hakios_k47_state_t *st, int32_t *out_pids,
    uint32_t max_pids, bool clear_slots)
{
	if (st == NULL) {
		return 0u;
	}
	uint32_t count = 0u;
	for (uint32_t i = 0u; i < HAKIOS_K47_BG_MAX_SLOTS; i++) {
		hakios_k47_bg_slot_t *s = &st->bg_slots[i];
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
			st->thaw_count++;
		}
		if (clear_slots) {
			hakios_k47_bg_slot_clear(s);
		}
	}
	return count;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R931_BG_FREEZE_V2_H */
