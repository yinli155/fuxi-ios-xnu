#ifndef HAKIOS_R924_WIFI_CORPSE_H
#define HAKIOS_R924_WIFI_CORPSE_H

/*
 * R924-KERNEL-WIFI-CORPSE: Pure-Integer (0-FP/SIMD) Policy & Encoding Header
 *
 * Shared single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`bsd/dev/hakios.fuxi_wifi.c`, `bsd/dev/hakios.lx.c`,
 *     `bsd/dev/hakios.net.c`, `bsd/kern/kern_exit.c`)
 *   - Host O2+ASan/UBSan unit test suite (`test_r924_kernel_wifi_corpse.c`)
 *
 * Components:
 *   1. IEEE 802.11ac/ax Extended Capabilities IE (EID 127, len 8, byte7|=0x40
 *      WLAN_EXT_CAPA8_OPMODE_NOTIF) + Operating Mode Notification IE (EID 199,
 *      len 1, IEEE 802.11-2020 Table 9-266 width + Rx NSS) encoder for 5GHz APs,
 *      gated by `wifi_no_omn=1` kill-switch.
 *   2. Lock-free RX PHY statistics classifier (`he/vht/ht/leg/others`,
 *      `bw160/bw80/bw40/bw20`, `nss`, `mcs`) mirroring `lx_80211.c`.
 *   3. Wi-Fi thread priority policy (`92`: strictly above K30 <90 X3 guard,
 *      strictly below >=93 audio/DPU VSync; kill-switch `wifi_hi_pri=0`),
 *      `LX_QUEUE = 2048`, TX/RX batch cap = `128`, NAPI budget = `256` x 4 rounds,
 *      and `1/8` early RXDMA ring refill threshold.
 *   4. Pure-integer `corpse-xray` rate-limit & kill-switch policy (`corpse_xray=0`,
 *      64/boot cap) for `bsd/kern/kern_exit.c` (`-mgeneral-regs-only`, 0-FP/SIMD).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__) && !defined(HAKIOS_R924_HOST_TEST)
#define HAKIOS_R924_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R924_NOFP
#endif

/* Wi-Fi scheduler / ring / batch constants */
#define HAKIOS_R924_WIFI_THREAD_PRI         92
#define HAKIOS_R924_LX_QUEUE_SIZE           2048u
#define HAKIOS_R924_TX_BATCH_CAP            128u
#define HAKIOS_R924_RX_BATCH_CAP            128u
#define HAKIOS_R924_NAPI_BUDGET             256
#define HAKIOS_R924_NAPI_MAX_ROUNDS         4u
#define HAKIOS_R924_REFILL_DIVISOR          8u

/* IEEE 802.11 EID 127 & EID 199 constants (IEEE 802.11-2020 Table 9-266) */
#define HAKIOS_R924_EID_EXT_CAPABILITY      127u
#define HAKIOS_R924_EXT_CAPA_LEN            8u
#define HAKIOS_R924_EXT_CAPA8_OPMODE_NOTIF  0x40u

#define HAKIOS_R924_EID_OPMODE_NOTIF        199u
#define HAKIOS_R924_OPMODE_CW_20MHZ         0x00u
#define HAKIOS_R924_OPMODE_CW_40MHZ         0x01u
#define HAKIOS_R924_OPMODE_CW_80MHZ         0x02u
#define HAKIOS_R924_OPMODE_BW_160_80P80     0x04u
#define HAKIOS_R924_OPMODE_RX_NSS_SHIFT     4u

/* Portable RX PHY encoding / bandwidth enums matching LinuxKPI ieee80211_rx_status */
#define HAKIOS_R924_RX_ENC_LEGACY           0u
#define HAKIOS_R924_RX_ENC_HT               1u
#define HAKIOS_R924_RX_ENC_VHT              2u
#define HAKIOS_R924_RX_ENC_HE               3u

#define HAKIOS_R924_RX_BW_20                0u
#define HAKIOS_R924_RX_BW_40                1u
#define HAKIOS_R924_RX_BW_80                2u
#define HAKIOS_R924_RX_BW_160               3u

/* corpse-xray policy constants */
#define HAKIOS_R924_CORPSE_XRAY_CAP         64u

typedef struct {
	uint64_t he;
	uint64_t vht;
	uint64_t ht;
	uint64_t leg;
	uint64_t bw160;
	uint64_t bw80;
	uint64_t bw40;
	uint64_t bw20;
	uint64_t others;
	uint64_t total;
	uint32_t last_nss;
	uint32_t last_mcs;
} hakios_r924_rx_phy_stats_t;

static inline bool HAKIOS_R924_NOFP
hakios_r924_wifi_use_hi_pri(uint32_t wifi_hi_pri_en)
{
	return wifi_hi_pri_en != 0u;
}

static inline bool HAKIOS_R924_NOFP
hakios_r924_rx_batch_should_flush(uint32_t queued_cnt)
{
	return queued_cnt >= HAKIOS_R924_RX_BATCH_CAP;
}

static inline uint32_t HAKIOS_R924_NOFP
hakios_r924_tx_batch_clamp(uint32_t avail)
{
	return (avail > HAKIOS_R924_TX_BATCH_CAP) ? HAKIOS_R924_TX_BATCH_CAP : avail;
}

