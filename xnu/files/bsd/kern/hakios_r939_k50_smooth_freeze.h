#ifndef HAKIOS_R939_K50_SMOOTH_FREEZE_H
#define HAKIOS_R939_K50_SMOOTH_FREEZE_H

/*
 * R939-K50: Zero-Stutter Micro-Pulse SFI Freeze + Instant 0ms FG Thaw Policy
 *
 * Pure-C11, header-only, freestanding (0 libc deps), 0-FP/SIMD (-mgeneral-regs-only),
 * bounded-stack (<= 256 B), zero-allocation single-source-of-truth state machine
 * shared by:
 *   - bsd/dev/hakios.cpufreq.c (K50 micro-pulse 200ms/12ms + legacy bg_duty_slots retired)
 *   - bsd/kern/kern_memorystatus.c (unconditional 0ms FG promote thaw incl. 30/40 -> 90/100)
 *   - iokit/Kernel/hakios.gpu.cpp (O(1) atomic-fast-path GPU !denied dual-insurance thaw)
 *   - bsd/dev/hakios.fuxi_audio.c (10000ms audio tail window protecting track switches)
 *   - Host O2 + ASan/UBSan test suite (kernel/tests/test_r939_k50_smooth_freeze.c)
 *
 * Root fixes over r933 K49A:
 *   1. Removes kern_memorystatus.c `!= r864_boost_pid` self-short-circuit and widens
 *      Jetsam foreground promotion check to cover both `<30 -> [30,200)` and `<90 -> [90,200)`
 *      so returning apps ALWAYS trigger 0ms `fg_switch` thaw instead of waiting for tick!
 *   2. Replaces 1750ms/25ms deep-sleep freeze with high-frequency 200ms/12ms micro-pulse
 *      (~5.6% duty, BG CPU < 3%) + 4500ms grace window + 200ms patrol interval, cutting
 *      worst-case synchronous XPC stall by 8.75x (1750ms -> <= 200ms) while preserving
 *      thermal containment for background video/feed apps.
 *   3. Retires legacy `bg_duty_slots` lock-held `task_pidsuspend` path (#2606 safety) and
 *      explicitly exempts Input/Keyboard/WebKit/WebContent/ViewService/Exten/appex/Widget/Poster
 *      helper processes so IME (`iFlytekInput`) & WebContent are NEVER frozen.
 *   4. Extends audio tail window 5000ms -> 10000ms (protects QQMusic track switches) and
 *      adds lock-free O(1) GPU `!is_denied` dual-insurance thaw hook.
 *
 * Kill-Switches (0 B default boot-args delta):
 *   - hakios_r939_k50=0, hakios_r933_sfi=0, hakios_bg_freeze=0,
 *     hakios_k47_bgfreeze=0, or cpufreq_k46_bg_freeze=0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R939_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R939_NOFP
#endif

#define HAKIOS_K50_BOOT_ARG          "hakios_r939_k50"
#define HAKIOS_K50_DEFAULT_EN        1u
#define HAKIOS_K50_TP_REG_MAX        64u
#define HAKIOS_K50_BG_MAX_SLOTS      16u
#define HAKIOS_K50_SPAWN_GUARD_MS    8000u
#define HAKIOS_K50_GRACE_MS          4500u
#define HAKIOS_K50_SFI_SUSPEND_MS    200u
#define HAKIOS_K50_SFI_BREATHE_MS    12u
#define HAKIOS_K50_PATROL_MS         200u
#define HAKIOS_K50_ACTIVE_WAIT_MS    100u
#define HAKIOS_K50_AUDIO_TAIL_MS     10000u
#define HAKIOS_K50_MOBILE_UID        501u
#define HAKIOS_K50_COMM_LEN          32u
#define HAKIOS_K50_MAX_SCAN_LEN      512u
#define HAKIOS_K50_FG_PRIO_MIN       30
#define HAKIOS_K50_FG_HIGH_PRIO      90
#define HAKIOS_K50_FG_PRIO_MAX_EXCL  200

typedef enum hakios_k50_action {
	HAKIOS_K50_ACT_NOOP = 0,
	HAKIOS_K50_ACT_FREEZE_INITIAL = 1,
	HAKIOS_K50_ACT_SFI_PULSE_RESUME = 2,
	HAKIOS_K50_ACT_SFI_PULSE_SUSPEND = 3,
	HAKIOS_K50_ACT_THAW_EXIT = 4,
	HAKIOS_K50_ACT_EXEMPT_AUDIO = 5,
} hakios_k50_action_t;

typedef enum hakios_k50_patrol_result {
	HAKIOS_K50_PATROL_NOOP = 0,
	HAKIOS_K50_PATROL_ENTERED = 1,
	HAKIOS_K50_PATROL_ALREADY_TRACKED = 2,
	HAKIOS_K50_PATROL_NEED_THAW = 3,
	HAKIOS_K50_PATROL_CLEARED_BREATHE = 4,
	HAKIOS_K50_PATROL_SPAWN_GUARDED = 5,
	HAKIOS_K50_PATROL_EXEMPT_AUDIO = 6,
} hakios_k50_patrol_result_t;

typedef struct hakios_k50_tp_reg {
	bool     in_use;
	int32_t  pid;
	uint64_t gen_id;
	uint64_t spawn_ms;
	uint64_t last_seen_ms;
	bool     is_third_party;
	bool     is_system_exempt;
	bool     is_audio_app;
	char     comm[HAKIOS_K50_COMM_LEN];
} hakios_k50_tp_reg_t;

typedef struct hakios_k50_bg_slot {
	bool     in_use;
	int32_t  pid;
	uint64_t gen_id;
	uint64_t enter_ms;
	uint64_t phase_start_ms;
	bool     sfi_active;
	bool     hw_suspended;
	bool     is_audio_app;
	bool     audio_active_hint;
	uint32_t source_mask;
	char     comm[HAKIOS_K50_COMM_LEN];
} hakios_k50_bg_slot_t;

typedef struct hakios_k50_state {
	hakios_k50_tp_reg_t  tp_reg[HAKIOS_K50_TP_REG_MAX];
	hakios_k50_bg_slot_t bg_slots[HAKIOS_K50_BG_MAX_SLOTS];
	int32_t  current_fg_pid;
	uint32_t grace_ms;
	uint32_t spawn_guard_ms;
	uint32_t sfi_suspend_ms;
	uint32_t sfi_breathe_ms;
	uint32_t audio_tail_ms;
	uint64_t freeze_count;
	uint64_t thaw_count;
	uint64_t sfi_pulse_resume_count;
	uint64_t sfi_pulse_suspend_count;
	uint64_t rollback_thaw_count;
	uint64_t audio_exempt_count;
	uint64_t spawn_guard_skips;
	uint64_t fg_promote_thaws;
	uint64_t patrol_entries;
	uint64_t reg_evictions;
} hakios_k50_state_t;

/* ========================================================================== *
 * Freestanding bounded pure-integer string helpers                           *
 * ========================================================================== */

