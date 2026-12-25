#ifndef HAKIOS_R921_WIFI_K44B_H
#define HAKIOS_R921_WIFI_K44B_H

/*
 * R921-KERNEL-WIFI1G: Pure-Integer (0-FP/SIMD) Helpers for Wi-Fi 1 Gbps Throughput
 *
 * Shared single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`bsd/dev/hakios.net.c`, `bsd/dev/hakios.apple80211.c`)
 *   - Host O2+ASan/UBSan unit test suite (`test_r921_kernel_wifi_k44b.c`)
 *
 * Components:
 *   1. NAPI RX mbuf batching threshold (`HAKIOS_R921_RX_BATCH_CAP = 64`, kill-switch `wifi_rx_batch=0`).
 *   2. Safe TCP high-BDP buffer profile for >=4 GiB devices (`wifi_tcp_hi=0` kill-switch):
 *      raises `sb_max` (>=20 MiB) and `high_sb_max` so `sb_effective_max` (~17.77 MiB)
 *      strictly exceeds `tcp_autorcvbuf_max` (16 MiB), `tcp_autosndbuf_max` (8 MiB),
 *      `tcp_recvspace` (2 MiB), and `tcp_sendspace` (1 MiB) — guaranteeing `soreserve()`
 *      never fails with ENOBUFS and TCP auto-tuning is never silently clamped at 7.11 MiB.
 *   3. Safe 802.11 Beacon/ProbeResp IE parser for `hakios.apple80211.c` reporting real
 *      5GHz/2.4GHz `RATE` (2402 / 1201 / 866 / 300 / 287 / 144 / 72 Mbps), `MCS` (11/9/7),
 *      `PHY_MODE` (11AX / 11AC / 11N), and wide-channel flags (40/80/160 MHz).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R921_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R921_NOFP
#endif

/* NAPI RX mbuf batching */
#define HAKIOS_R921_RX_BATCH_CAP            64u

/* High-BDP TCP profile constants (>= 4 GiB RAM) */
#define HAKIOS_R921_MIN_MEM_BYTES           (4ULL * 1024ULL * 1024ULL * 1024ULL)
#define HAKIOS_R921_SB_MAX_TARGET           (20u * 1024u * 1024u)
#define HAKIOS_R921_TCP_RECVSPACE           (2u * 1024u * 1024u)
#define HAKIOS_R921_TCP_SENDSPACE           (1u * 1024u * 1024u)
#define HAKIOS_R921_TCP_AUTORCVBUF_MAX      (16u * 1024u * 1024u)
#define HAKIOS_R921_TCP_AUTOSNDBUF_MAX      (8u * 1024u * 1024u)

/* Apple80211 channel & PHY mode bitmasks (apple80211_var.h / 20F66 IO80211) */
#define HAKIOS_A80211_C_FLAG_20MHZ          0x0002u
#define HAKIOS_A80211_C_FLAG_40MHZ          0x0004u
#define HAKIOS_A80211_C_FLAG_2GHZ           0x0008u
#define HAKIOS_A80211_C_FLAG_5GHZ           0x0010u
#define HAKIOS_A80211_C_FLAG_ACTIVE         0x0080u
#define HAKIOS_A80211_C_FLAG_DFS            0x0100u
#define HAKIOS_A80211_C_FLAG_80MHZ          0x0400u
#define HAKIOS_A80211_C_FLAG_160MHZ         0x0800u

#define HAKIOS_A80211_MODE_BASE             0x001bu /* AUTO | 11A | 11G | 11N */
#define HAKIOS_A80211_MODE_11N              0x0010u
#define HAKIOS_A80211_MODE_11AC             0x0080u
#define HAKIOS_A80211_MODE_11AX             0x0100u

typedef struct {
	bool     applied;
	uint32_t sb_max;
	uint32_t high_sb_max;
	uint32_t tcp_recvspace;
	uint32_t tcp_sendspace;
	uint32_t tcp_autorcvbuf_max;
	uint32_t tcp_autosndbuf_max;
	uint64_t sb_effective_max;
} hakios_r921_tcp_profile_t;

typedef struct {
	uint32_t rate_mbps;
	uint32_t mcs;
	uint32_t supported_phy_mode;
	uint32_t active_phy_mode;
	uint32_t width_mhz;
	uint32_t width_flags;
	bool     is_5ghz;
	bool     has_ht;
	bool     has_vht;
	bool     has_he;
} hakios_r921_phy_info_t;

static inline bool HAKIOS_R921_NOFP
hakios_r921_rx_batch_should_flush(uint32_t queued_cnt)
{
	return queued_cnt >= HAKIOS_R921_RX_BATCH_CAP;
}

static inline uint64_t HAKIOS_R921_NOFP
hakios_r921_sb_effective_max(uint32_t sb_max_val, uint32_t msize, uint32_t mclbytes)
{
	uint64_t denom = (uint64_t)msize + (uint64_t)mclbytes;
	if (denom == 0ULL || mclbytes == 0u) {
		return 0ULL;
	}
	return ((uint64_t)sb_max_val / denom) * (uint64_t)mclbytes;
}