static inline bool HAKIOS_R924_NOFP
hakios_r924_refill_should_trigger(int num_free, int bufs_max)
{
	if (bufs_max <= 0 || num_free <= 0) {
		return false;
	}
	int thresh = bufs_max / (int)HAKIOS_R924_REFILL_DIVISOR;
	if (thresh < 1) {
		thresh = 1;
	}
	return num_free >= thresh;
}

/*
 * Encode IEEE 802.11-2020 Operating Mode Notification byte (Table 9-266):
 *   - 20 MHz -> cw=0x00, 40 MHz -> cw=0x01, 80 MHz -> cw=0x02, 160 MHz -> cw=0x02 | 0x04 = 0x06
 *   - Rx NSS bits [6:4] = (clamped_nss - 1) << 4 (nss clamped to 1..8)
 *   - Rx NSS Type bit [7] = 0
 */
static inline uint8_t HAKIOS_R924_NOFP
hakios_r924_encode_opmode_byte(uint32_t width_mhz, uint32_t rx_nss)
{
	uint8_t cw;
	uint32_t nss = (rx_nss < 1u) ? 1u : ((rx_nss > 8u) ? 8u : rx_nss);

	if (width_mhz >= 160u) {
		cw = (uint8_t)(HAKIOS_R924_OPMODE_CW_80MHZ | HAKIOS_R924_OPMODE_BW_160_80P80);
	} else if (width_mhz >= 80u) {
		cw = HAKIOS_R924_OPMODE_CW_80MHZ;
	} else if (width_mhz >= 40u) {
		cw = HAKIOS_R924_OPMODE_CW_40MHZ;
	} else {
		cw = HAKIOS_R924_OPMODE_CW_20MHZ;
	}
	return (uint8_t)(cw | (uint8_t)((nss - 1u) << HAKIOS_R924_OPMODE_RX_NSS_SHIFT));
}

/*
 * Append Extended Capabilities IE (EID 127, 10 B) + Operating Mode Notification IE
 * (EID 199, 3 B) = 13 bytes total when associating on 5GHz and `wifi_no_omn == 0`.
 * Returns bytes written (0 or 13).
 */
static inline size_t HAKIOS_R924_NOFP
hakios_r924_append_5g_omn_ies(uint8_t *out, size_t cap, bool is_5ghz,
    uint32_t wifi_no_omn, uint32_t width_mhz, uint32_t rx_nss)
{
	if (!is_5ghz || wifi_no_omn != 0u || out == NULL || cap < 13u) {
		return 0u;
	}
	/* EID 127: Extended Capabilities (len=8, byte 7 bit 6 = Operating Mode Notification) */
	out[0] = (uint8_t)HAKIOS_R924_EID_EXT_CAPABILITY;
	out[1] = (uint8_t)HAKIOS_R924_EXT_CAPA_LEN;
	out[2] = 0x00u;
	out[3] = 0x00u;
	out[4] = 0x00u;
	out[5] = 0x00u;
	out[6] = 0x00u;
	out[7] = 0x00u;
	out[8] = 0x00u;
	out[9] = (uint8_t)HAKIOS_R924_EXT_CAPA8_OPMODE_NOTIF;

	/* EID 199: Operating Mode Notification (len=1) */
	out[10] = (uint8_t)HAKIOS_R924_EID_OPMODE_NOTIF;
	out[11] = 1u;
	out[12] = hakios_r924_encode_opmode_byte(width_mhz, rx_nss);
	return 13u;
}

static inline void HAKIOS_R924_NOFP
hakios_r924_rx_phy_record(hakios_r924_rx_phy_stats_t *st, uint32_t enc,
    uint32_t bw, uint32_t nss, uint32_t mcs)
{
	if (st == NULL) {
		return;
	}
	switch (enc) {
	case HAKIOS_R924_RX_ENC_HE:
		st->he++;
		break;
	case HAKIOS_R924_RX_ENC_VHT:
		st->vht++;
		break;
	case HAKIOS_R924_RX_ENC_HT:
		st->ht++;
		break;
	case HAKIOS_R924_RX_ENC_LEGACY:
		st->leg++;
		break;
	default:
		st->others++;
		break;
	}
	switch (bw) {
	case HAKIOS_R924_RX_BW_160:
		st->bw160++;
		break;
	case HAKIOS_R924_RX_BW_80:
		st->bw80++;
		break;
	case HAKIOS_R924_RX_BW_40:
		st->bw40++;
		break;
	case HAKIOS_R924_RX_BW_20:
		st->bw20++;
		break;
	default:
		break;
	}
	if (enc != HAKIOS_R924_RX_ENC_LEGACY || st->last_nss == 0u) {
		if (nss != 0u) {
			st->last_nss = nss;
		}
		st->last_mcs = mcs;
	}
	st->total++;
}

static inline bool HAKIOS_R924_NOFP
hakios_r924_corpse_xray_should_log(uint32_t enabled, uint32_t prior_count)
{
	return (enabled != 0u) && (prior_count < HAKIOS_R924_CORPSE_XRAY_CAP);
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R924_WIFI_CORPSE_H */