static inline bool HAKIOS_R939_NOFP
hakios_k50_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_K50_MAX_SCAN_LEN; i++) {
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

static inline bool HAKIOS_R939_NOFP
hakios_k50_starts_with(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_K50_MAX_SCAN_LEN; i++) {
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

static inline bool HAKIOS_R939_NOFP
hakios_k50_contains(const char *haystack, const char *needle)
{
	if (haystack == NULL || needle == NULL || needle[0] == '\0') {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_K50_MAX_SCAN_LEN && haystack[i] != '\0'; i++) {
		uint32_t j = 0u;
		while (j < HAKIOS_K50_MAX_SCAN_LEN &&
		       needle[j] != '\0' &&
		       (i + j) < HAKIOS_K50_MAX_SCAN_LEN &&
		       haystack[i + j] == needle[j]) {
			j++;
		}
		if (needle[j] == '\0') {
			return true;
		}
	}
	return false;
}

static inline void HAKIOS_R939_NOFP
hakios_k50_copy_comm(char dst[HAKIOS_K50_COMM_LEN], const char *src)
{
	uint32_t i = 0u;
	if (src != NULL) {
		for (; i + 1u < HAKIOS_K50_COMM_LEN && src[i] != '\0'; i++) {
			dst[i] = src[i];
		}
	}
	for (; i < HAKIOS_K50_COMM_LEN; i++) {
		dst[i] = '\0';
	}
}

/* ========================================================================== *
 * Kill-switch, Audio tail, Jetsam priority & Process Exemption helpers       *
 * ========================================================================== */

static inline bool HAKIOS_R939_NOFP
hakios_k50_all_killswitches_on(uint32_t k50_en, uint32_t sfi_en,
    uint32_t k46_en, uint32_t k47_en, uint32_t bg_en, int sysctl_en)
{
	return (k50_en != 0u) && (sfi_en != 0u) && (k46_en != 0u) &&
	       (k47_en != 0u) && (bg_en != 0u) && (sysctl_en != 0);
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_audio_is_active_window(bool hw_playing, uint64_t now_ms,
    uint64_t last_stop_ms, uint32_t tail_ms)
{
	if (hw_playing) {
		return true;
	}
	if (last_stop_ms == 0ull || now_ms < last_stop_ms) {
		return false;
	}
	uint32_t eff_tail = (tail_ms > 0u) ? tail_ms : HAKIOS_K50_AUDIO_TAIL_MS;
	return ((now_ms - last_stop_ms) < (uint64_t)eff_tail);
}

/*
 * Upgraded SM8550 20F66 Jetsam foreground promotion predicate:
 *   Covers BOTH:
 *     (a) background/suspended (< 30) -> visible/foreground ([30, 200))
 *     (b) warm/utility (30..89, e.g. 30/40) -> active foreground ([90, 200), e.g. 90/100)
 *   Never fires on initial spawn drop (210 -> 30/100) or demotion.
 */
static inline bool HAKIOS_R939_NOFP
hakios_k50_is_jetsam_fg_promote(int32_t prev_prio, int32_t new_prio)
{
	if (new_prio < HAKIOS_K50_FG_PRIO_MIN || new_prio >= HAKIOS_K50_FG_PRIO_MAX_EXCL) {
		return false;
	}
	if (prev_prio < HAKIOS_K50_FG_PRIO_MIN) {
		return true;
	}
	if (prev_prio < HAKIOS_K50_FG_HIGH_PRIO && new_prio >= HAKIOS_K50_FG_HIGH_PRIO) {
		return true;
	}
	return false;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_is_jetsam_fg_demote(int32_t prev_prio, int32_t new_prio)
{
	return (prev_prio >= HAKIOS_K50_FG_PRIO_MIN &&
	        prev_prio < HAKIOS_K50_FG_PRIO_MAX_EXCL &&
	        new_prio < HAKIOS_K50_FG_PRIO_MIN);
}

/*
 * R953 VPN/NetworkExtension exemption: never freeze VPN tunnel providers, VPN
 * host apps (shared AppGroup/IPC with tunnel), or core networking/NE daemons.
 * p_comm is truncated to MAXCOMLEN (16) chars, so exact names plus substring
 * fallbacks for PacketTunnel/.tunnel/Tunnel cover bundled extensions.
 */
static inline bool HAKIOS_R939_NOFP
hakios_k50_is_vpn_or_net_comm(const char *comm)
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
		if (hakios_k50_streq(comm, k_vpn_exact[i])) {
			return true;
		}
	}
	if (hakios_k50_contains(comm, "PacketTunnel") ||
	    hakios_k50_contains(comm, ".tunnel") ||
	    hakios_k50_contains(comm, "Tunnel")) {
		return true;
	}
	return false;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_is_system_exempt_comm(const char *comm)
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
		if (hakios_k50_streq(comm, k_exempt_exact[i])) {
			return true;
		}
	}
	if (hakios_k50_is_vpn_or_net_comm(comm)) {
		return true;
	}
	if (hakios_k50_starts_with(comm, "com.apple.")) {
		return true;
	}
	/* Exempt IME/keyboards, WebKit/WebContent, XPC ViewServices, app extensions, widgets & posters */
	if (hakios_k50_contains(comm, ".appex") ||
	    hakios_k50_contains(comm, "Input") ||
	    hakios_k50_contains(comm, "Keyboard") ||
	    hakios_k50_contains(comm, "WebKit") ||
	    hakios_k50_contains(comm, "WebContent") ||
	    hakios_k50_contains(comm, "ViewService") ||
	    hakios_k50_contains(comm, "Extension") ||
	    hakios_k50_contains(comm, "Exten") ||
	    hakios_k50_contains(comm, "exten") ||
	    hakios_k50_contains(comm, "Widget") ||
	    hakios_k50_contains(comm, "Poster")) {
		return true;
	}
	return false;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_is_audio_app_comm(const char *comm)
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
		if (hakios_k50_streq(comm, k_audio_apps[i])) {
			return true;
		}
	}
	return false;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_is_eligible_third_party(uint32_t uid, const char *comm,
    const char *exec_path, bool is_app_bundle_flag)
{
	if (uid != HAKIOS_K50_MOBILE_UID) {
		return false;
	}
	if (hakios_k50_is_system_exempt_comm(comm)) {
		return false;
	}
	if (exec_path != NULL && exec_path[0] != '\0') {
		if (hakios_k50_contains(exec_path, ".appex/") ||
		    hakios_k50_contains(exec_path, ".appex")) {
			return false;
		}
		if (hakios_k50_starts_with(exec_path, "/System/") ||
		    hakios_k50_starts_with(exec_path, "/usr/") ||
		    hakios_k50_starts_with(exec_path, "/Applications/") ||
		    hakios_k50_starts_with(exec_path, "/sbin/") ||
		    hakios_k50_starts_with(exec_path, "/bin/")) {
			return false;
		}
		if (hakios_k50_contains(exec_path, "/Bundle/Application/")) {
			return true;
		}
	}
	return is_app_bundle_flag;
}

/* ========================================================================== *
 * State initialization, slot lookup and active-slot count                    *
 * ========================================================================== */

static inline void HAKIOS_R939_NOFP
hakios_k50_tp_reg_clear(hakios_k50_tp_reg_t *r)
{
	if (r == NULL) {
		return;
	}
	r->in_use = false;
	r->pid = 0;
	r->gen_id = 0ull;
	r->spawn_ms = 0ull;
	r->last_seen_ms = 0ull;
	r->is_third_party = false;
	r->is_system_exempt = false;
	r->is_audio_app = false;
	for (uint32_t i = 0u; i < HAKIOS_K50_COMM_LEN; i++) {
		r->comm[i] = '\0';
	}
}

static inline void HAKIOS_R939_NOFP
hakios_k50_bg_slot_clear(hakios_k50_bg_slot_t *s)
{
	if (s == NULL) {
		return;
	}
	s->in_use = false;
	s->pid = 0;
	s->gen_id = 0ull;
	s->enter_ms = 0ull;
	s->phase_start_ms = 0ull;
	s->sfi_active = false;
	s->hw_suspended = false;
	s->is_audio_app = false;
	s->audio_active_hint = false;
	s->source_mask = 0u;
	for (uint32_t i = 0u; i < HAKIOS_K50_COMM_LEN; i++) {
		s->comm[i] = '\0';
	}
}

static inline void HAKIOS_R939_NOFP
hakios_k50_state_init(hakios_k50_state_t *st, uint32_t grace_ms,
    uint32_t spawn_guard_ms, uint32_t sfi_suspend_ms, uint32_t sfi_breathe_ms,
    uint32_t audio_tail_ms)
{
	if (st == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_K50_TP_REG_MAX; i++) {
		hakios_k50_tp_reg_clear(&st->tp_reg[i]);
	}
	for (uint32_t i = 0u; i < HAKIOS_K50_BG_MAX_SLOTS; i++) {
		hakios_k50_bg_slot_clear(&st->bg_slots[i]);
	}
	st->current_fg_pid = 0;
	st->grace_ms = (grace_ms > 0u) ? grace_ms : HAKIOS_K50_GRACE_MS;
	st->spawn_guard_ms = (spawn_guard_ms > 0u) ? spawn_guard_ms : HAKIOS_K50_SPAWN_GUARD_MS;
	st->sfi_suspend_ms = (sfi_suspend_ms > 0u) ? sfi_suspend_ms : HAKIOS_K50_SFI_SUSPEND_MS;
	st->sfi_breathe_ms = (sfi_breathe_ms > 0u) ? sfi_breathe_ms : HAKIOS_K50_SFI_BREATHE_MS;
	st->audio_tail_ms = (audio_tail_ms > 0u) ? audio_tail_ms : HAKIOS_K50_AUDIO_TAIL_MS;
	st->freeze_count = 0ull;
	st->thaw_count = 0ull;
	st->sfi_pulse_resume_count = 0ull;
	st->sfi_pulse_suspend_count = 0ull;
	st->rollback_thaw_count = 0ull;
	st->audio_exempt_count = 0ull;
	st->spawn_guard_skips = 0ull;
	st->fg_promote_thaws = 0ull;
	st->patrol_entries = 0ull;
	st->reg_evictions = 0ull;
}

static inline int32_t HAKIOS_R939_NOFP
hakios_k50_find_tp_reg(const hakios_k50_state_t *st, int32_t pid)
{
	if (st == NULL || pid <= 0) {
		return -1;
	}
	for (uint32_t i = 0u; i < HAKIOS_K50_TP_REG_MAX; i++) {
		if (st->tp_reg[i].in_use && st->tp_reg[i].pid == pid) {
			return (int32_t)i;
		}
	}
	return -1;
}

static inline int32_t HAKIOS_R939_NOFP
hakios_k50_find_bg_slot(const hakios_k50_state_t *st, int32_t pid)
{
	if (st == NULL || pid <= 0) {
		return -1;
	}
	for (uint32_t i = 0u; i < HAKIOS_K50_BG_MAX_SLOTS; i++) {
		if (st->bg_slots[i].in_use && st->bg_slots[i].pid == pid) {
			return (int32_t)i;
		}
	}
	return -1;
}

static inline int32_t HAKIOS_R939_NOFP
hakios_k50_count_active_bg_slots(const hakios_k50_state_t *st)
{
	if (st == NULL) {
		return 0;
	}
	int32_t cnt = 0;
	for (uint32_t i = 0u; i < HAKIOS_K50_BG_MAX_SLOTS; i++) {
		if (st->bg_slots[i].in_use) {
			cnt++;
		}
	}
	return cnt;
}

/* ========================================================================== *
 * 64-slot Third-Party Registry (records spawn_ms for 8000ms cold protection) *
 * ========================================================================== */

static inline int32_t HAKIOS_R939_NOFP
hakios_k50_tp_register(hakios_k50_state_t *st, int32_t pid, uint64_t gen_id,
    const char *comm, bool is_third_party, bool is_system_exempt, uint64_t now_ms)
{
	if (st == NULL || pid <= 0) {
		return -1;
	}
	bool eff_exempt = is_system_exempt || hakios_k50_is_system_exempt_comm(comm);
	bool eff_tp = is_third_party && !eff_exempt;

	int32_t existing = hakios_k50_find_tp_reg(st, pid);
	if (existing >= 0) {
		hakios_k50_tp_reg_t *r = &st->tp_reg[(uint32_t)existing];
		bool reused_pid = (gen_id != 0ull && r->gen_id != 0ull && r->gen_id != gen_id);
		if (reused_pid) {
			int32_t bg_idx = hakios_k50_find_bg_slot(st, pid);
			if (bg_idx >= 0 && !st->bg_slots[(uint32_t)bg_idx].hw_suspended) {
				hakios_k50_bg_slot_clear(&st->bg_slots[(uint32_t)bg_idx]);
			}
			r->spawn_ms = now_ms;
		}
		if (gen_id != 0ull) {
			r->gen_id = gen_id;
		}
		r->last_seen_ms = now_ms;
		r->is_third_party = eff_tp;
		r->is_system_exempt = eff_exempt;
		r->is_audio_app = eff_tp && hakios_k50_is_audio_app_comm(comm);
		hakios_k50_copy_comm(r->comm, comm);
		return existing;
	}

	int32_t target = -1;
	for (uint32_t i = 0u; i < HAKIOS_K50_TP_REG_MAX; i++) {
		if (!st->tp_reg[i].in_use) {
			target = (int32_t)i;
			break;
		}
	}

	if (target < 0) {
		int32_t pass1_idx = -1;
		uint64_t pass1_ts = (~(uint64_t)0ull);
		int32_t pass2_idx = -1;
		uint64_t pass2_ts = (~(uint64_t)0ull);
		for (uint32_t i = 0u; i < HAKIOS_K50_TP_REG_MAX; i++) {
			const hakios_k50_tp_reg_t *cand = &st->tp_reg[i];
			int32_t bg_idx = hakios_k50_find_bg_slot(st, cand->pid);
			if (bg_idx >= 0 && (st->bg_slots[(uint32_t)bg_idx].hw_suspended ||
			    st->bg_slots[(uint32_t)bg_idx].sfi_active)) {
				continue; /* NEVER evict any SFI-active / suspended slot */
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

	hakios_k50_tp_reg_t *slot = &st->tp_reg[(uint32_t)target];
	slot->in_use = true;
	slot->pid = pid;
	slot->gen_id = gen_id;
	slot->spawn_ms = now_ms;
	slot->last_seen_ms = now_ms;
	slot->is_third_party = eff_tp;
	slot->is_system_exempt = eff_exempt;
	slot->is_audio_app = eff_tp && hakios_k50_is_audio_app_comm(comm);
	hakios_k50_copy_comm(slot->comm, comm);
	return target;
}

static inline void HAKIOS_R939_NOFP
hakios_k50_tp_unregister(hakios_k50_state_t *st, int32_t pid)
{
	int32_t idx = hakios_k50_find_tp_reg(st, pid);
	if (idx >= 0) {
		hakios_k50_tp_reg_clear(&st->tp_reg[(uint32_t)idx]);
	}
}

/* ========================================================================== *
 * Four-way true-background entry gate & unconditional thaw helpers           *
 * ========================================================================== */

static inline bool HAKIOS_R939_NOFP
hakios_k50_spawn_guard_passed(uint64_t spawn_ms, uint64_t now_ms, uint32_t guard_ms)
{
	if (spawn_ms == 0ull || now_ms < spawn_ms) {
		return false;
	}
	uint32_t eff_guard = (guard_ms > 0u) ? guard_ms : HAKIOS_K50_SPAWN_GUARD_MS;
	return ((now_ms - spawn_ms) >= (uint64_t)eff_guard);
}

static inline int32_t HAKIOS_R939_NOFP
hakios_k50_bg_enter_checked(hakios_k50_state_t *st, int32_t pid,
    bool is_darwin_bg, bool is_gpu_denied, bool audio_active,
    uint32_t src_bit, uint64_t now_ms, bool *out_was_new)
{
	if (out_was_new != NULL) {
		*out_was_new = false;
	}
	if (st == NULL || pid <= 0 || !is_darwin_bg || !is_gpu_denied) {
		return -1;
	}
	int32_t ridx = hakios_k50_find_tp_reg(st, pid);
	if (ridx < 0) {
		return -1;
	}
	hakios_k50_tp_reg_t *r = &st->tp_reg[(uint32_t)ridx];
	if (!r->is_third_party || r->is_system_exempt ||
	    hakios_k50_is_system_exempt_comm(r->comm)) {
		return -1;
	}
	if (!hakios_k50_spawn_guard_passed(r->spawn_ms, now_ms, st->spawn_guard_ms)) {
		st->spawn_guard_skips++;
		return -1;
	}
	if (audio_active && r->is_audio_app) {
		st->audio_exempt_count++;
		return -1;
	}

	int32_t free_idx = -1;
	for (uint32_t i = 0u; i < HAKIOS_K50_BG_MAX_SLOTS; i++) {
		if (st->bg_slots[i].in_use) {
			if (st->bg_slots[i].pid == pid) {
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
	hakios_k50_bg_slot_t *s = &st->bg_slots[(uint32_t)free_idx];
	s->in_use = true;
	s->pid = pid;
	s->gen_id = r->gen_id;
	s->enter_ms = now_ms;
	s->phase_start_ms = now_ms;
	s->sfi_active = false;
	s->hw_suspended = false;
	s->is_audio_app = r->is_audio_app;
	s->audio_active_hint = false;
	s->source_mask = src_bit;
	hakios_k50_copy_comm(s->comm, r->comm);
	r->last_seen_ms = now_ms;
	if (out_was_new != NULL) {
		*out_was_new = true;
	}
	return free_idx;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_on_foreground_or_resume(hakios_k50_state_t *st, int32_t pid, bool *out_was_sfi)
{
	if (out_was_sfi != NULL) {
		*out_was_sfi = false;
	}
	int32_t idx = hakios_k50_find_bg_slot(st, pid);
	if (idx < 0) {
		return false;
	}
	hakios_k50_bg_slot_t *s = &st->bg_slots[(uint32_t)idx];
	bool need_resume = s->hw_suspended;
	bool was_sfi = s->sfi_active;
	if (was_sfi || need_resume) {
		st->thaw_count++;
	}
	if (out_was_sfi != NULL) {
		*out_was_sfi = was_sfi || need_resume;
	}
	hakios_k50_bg_slot_clear(s);
	return need_resume;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_note_fg_promote(hakios_k50_state_t *st, int32_t new_fg_pid,
    uint64_t now_ms, int32_t *out_thaw_pid, bool *out_was_sfi)
{
	if (out_thaw_pid != NULL) {
		*out_thaw_pid = 0;
	}
	if (out_was_sfi != NULL) {
		*out_was_sfi = false;
	}
	if (st == NULL || new_fg_pid <= 0) {
		return false;
	}
	st->current_fg_pid = new_fg_pid;
	int32_t ridx = hakios_k50_find_tp_reg(st, new_fg_pid);
	if (ridx >= 0) {
		st->tp_reg[(uint32_t)ridx].last_seen_ms = now_ms;
	}
	bool was_sfi = false;
	bool need_resume = hakios_k50_on_foreground_or_resume(st, new_fg_pid, &was_sfi);
	if (out_was_sfi != NULL) {
		*out_was_sfi = was_sfi;
	}
	if (need_resume) {
		st->fg_promote_thaws++;
		if (out_thaw_pid != NULL) {
			*out_thaw_pid = new_fg_pid;
		}
		return true;
	}
	return false;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_on_proc_exit(hakios_k50_state_t *st, int32_t pid)
{
	if (st == NULL || pid <= 0) {
		return false;
	}
	if (st->current_fg_pid == pid) {
		st->current_fg_pid = 0;
	}
	hakios_k50_tp_unregister(st, pid);
	return hakios_k50_on_foreground_or_resume(st, pid, NULL);
}

static inline hakios_k50_patrol_result_t HAKIOS_R939_NOFP
hakios_k50_patrol_candidate(hakios_k50_state_t *st, int32_t pid,
    bool is_darwin_bg, bool is_gpu_denied, int32_t current_fg_pid,
    bool audio_active, uint64_t now_ms)
{
	if (st == NULL || pid <= 0) {
		return HAKIOS_K50_PATROL_NOOP;
	}
	int32_t ridx = hakios_k50_find_tp_reg(st, pid);
	if (ridx < 0) {
		return HAKIOS_K50_PATROL_NOOP;
	}
	hakios_k50_tp_reg_t *r = &st->tp_reg[(uint32_t)ridx];
	if (!r->is_third_party || r->is_system_exempt ||
	    hakios_k50_is_system_exempt_comm(r->comm)) {
		return HAKIOS_K50_PATROL_NOOP;
	}

	/* UNCONDITIONAL THAW / CLEAR whenever foreground OR !DARWIN_BG OR !GPU_DENIED */
	if ((current_fg_pid > 0 && pid == current_fg_pid) || !is_darwin_bg || !is_gpu_denied) {
		r->last_seen_ms = now_ms;
		bool was_sfi = false;
		if (hakios_k50_on_foreground_or_resume(st, pid, &was_sfi)) {
			return HAKIOS_K50_PATROL_NEED_THAW;
		}
		if (was_sfi) {
			return HAKIOS_K50_PATROL_CLEARED_BREATHE;
		}
		return HAKIOS_K50_PATROL_NOOP;
	}

	/* Confirmed true background (DARWIN_BG + GPU_DENIED) and no longer live FG: clear stale current_fg_pid */
	if (st->current_fg_pid == pid) {
		st->current_fg_pid = 0;
	}

	if (!hakios_k50_spawn_guard_passed(r->spawn_ms, now_ms, st->spawn_guard_ms)) {
		st->spawn_guard_skips++;
		return HAKIOS_K50_PATROL_SPAWN_GUARDED;
	}
	if (audio_active && r->is_audio_app) {
		st->audio_exempt_count++;
		return HAKIOS_K50_PATROL_EXEMPT_AUDIO;
	}

	bool was_new = false;
	int32_t bidx = hakios_k50_bg_enter_checked(st, pid, true, true, false, 2u, now_ms, &was_new);
	if (bidx < 0) {
		return HAKIOS_K50_PATROL_NOOP;
	}
	if (was_new) {
		st->patrol_entries++;
		return HAKIOS_K50_PATROL_ENTERED;
	}
	return HAKIOS_K50_PATROL_ALREADY_TRACKED;
}

/* ========================================================================== *
 * Micro-Pulse SFI Tick Evaluator (4500ms grace, 200ms suspend / 12ms breathe)*
 * ========================================================================== */

static inline hakios_k50_action_t HAKIOS_R939_NOFP
hakios_k50_tick_eval_slot(const hakios_k50_bg_slot_t *slot, uint64_t now_ms,
    int32_t fg_pid, bool audio_active, bool enabled, uint32_t grace_ms,
    uint32_t sfi_suspend_ms, uint32_t sfi_breathe_ms)
{
	if (slot == NULL || !slot->in_use || slot->pid <= 0) {
		return HAKIOS_K50_ACT_NOOP;
	}
	if (!enabled || (fg_pid > 0 && slot->pid == fg_pid) ||
	    hakios_k50_is_system_exempt_comm(slot->comm)) {
		return (slot->hw_suspended || slot->sfi_active) ? HAKIOS_K50_ACT_THAW_EXIT : HAKIOS_K50_ACT_NOOP;
	}
	if (audio_active && (slot->is_audio_app || slot->audio_active_hint)) {
		return (slot->hw_suspended || slot->sfi_active) ? HAKIOS_K50_ACT_THAW_EXIT : HAKIOS_K50_ACT_EXEMPT_AUDIO;
	}

	if (!slot->sfi_active) {
		uint32_t eff_grace = (grace_ms > 0u) ? grace_ms : HAKIOS_K50_GRACE_MS;
		uint64_t elapsed = (now_ms >= slot->enter_ms) ? (now_ms - slot->enter_ms) : 0ull;
		if (elapsed >= (uint64_t)eff_grace) {
			return HAKIOS_K50_ACT_FREEZE_INITIAL;
		}
		return HAKIOS_K50_ACT_NOOP;
	}

	uint64_t phase_elapsed = (now_ms >= slot->phase_start_ms) ? (now_ms - slot->phase_start_ms) : 0ull;
	if (slot->hw_suspended) {
		uint32_t eff_susp = (sfi_suspend_ms > 0u) ? sfi_suspend_ms : HAKIOS_K50_SFI_SUSPEND_MS;
		if (phase_elapsed >= (uint64_t)eff_susp) {
			return HAKIOS_K50_ACT_SFI_PULSE_RESUME;
		}
		return HAKIOS_K50_ACT_NOOP;
	}

	/* Currently in 12ms breathe pulse (sfi_active && !hw_suspended) */
	uint32_t eff_breathe = (sfi_breathe_ms > 0u) ? sfi_breathe_ms : HAKIOS_K50_SFI_BREATHE_MS;
	if (phase_elapsed >= (uint64_t)eff_breathe) {
		return HAKIOS_K50_ACT_SFI_PULSE_SUSPEND;
	}
	return HAKIOS_K50_ACT_NOOP;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_commit_pulse_resume(hakios_k50_state_t *st, hakios_k50_bg_slot_t *slot,
    uint64_t now_ms)
{
	if (slot == NULL || !slot->in_use || !slot->hw_suspended) {
		return false;
	}
	slot->hw_suspended = false;
	slot->phase_start_ms = now_ms;
	if (st != NULL) {
		st->sfi_pulse_resume_count++;
	}
	return true;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_commit_thaw_exit(hakios_k50_state_t *st, hakios_k50_bg_slot_t *slot,
    bool clear_slot)
{
	if (slot == NULL) {
		return false;
	}
	bool need_resume = slot->hw_suspended;
	bool was_sfi = slot->sfi_active;
	slot->hw_suspended = false;
	slot->sfi_active = false;
	if ((need_resume || was_sfi) && st != NULL) {
		st->thaw_count++;
	}
	if (clear_slot) {
		hakios_k50_bg_slot_clear(slot);
	}
	return need_resume;
}

static inline bool HAKIOS_R939_NOFP
hakios_k50_verify_post_suspend_commit(hakios_k50_state_t *st, int32_t pid,
    uint64_t expected_gen_id, bool is_initial, int32_t current_fg_pid,
    bool audio_active, bool enabled, uint64_t now_ms)
{
	if (st == NULL || pid <= 0) {
		return false;
	}
	int32_t idx = hakios_k50_find_bg_slot(st, pid);
	if (idx < 0) {
		st->rollback_thaw_count++;
		return false;
	}
	hakios_k50_bg_slot_t *s = &st->bg_slots[(uint32_t)idx];
	if (s->hw_suspended ||
	    (expected_gen_id != 0ull && s->gen_id != expected_gen_id) ||
	    !enabled ||
	    (current_fg_pid > 0 && pid == current_fg_pid) ||
	    (st->current_fg_pid > 0 && pid == st->current_fg_pid) ||
	    hakios_k50_is_system_exempt_comm(s->comm) ||
	    (audio_active && (s->is_audio_app || s->audio_active_hint))) {
		st->rollback_thaw_count++;
		return false;
	}
	s->hw_suspended = true;
	s->phase_start_ms = now_ms;
	if (is_initial) {
		s->sfi_active = true;
		st->freeze_count++;
	} else {
		s->sfi_active = true;
		st->sfi_pulse_suspend_count++;
	}
	return true;
}

static inline uint32_t HAKIOS_R939_NOFP
hakios_k50_thaw_all_collect(hakios_k50_state_t *st, int32_t *out_pids,
    uint32_t max_pids, bool clear_slots)
{
	if (st == NULL) {
		return 0u;
	}
	uint32_t count = 0u;
	for (uint32_t i = 0u; i < HAKIOS_K50_BG_MAX_SLOTS; i++) {
		hakios_k50_bg_slot_t *s = &st->bg_slots[i];
		if (!s->in_use) {
			continue;
		}
		if (s->hw_suspended) {
			if (out_pids != NULL) {
				if (count >= max_pids) {
					break;
				}
				out_pids[count] = s->pid;
			}
			count++;
			s->hw_suspended = false;
			s->sfi_active = false;
			st->thaw_count++;
		} else if (s->sfi_active) {
			s->sfi_active = false;
			st->thaw_count++;
		}
		if (clear_slots) {
			hakios_k50_bg_slot_clear(s);
		}
	}
	return count;
}

/*
 * Computes optimal bg_duty_thread wait duration in ms:
 *   - Returns 0 when idle (no active bg_slots and no registered tp_reg -> infinite sleep, 0 CPU).
 *   - Returns HAKIOS_K50_SFI_BREATHE_MS (12ms) whenever any slot is in its 12ms breathe pulse!
 *   - Returns HAKIOS_K50_ACTIVE_WAIT_MS (100ms) when bg_slots are active (grace or 200ms suspend phase)
 *     so 200ms micro-pulse cadence stays crisp without overshooting.
 *   - Returns HAKIOS_K50_PATROL_MS (200ms) when only 64-slot tp_reg patrol is active.
 */
static inline uint32_t HAKIOS_R939_NOFP
hakios_k50_next_wait_ms(const hakios_k50_state_t *st, bool enabled, bool has_tp_reg)
{
	if (st == NULL || !enabled) {
		return 0u;
	}
	bool any_bg = false;
	bool any_breathing = false;
	for (uint32_t i = 0u; i < HAKIOS_K50_BG_MAX_SLOTS; i++) {
		const hakios_k50_bg_slot_t *s = &st->bg_slots[i];
		if (!s->in_use) {
			continue;
		}
		any_bg = true;
		if (s->sfi_active && !s->hw_suspended) {
			any_breathing = true;
		}
	}
	if (any_breathing) {
		return (st->sfi_breathe_ms > 0u) ? st->sfi_breathe_ms : HAKIOS_K50_SFI_BREATHE_MS;
	}
	if (any_bg) {
		return HAKIOS_K50_ACTIVE_WAIT_MS;
	}
	if (has_tp_reg) {
		return HAKIOS_K50_PATROL_MS;
	}
	return 0u;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R939_K50_SMOOTH_FREEZE_H */