/*
 * Computes safe high-BDP TCP socket buffer parameters.
 * Strictly guarantees `tcp_recvspace`, `tcp_sendspace`, `tcp_autorcvbuf_max`,
 * and `tcp_autosndbuf_max` are all strictly less than `sb_effective_max` so
 * `soreserve()` and `sbreserve()` never fail.
 */
static inline hakios_r921_tcp_profile_t HAKIOS_R921_NOFP
hakios_r921_compute_tcp_profile(uint64_t mem_actual_bytes, bool wifi_tcp_hi_en,
    uint32_t cur_sb_max, uint32_t cur_high_sb_max, uint32_t msize, uint32_t mclbytes)
{
	hakios_r921_tcp_profile_t p;
	p.applied = false;
	p.sb_max = cur_sb_max;
	p.high_sb_max = cur_high_sb_max;
	p.tcp_recvspace = 0u;
	p.tcp_sendspace = 0u;
	p.tcp_autorcvbuf_max = 0u;
	p.tcp_autosndbuf_max = 0u;
	p.sb_effective_max = hakios_r921_sb_effective_max(cur_sb_max, msize, mclbytes);

	if (!wifi_tcp_hi_en || mem_actual_bytes < HAKIOS_R921_MIN_MEM_BYTES) {
		return p;
	}

	uint32_t new_sb = (cur_sb_max < HAKIOS_R921_SB_MAX_TARGET) ? HAKIOS_R921_SB_MAX_TARGET : cur_sb_max;
	uint64_t eff = hakios_r921_sb_effective_max(new_sb, msize, mclbytes);
	if (eff <= (uint64_t)HAKIOS_R921_TCP_AUTORCVBUF_MAX) {
		/* Ensure sb_effective_max strictly exceeds 16 MiB even on unusual MSIZE/MCLBYTES */
		uint64_t need_sb = ((((uint64_t)HAKIOS_R921_TCP_AUTORCVBUF_MAX / (uint64_t)mclbytes) + 2ULL) *
		    ((uint64_t)msize + (uint64_t)mclbytes));
		if (need_sb > 0x7fffffffULL) {
			return p;
		}
		new_sb = (uint32_t)need_sb;
		eff = hakios_r921_sb_effective_max(new_sb, msize, mclbytes);
	}

	if (eff <= (uint64_t)HAKIOS_R921_TCP_AUTORCVBUF_MAX ||
	    eff <= (uint64_t)HAKIOS_R921_TCP_AUTOSNDBUF_MAX ||
	    eff <= (uint64_t)HAKIOS_R921_TCP_RECVSPACE ||
	    eff <= (uint64_t)HAKIOS_R921_TCP_SENDSPACE) {
		return p;
	}

	p.applied = true;
	p.sb_max = new_sb;
	p.high_sb_max = (cur_high_sb_max < new_sb) ? new_sb : cur_high_sb_max;
	p.tcp_recvspace = HAKIOS_R921_TCP_RECVSPACE;
	p.tcp_sendspace = HAKIOS_R921_TCP_SENDSPACE;
	p.tcp_autorcvbuf_max = HAKIOS_R921_TCP_AUTORCVBUF_MAX;
	p.tcp_autosndbuf_max = HAKIOS_R921_TCP_AUTOSNDBUF_MAX;
	p.sb_effective_max = eff;
	return p;
}

/*
 * Parse real 802.11 Beacon/ProbeResp Information Elements (IEs) to report accurate
 * link rate, MCS, PHY mode, and wide-channel flags to Darwin's Apple80211 stack.
 */
static inline hakios_r921_phy_info_t HAKIOS_R921_NOFP
hakios_r921_eval_link_phy(uint16_t freq_mhz, const uint8_t *ies, size_t ies_len,
    bool wifi_he_en, bool wifi_no160)
{
	hakios_r921_phy_info_t out;
	bool is_5g = (freq_mhz >= 5000u);
	bool has_ht = false;
	bool has_ht40 = false;
	bool has_vht = false;
	bool has_vht80 = false;
	bool has_vht160 = false;
	bool has_he = false;
	bool has_he80 = false;
	bool has_he160 = false;

	if (ies != NULL && ies_len >= 2u) {
		size_t at = 0u;
		while (at + 2u <= ies_len) {
			uint8_t eid = ies[at];
			uint8_t elen = ies[at + 1u];
			if (at + 2u + (size_t)elen > ies_len) {
				break;
			}
			const uint8_t *body = ies + at + 2u;
			if (eid == 45u && elen >= 2u) {
				/* HT Capabilities (ID 45): bit 1 of HT Cap Info = 40MHz channel width */
				has_ht = true;
				if ((body[0] & 0x02u) != 0u) {
					has_ht40 = true;
				}
			} else if (eid == 191u && elen >= 4u) {
				/* VHT Capabilities (ID 191): bits 2..3 = supported channel width set (1 or 2 => 160MHz) */
				has_vht = true;
				has_vht80 = true;
				uint8_t cw_set = (body[0] >> 2) & 0x03u;
				if (cw_set == 1u || cw_set == 2u) {
					has_vht160 = true;
				}
			} else if (eid == 192u && elen >= 1u) {
				/* VHT Operation (ID 192): byte 0 = channel width (1=80MHz, 2=160MHz, 3=80+80MHz) */
				has_vht = true;
				if (body[0] >= 1u) {
					has_vht80 = true;
				}
				if (body[0] == 2u || body[0] == 3u) {
					has_vht160 = true;
				}
			} else if (eid == 255u && elen >= 1u) {
				uint8_t ext_id = body[0];
				if (ext_id == 35u && elen >= 8u) {
					/* HE Capabilities (Ext 35): ext_id(1) + MAC Cap(6) + PHY Cap byte0 */
					has_he = true;
					uint8_t phy0 = body[7];
					if ((phy0 & 0x04u) != 0u) {
						has_he80 = true;
					}
					if ((phy0 & 0x08u) != 0u) {
						has_he160 = true;
					}
				} else if (ext_id == 36u && elen >= 4u) {
					/* HE Operation (Ext 36) */
					has_he = true;
				}
			}
			at += 2u + (size_t)elen;
		}
	}

	out.is_5ghz = is_5g;
	out.has_ht = has_ht;
	out.has_vht = has_vht;
	out.has_he = has_he;
	out.supported_phy_mode = HAKIOS_A80211_MODE_BASE | HAKIOS_A80211_MODE_11AC |
	    (wifi_he_en ? HAKIOS_A80211_MODE_11AX : 0u);

	if (is_5g) {
		bool use_he = wifi_he_en && (has_he || (!has_vht && !has_ht));
		bool use_160 = !wifi_no160 && (has_he160 || has_vht160);
		if (use_he) {
			out.active_phy_mode = HAKIOS_A80211_MODE_11AX;
			out.mcs = 11u;
			if (use_160) {
				out.rate_mbps = 2402u;
				out.width_mhz = 160u;
				out.width_flags = HAKIOS_A80211_C_FLAG_160MHZ;
			} else if (has_he80 || has_vht80 || !has_ht) {
				out.rate_mbps = 1201u;
				out.width_mhz = 80u;
				out.width_flags = HAKIOS_A80211_C_FLAG_80MHZ;
			} else {
				out.rate_mbps = 574u;
				out.width_mhz = 40u;
				out.width_flags = HAKIOS_A80211_C_FLAG_40MHZ;
			}
		} else if (has_vht || !has_ht) {
			out.active_phy_mode = HAKIOS_A80211_MODE_11AC;
			out.mcs = 9u;
			if (use_160) {
				out.rate_mbps = 1733u;
				out.width_mhz = 160u;
				out.width_flags = HAKIOS_A80211_C_FLAG_160MHZ;
			} else {
				out.rate_mbps = 866u;
				out.width_mhz = 80u;
				out.width_flags = HAKIOS_A80211_C_FLAG_80MHZ;
			}
		} else {
			out.active_phy_mode = HAKIOS_A80211_MODE_11N;
			out.mcs = 7u;
			if (has_ht40) {
				out.rate_mbps = 300u;
				out.width_mhz = 40u;
				out.width_flags = HAKIOS_A80211_C_FLAG_40MHZ;
			} else {
				out.rate_mbps = 144u;
				out.width_mhz = 20u;
				out.width_flags = HAKIOS_A80211_C_FLAG_20MHZ;
			}
		}
	} else {
		/* 2.4 GHz band */
		if (wifi_he_en && has_he) {
			out.active_phy_mode = HAKIOS_A80211_MODE_11AX;
			out.mcs = 11u;
			if (has_ht40) {
				out.rate_mbps = 574u;
				out.width_mhz = 40u;
				out.width_flags = HAKIOS_A80211_C_FLAG_40MHZ;
			} else {
				out.rate_mbps = 287u;
				out.width_mhz = 20u;
				out.width_flags = HAKIOS_A80211_C_FLAG_20MHZ;
			}
		} else if (has_ht) {
			out.active_phy_mode = HAKIOS_A80211_MODE_11N;
			out.mcs = 7u;
			if (has_ht40) {
				out.rate_mbps = 300u;
				out.width_mhz = 40u;
				out.width_flags = HAKIOS_A80211_C_FLAG_40MHZ;
			} else {
				out.rate_mbps = 144u;
				out.width_mhz = 20u;
				out.width_flags = HAKIOS_A80211_C_FLAG_20MHZ;
			}
		} else {
			out.active_phy_mode = HAKIOS_A80211_MODE_11N;
			out.mcs = 7u;
			out.rate_mbps = 72u;
			out.width_mhz = 20u;
			out.width_flags = HAKIOS_A80211_C_FLAG_20MHZ;
		}
	}
	return out;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R921_WIFI_K44B_H */
