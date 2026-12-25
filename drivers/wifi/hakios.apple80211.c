/*
 * Darwin-on-hakios: Apple80211, answered in the kernel.
 *
 * Darwin's Wi-Fi side -- wifid, and through it Settings and the status bar -- talks to a Wi-Fi
 * driver in requests that were once ioctls and are, where the driver offers no user client,
 * ioctls still: SIOCGA80211 and SIOCSA80211 on any socket, with a struct apple80211req that
 * names the interface, a request type, a value, and a buffer in the caller's memory
 * (IO80211.framework: Apple80211Get/Set and their kin all end there). XNU hands an interface
 * ioctl it does not know to the interface, so they arrive in drivers/net/hakios.net.c, which
 * passes them here when its link is a radio.
 *
 * What is asked is answered from the station boundary (sys/hakios.sta.h): the radio's power,
 * its channels, a scan and what it heard, the network joined. What happens there by itself is
 * told to Darwin the way a driver tells it: kernel events of class 6 (IEEE 802.11), subclass 1,
 * whose code is Apple80211's own event number and whose data begins with the interface's name
 * in 16 bytes (IO80211.framework reads them from a PF_SYSTEM socket and compares the name).
 *
 * Every request is still written to the log -- who asks, get or set, the type, the value, the
 * length -- because which of them wifid needs is found that way. Never what a request carries:
 * a network's name or its key may be in there.
 *
 * The request types and the layouts are Apple's. The old ones are as the headers of its open
 * IO80211 sources once described them (apple80211_ioctl.h, apple80211_var.h); where Darwin userland 16.5
 * differs the layout was read out of IO80211.framework of 16.5, which fills and reads the same
 * structures on the other side (Apple80211GetWithIOCTL, _getScanData, _addScanResultToList,
 * _performAssociation, _dispatchAsyncAssocEvent, _dispatchLinkChangedEvent).
 *
 * A join: ASSOCIATE (20) carries the network's name, perhaps its access point, and the
 * passphrase as typed (the framework does not make the key of it), and is answered at once;
 * when the station has joined or failed, event 9 says so, and ASSOCIATE_RESULT (21) gives the
 * outcome as one of Apple80211's result numbers, which the framework turns into its errors:
 * 1 success, 21 "invalid PMK" (a wrong passphrase), 9 a timeout, 2 anything else.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/hakios.input.h>
#include <sys/hakios.net.h>
#include <sys/hakios.sta.h>
#include <pexpert/pexpert.h>
#include <sys/sockio.h>
#include <sys/systm.h>

#include "hakios_r921_wifi_k44b.h"
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
extern bool hakios_cpufreq_touch_recent_ms(uint32_t window_ms) __attribute__((weak));

#define SIOCSA80211             0x802869c8u     /* _IOW('i', 200, struct apple80211req) */
#define SIOCGA80211             0xc02869c9u     /* _IOWR('i', 201, struct apple80211req) */

struct apple80211req {
	char req_if_name[16];
	int32_t req_type;
	int32_t req_val;
	uint32_t req_len;
	user_addr_t req_data __attribute__((aligned(8)));
};

/* (as far as they have come by: the names help reading the log) */
static const char *
type_name(int32_t type)
{
	static const struct {
		int32_t type;
		const char *name;
	} names[] = {
		{ 1, "SSID" }, { 2, "AUTH_TYPE" }, { 3, "CIPHER_KEY" }, { 4, "CHANNEL" }, { 5, "POWERSAVE" }, { 6, "PROTMODE" },
		{ 7, "TXPOWER" }, { 8, "RATE" }, { 9, "BSSID" }, { 10, "SCAN_REQ" }, { 11, "SCAN_RESULT" }, { 12, "CARD_CAPABILITIES" },
		{ 13, "STATE" }, { 14, "PHY_MODE" }, { 15, "OP_MODE" }, { 16, "RSSI" }, { 17, "NOISE" }, { 18, "INT_MIT" }, { 19, "POWER" },
		{ 20, "ASSOCIATE" }, { 21, "ASSOCIATE_RESULT" }, { 22, "DISASSOCIATE" }, { 23, "STATUS_DEV_NAME" }, { 24, "IBSS_MODE" },
		{ 25, "HOST_AP_MODE" }, { 26, "AP_MODE" }, { 27, "SUPPORTED_CHANNELS" }, { 28, "LOCALE" }, { 29, "DEAUTH" },
		{ 30, "COUNTERMEASURES" }, { 32, "RATE_SET" }, { 42, "STATION_LIST" }, { 43, "DRIVER_VERSION" },
		{ 44, "HARDWARE_VERSION" }, { 46, "RSN_IE" }, { 47, "BACKGROUND_SCAN" }, { 48, "AP_IE_LIST" }, { 49, "STATS" },
		{ 50, "ASSOCIATION_STATUS" }, { 51, "COUNTRY_CODE" }, { 54, "RADIO_INFO" }, { 57, "MCS" }, { 66, "MCS_INDEX_SET" },
		{ 79, "STA_STATS" }, { 80, "ROAM_THRESH" }, { 85, "IE" }, { 86, "SCAN_REQ_MULTIPLE" }, { 87, "BTCOEX_MODE" },
		{ 90, "SCANCACHE_CLEAR" }, { 94, "VIRTUAL_IF_CREATE" }, { 95, "VIRTUAL_IF_DELETE" },
		{ 96, "VIRTUAL_IF_ROLE" }, { 97, "VIRTUAL_IF_PARENT" }, { 103, "CURRENT_NETWORK" },
		{ 106, "RSSI_BOUNDS" }, { 107, "ROAM" }, { 115, "POWER_DEBUG_INFO" },
		{ 207, "CHANNELS_INFO" }, { 254, "HW_SUPPORTED_CHANNELS" }, { 365, "DISPLAY_STATE" },
		{ 383, "SET_PROPERTY" }, { 419, "LTE_RESTRICTED_CHANNELS" }, { 423, "COUNTRY_BAND_SUPPORT" },
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (names[i].type == type) {
			return names[i].name;
		}
	}
	return "?";
}

/* ---- the layouts ------------------------------------------------------------------------------------------ */

#define CHANNEL_20MHZ           0x2u
#define CHANNEL_40MHZ           0x4u
#define CHANNEL_2GHZ            0x8u
#define CHANNEL_5GHZ            0x10u
#define CHANNEL_ACTIVE          0x80u           /* the radio may send there */
#define CHANNEL_DFS             0x100u
#define CHANNEL_80MHZ           0x400u
#define CHANNEL_160MHZ          0x800u

struct apple80211_channel {
	uint32_t version, channel, flags;
};

/* SUPPORTED_CHANNELS (27) and HW_SUPPORTED_CHANNELS (254): 4824 bytes */
struct apple80211_channels {
	uint32_t version, count;
	struct apple80211_channel channels[401];
	uint32_t unused;
};

/* CHANNELS_INFO (207): 10016 bytes; of each channel a byte in each of several rows, and a word of flags */
struct apple80211_channels_info {
	uint8_t unknown_0[12];
	uint16_t count;
	uint8_t unknown_1[800];
	uint8_t number[400], indoor[400], dfs[400], passive[400], wide_40[400], wide_80[400];
	uint8_t unknown_2[1602];
	uint32_t flags[400];
	uint8_t unknown_3[3600];
} __attribute__((packed));

/* SCAN_REQ (10): 5456 bytes */
struct apple80211_scan_request {
	uint32_t version, bss_type;
	uint8_t bssid[6], unused_0[2];
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint32_t scan_type;                     /* 1: asking, 2: listening only */
	uint32_t phy_mode;
	uint16_t dwell_ms, unused_1;
	uint32_t rest_ms;
	uint32_t channel_count;
	struct apple80211_channel channels[400];
	uint64_t flags;
	uint32_t unused_2;
	uint32_t name_count;                    /* networks asked for by name, each in 56 bytes */
	uint8_t names[10][56];
	uint32_t short_ssid, unused_3;
};

/* SCAN_REQ_MULTIPLE (86): 5344 bytes (used by _Apple80211ScanDynamic) */
struct apple80211_scan_request_multiple {
	uint8_t prefix[0x200];
	uint32_t scan_type;
	uint32_t phy_mode;
	uint16_t dwell_ms, unused_1;
	uint32_t rest_ms;
	uint32_t channel_count;
	struct apple80211_channel channels[400];
	uint8_t tail[12];
};

/* SCAN_RESULT (11) and CURRENT_NETWORK (103): 1164 bytes */
struct apple80211_scan_result {
	uint32_t version;
	struct apple80211_channel channel;
	uint16_t noise_known;
	int16_t noise, snr, rssi;
	uint16_t beacon_interval, capability;
	uint8_t bssid[6];
	uint8_t rate_count, unused_0;
	uint32_t rates[15];                     /* Mbit/s */
	uint8_t ssid_length, ssid[32], unused_1[3];
	uint32_t age_ms;
	uint8_t flags, unused_2;
	uint16_t elements_length;               /* comes in as the room there is */
	uint8_t elements[1024];
};

/* ASSOCIATE (20): 592 bytes; of what follows the key (the RSN element wifid built, flags) nothing is used */
struct apple80211_assoc {
	uint32_t version;
	uint16_t mode, auth_lower, auth_upper, unused_0;
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint8_t bssid[6], unused_1[2];
	uint32_t key_version, key_length, key_cipher;   /* cipher 10: a passphrase as typed; 6: the key (from 64 hex digits) */
	uint16_t key_flags, key_index;
	uint8_t key[64];
	uint8_t rest[0x250 - 0x88];
};

#define CIPHER_PMK              6
#define CIPHER_PASSPHRASE       10

/* the link event's data (at least 32 bytes, or the framework drops the event) */
struct apple80211_link_changed {
	uint8_t down, unused_0[3];
	int32_t rssi;
	uint16_t snr, noise;
	uint8_t unused_1[4];
	uint8_t involuntary, unused_2[3];
	uint32_t reason, subreason;
	uint8_t unused_3[4];
};

_Static_assert(sizeof(struct apple80211_assoc) == 592 && offsetof(struct apple80211_assoc, key) == 0x48,
    "the association request as Darwin userland 16.5 has it");
_Static_assert(sizeof(struct apple80211_link_changed) == 32 && offsetof(struct apple80211_link_changed, reason) == 0x14,
    "the link event as Darwin userland 16.5 reads it");
_Static_assert(sizeof(struct apple80211_channels) == 4824, "the channel list as Darwin userland 16.5 has it");
_Static_assert(sizeof(struct apple80211_channels_info) == 10016 && offsetof(struct apple80211_channels_info, number) == 0x32e &&
    offsetof(struct apple80211_channels_info, flags) == 0x12d0, "the channels' description as Darwin userland 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_request) == 5456 && offsetof(struct apple80211_scan_request, channels) == 0x48 &&
    offsetof(struct apple80211_scan_request, flags) == 0x1308 && offsetof(struct apple80211_scan_request, names) == 0x1318,
    "the scan request as Darwin userland 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_request_multiple) == 5344 &&
    offsetof(struct apple80211_scan_request_multiple, scan_type) == 0x200 &&
    offsetof(struct apple80211_scan_request_multiple, channel_count) == 0x210 &&
    offsetof(struct apple80211_scan_request_multiple, channels) == 0x214,
    "the multiple scan request as Darwin userland 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_result) == 1164 && offsetof(struct apple80211_scan_result, ssid_length) == 0x60 &&
    offsetof(struct apple80211_scan_result, age_ms) == 0x84 && offsetof(struct apple80211_scan_result, elements) == 0x8c,
    "a scan's result as Darwin userland 16.5 has it");

/* Apple80211's events (APPLE80211_M_...) */
enum { EVENT_POWER_CHANGED = 1, EVENT_SSID_CHANGED = 2, EVENT_BSSID_CHANGED = 3, EVENT_LINK_CHANGED = 4, EVENT_ASSOC_DONE = 9,
       EVENT_SCAN_DONE = 10 };

static const char interface_name[16] = "en0";   /* (drivers/net/hakios.net.c makes one interface, and that is its name) */

static LCK_GRP_DECLARE(apple80211_lock_group, "hakios-apple80211");
static LCK_MTX_DECLARE(apple80211_lock, &apple80211_lock_group);
static unsigned result_next;                    /* which of what the last scan heard a SCAN_RESULT request gets next */
static uint32_t join_result;                    /* of the last join asked for: 0 while it runs, then Apple80211's number */
static uint64_t last_scan_done_ns;              /* 上次成功扫网完成的单调时钟（纳秒），用于已关联后台扫描缓存复用 */
static bool power_ui = true;                    /* power state visible to UserLand while detached or toggling */
static bool power_ui_forced;                    /* true once Settings/wifid explicitly set power */
static void post(uint32_t code, const void *data, uint32_t length);

static uint64_t
apple80211_now_ns(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

/* ---- channels ---------------------------------------------------------------------------------------- */

static unsigned
channel_number(unsigned frequency)
{
	return frequency == 2484 ? 14 : frequency < 4000 ? (frequency - 2407) / 5 : (frequency - 5000) / 5;
}

static unsigned
channel_frequency(const struct apple80211_channel *channel)
{
	bool low = channel->flags & CHANNEL_2GHZ ? true : channel->flags & CHANNEL_5GHZ ? false : channel->channel <= 14;

	if (channel->channel == 0 || channel->channel > 196 || (channel->flags & 0x2000)) {     /* (0x2000: 6 GHz) */
		return 0;
	}
	return low ? (channel->channel == 14 ? 2484 : 2407 + 5 * channel->channel) : 5000 + 5 * channel->channel;
}

static void
channel_fill(struct apple80211_channel *channel, unsigned frequency, unsigned flags)
{
	channel->version = 1;
	channel->channel = channel_number(frequency);
	channel->flags = CHANNEL_20MHZ | (frequency < 4000 ? CHANNEL_2GHZ : CHANNEL_5GHZ) | (flags & HAKIOS_STA_CHANNEL_PASSIVE ?
	    0 : CHANNEL_ACTIVE) | (flags & HAKIOS_STA_CHANNEL_RADAR ? CHANNEL_DFS : 0);
}

/* ---- what the caller is given back ------------------------------------------------------------------- */

/* At most as many bytes as it has room for. */
static int
give(const struct apple80211req *request, const void *data, size_t length)
{
	return request->req_data == USER_ADDR_NULL ? 0 : copyout(data, request->req_data, length < request->req_len ? length :
	       request->req_len);
}

/* An access point in the form a scan's result has; the caller has said how much room for elements there is. */
static int
give_network(const struct apple80211req *request, const struct hakios_sta_bss *bss)
{
	struct apple80211_scan_result *result = kalloc_data(sizeof(*result), Z_WAITOK | Z_ZERO);
	unsigned room = sizeof(result->elements);
	int error;

	if (result == NULL) {
		return ENOMEM;
	}
	if (request->req_len >= sizeof(*result) && copyin(request->req_data, result, offsetof(struct apple80211_scan_result,
	    elements)) == 0 && result->elements_length < room) {
		room = result->elements_length;
	}
	bzero(result, sizeof(*result));
	result->version = 1;
	channel_fill(&result->channel, bss->frequency, 0);
	result->rssi = bss->rssi;
	result->beacon_interval = bss->beacon_interval;
	result->capability = bss->capability;
	memcpy(result->bssid, bss->bssid, sizeof(result->bssid));
	result->ssid_length = bss->ssid_length;
	memcpy(result->ssid, bss->ssid, bss->ssid_length);
	result->age_ms = bss->age_ms;
	result->elements_length = (uint16_t)(bss->elements_length <= room ? bss->elements_length : 0);
	memcpy(result->elements, bss->elements, result->elements_length);
	/* the rates it says it has (elements 1 and 50: units of 500 kbit/s, the top bit marks the ones everybody must have) */
	for (unsigned at = 0; at + 2 <= bss->elements_length && at + 2 + bss->elements[at + 1] <= bss->elements_length;
	    at += 2 + bss->elements[at + 1]) {
		for (unsigned i = 0; (bss->elements[at] == 1 || bss->elements[at] == 50) && i < bss->elements[at + 1]; i++) {
			unsigned rate = (bss->elements[at + 2 + i] & 0x7f) / 2;

			if (rate != 0 && rate <= 54 && result->rate_count < 15) {
				result->rates[result->rate_count++] = rate;
			}
		}
	}
	error = give(request, result, sizeof(*result));
	kfree_data(result, sizeof(*result));
	return error;
}

/* ---- get ---------------------------------------------------------------------------------------------- */

static int
get(struct apple80211req *request)
{
	struct hakios_sta_state *state;
	int error = 0;

	switch (request->req_type) {
	case 43:
	case 44: {                              /* the driver's and the hardware's name: the text alone, in 256 bytes */
		static const char name[256] = "hakios: ath11k for the WCN6750";

		return give(request, name, sizeof(name));
	}
	case 12: {
		/*
		 * What the card can do, a bit each (apple80211_var.h: APPLE80211_CAP_*): the 13 bytes are the
		 * bits alone, from the first (the framework hands in a buffer that begins after the old
		 * header's version word). AES, AES-CCM, power management, short slot and preamble, WPA2, WME,
		 * short guard interval at 20 MHz. Read wrong, the framework sees no WPA2 and builds no join
		 * for a WPA2 network ("Unable to join").
		 */
		uint8_t bits[13] = { 0 };
		static const uint8_t has[] = { 2, 3, 6, 9, 10, 14, 17, 19 };

		for (unsigned i = 0; i < sizeof(has); i++) {
			bits[has[i] / 8] |= (uint8_t)(1u << (has[i] % 8));
		}
		return give(request, bits, sizeof(bits));
	}
	case 19: {                              /* the radio's power: one radio. Until the driver is up it reflects power_ui */
		bool on;
		struct {
			uint32_t version, radios, state[4];
		} answer = { .version = 1, .radios = 1 };

		if (hakios_sta_present()) {
			on = hakios_sta_powered();
		} else {
			lck_mtx_lock(&apple80211_lock);
			on = power_ui;
			lck_mtx_unlock(&apple80211_lock);
		}
		answer.state[0] = on ? 1u : 0u;
		return give(request, &answer, sizeof(answer));
	}
	case 5:                                 /* powersave disabled */
		request->req_val = 0;
		return 0;
	case 6: {                               /* protection mode */
		struct {
			uint32_t version, mode, threshold;
		} answer = { .version = 1, .mode = 0, .threshold = 2346 };

		return give(request, &answer, sizeof(answer));
	}
	case 15:                                /* the mode: a station (APPLE80211_M_STA) */
		request->req_val = 1;
		return 0;
	case 18:                                /* interrupt mitigation: auto */
		request->req_val = 1;
		return 0;
	case 106: {                             /* RSSI bounds */
		struct {
			uint32_t version;
			int32_t lower, upper;
			uint32_t reserved;
		} answer = { .version = 1, .lower = -90, .upper = -40 };

		return give(request, &answer, sizeof(answer));
	}
	case 115: {                             /* POWER_DEBUG_INFO: 1288 bytes */
		void *buf = kalloc_data(1288, Z_WAITOK | Z_ZERO);

		if (buf == NULL) {
			return ENOMEM;
		}
		*(uint32_t *)buf = 1;
		error = give(request, buf, 1288);
		kfree_data(buf, 1288);
		return error;
	}
	case 423:                               /* COUNTRY_BAND_SUPPORT: 2.4 GHz | 5 GHz */
		request->req_val = 3;
		return 0;
	case 51: {                              /* the regulatory country code: 2 ASCII letters + NUL */
		static const char cc[3] = "US";

		return give(request, cc, sizeof(cc));
	}
	case 27:
	case 254: {                             /* the channels the radio may tune to */
		struct apple80211_channels *answer;
		struct hakios_sta_channel channels[96];
		unsigned count = hakios_sta_channels(channels, 96);

		if (count == 0 || (answer = kalloc_data(sizeof(*answer), Z_WAITOK | Z_ZERO)) == NULL) {
			return count == 0 ? ENXIO : ENOMEM;
		}
		answer->version = 1;
		answer->count = count;
		for (unsigned i = 0; i < count; i++) {
			channel_fill(&answer->channels[i], channels[i].frequency, channels[i].flags);
		}
		error = give(request, answer, sizeof(*answer));
		kfree_data(answer, sizeof(*answer));
		return error;
	}
	case 207: {                             /* ... and more of each */
		struct apple80211_channels_info *answer;
		struct hakios_sta_channel channels[96];
		unsigned count = hakios_sta_channels(channels, 96);

		if (count == 0 || (answer = kalloc_data(sizeof(*answer), Z_WAITOK | Z_ZERO)) == NULL) {
			return count == 0 ? ENXIO : ENOMEM;
		}
		answer->count = (uint16_t)count;
		for (unsigned i = 0; i < count; i++) {
			struct apple80211_channel channel;

			channel_fill(&channel, channels[i].frequency, channels[i].flags);
			answer->number[i] = (uint8_t)channel.channel;
			answer->dfs[i] = (channels[i].flags & HAKIOS_STA_CHANNEL_RADAR) != 0;
			answer->passive[i] = (channels[i].flags & HAKIOS_STA_CHANNEL_PASSIVE) != 0;
			if (channels[i].frequency >= 5000u) {
				bool no160 = (hakios_wifi_option("wifi_no160") != 0u);
				answer->wide_40[i] = 1u;
				answer->wide_80[i] = 1u;
				channel.flags |= CHANNEL_40MHZ | CHANNEL_80MHZ | (no160 ? 0u : CHANNEL_160MHZ);
			}
			answer->flags[i] = channel.flags;
		}
		error = give(request, answer, sizeof(*answer));
		kfree_data(answer, sizeof(*answer));
		return error;
	}
	case 21:                                /* how the last join went (0: not over yet) */
		lck_mtx_lock(&apple80211_lock);
		request->req_val = (int32_t)join_result;
		lck_mtx_unlock(&apple80211_lock);
		return 0;
	case 11: {                              /* what the last scan heard, one access point a request; EIO: that was all */
		struct hakios_sta_bss *bss = kalloc_data(sizeof(*bss), Z_WAITOK);
		unsigned index;
		bool there;

		if (bss == NULL) {
			return ENOMEM;
		}
		lck_mtx_lock(&apple80211_lock);
		index = result_next++;
		lck_mtx_unlock(&apple80211_lock);
		there = hakios_sta_heard(index, bss);
		error = there ? give_network(request, bss) : EIO;
		kfree_data(bss, sizeof(*bss));
		return error;
	}
	default:
		break;
	}

	/* the rest is about the network joined, and there is none unless the station says so */
	if ((state = kalloc_data(sizeof(*state), Z_WAITOK)) == NULL) {
		return ENOMEM;
	}
	hakios_sta_state(state);
	switch (request->req_type) {
	case 13:                                /* the state: APPLE80211_S_INIT 0, _SCAN 1, _AUTH 2, _ASSOC 3, _RUN 4 */
		request->req_val = state->phase == HAKIOS_STA_JOINED ? 4 : state->phase == HAKIOS_STA_JOINING ? 2 :
		    state->phase == HAKIOS_STA_SCANNING ? 1 : 0;
		break;
	case 1:                                 /* its name; the length goes back in the request */
		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else if ((error = give(request, state->bss.ssid, state->bss.ssid_length)) == 0) {
			request->req_len = state->bss.ssid_length;
		}
		break;
	case 9:                                 /* its access point's address */
		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, state->bss.bssid, 6);
		break;
	case 4: {                               /* its channel (r921: real negotiated bandwidth flag) */
		struct {
			uint32_t version;
			struct apple80211_channel channel;
		} answer = { .version = 1 };

		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else {
			bool he_en = (hakios_wifi_option("wifi_he") != 0u);
			bool no160 = (hakios_wifi_option("wifi_no160") != 0u);
			hakios_r921_phy_info_t phy = hakios_r921_eval_link_phy(
			    state->bss.frequency, state->bss.elements, state->bss.elements_length, he_en, no160);
			channel_fill(&answer.channel, state->bss.frequency, 0);
			answer.channel.flags = (answer.channel.flags & ~CHANNEL_20MHZ) | phy.width_flags;
			error = give(request, &answer, sizeof(answer));
		}
		break;
	}
	case 14: {                              /* PHY modes supported and active (r921: 11AC/11AX) */
		bool he_en = (hakios_wifi_option("wifi_he") != 0u);
		bool no160 = (hakios_wifi_option("wifi_no160") != 0u);
		hakios_r921_phy_info_t phy = hakios_r921_eval_link_phy(
		    state->bss.frequency, state->bss.elements, state->bss.elements_length, he_en, no160);
		struct {
			uint32_t version, phy_mode, active_phy_mode;
		} answer = { .version = 1, .phy_mode = phy.supported_phy_mode,
			     .active_phy_mode = state->phase == HAKIOS_STA_JOINED ? phy.active_phy_mode : 0u };

		error = give(request, &answer, sizeof(answer));
		break;
	}
	case 16: {                              /* how strongly it is heard: dBm, per radio and all together, twice over */
		struct {
			uint32_t version, radios, unit;
			int32_t each[4], all, each_ext[4], all_ext;
		} answer = { .version = 1, .radios = 1, .each = { state->bss.rssi }, .all = state->bss.rssi,
			     .each_ext = { state->bss.rssi }, .all_ext = state->bss.rssi };

		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 17: {                              /* background noise: dBm */
		struct {
			uint32_t version, radios, unit;
			int32_t each[4], all, each_ext[4], all_ext;
		} answer = { .version = 1, .radios = 1, .each = { -95 }, .all = -95,
			     .each_ext = { -95 }, .all_ext = -95 };

		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 103:                               /* all of it, as a scan's result */
		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give_network(request, &state->bss);
		break;
	case 2: {                               /* how it was joined: open system, or WPA2 with a passphrase */
		struct {
			uint32_t version, lower, upper, extended;
		} answer = { .version = 1, .lower = 1, .upper = (state->bss.capability & 0x10) ? 8u : 0u };

		error = state->phase != HAKIOS_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 8: {                               /* current TX rate (Mbit/s, r921 real 5GHz/HE/VHT rate) */
		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else {
			bool he_en = (hakios_wifi_option("wifi_he") != 0u);
			bool no160 = (hakios_wifi_option("wifi_no160") != 0u);
			hakios_r921_phy_info_t phy = hakios_r921_eval_link_phy(
			    state->bss.frequency, state->bss.elements, state->bss.elements_length, he_en, no160);
			request->req_val = (int32_t)phy.rate_mbps;
		}
		break;
	}
	case 57: {                              /* current MCS index (r921 real HE/VHT/HT MCS) */
		if (state->phase != HAKIOS_STA_JOINED) {
			error = ENXIO;
		} else {
			bool he_en = (hakios_wifi_option("wifi_he") != 0u);
			bool no160 = (hakios_wifi_option("wifi_no160") != 0u);
			hakios_r921_phy_info_t phy = hakios_r921_eval_link_phy(
			    state->bss.frequency, state->bss.elements, state->bss.elements_length, he_en, no160);
			request->req_val = (int32_t)phy.mcs;
		}
		break;
	}
	default:
		error = EOPNOTSUPP;
		break;
	}
	kfree_data(state, sizeof(*state));
	return error;
}

/* ---- set ---------------------------------------------------------------------------------------------- */

static int
set_scan(const struct apple80211req *request, char *said, size_t said_size)
{
	struct apple80211_scan_request *asked = NULL;
	struct apple80211_scan_request_multiple *asked_m = NULL;
	const struct apple80211_channel *channels;
	struct hakios_sta_scan *what;
	uint32_t scan_type, channel_count, ssid_length = 0, name_count = 0;
	uint16_t dwell_ms;
	uint64_t flags = 0;
	unsigned unknown = 0;
	bool is_mult = request->req_type == 86;
	int error;

	if (is_mult ? (request->req_len != sizeof(*asked_m)) : (request->req_len != sizeof(*asked))) {
		return EINVAL;
	}
	if (!hakios_sta_present()) {
		return EBUSY;                   /* (the radio is still being brought up: the framework tries again) */
	}
	what = kalloc_data(sizeof(*what), Z_WAITOK | Z_ZERO);
	if (is_mult) {
		asked_m = kalloc_data(sizeof(*asked_m), Z_WAITOK);
		if (asked_m == NULL || what == NULL || (error = copyin(request->req_data, asked_m, sizeof(*asked_m))) != 0) {
			error = asked_m == NULL || what == NULL ? ENOMEM : error;
			goto out;
		}
		scan_type = asked_m->scan_type;
		dwell_ms = asked_m->dwell_ms;
		channel_count = asked_m->channel_count;
		channels = asked_m->channels;
	} else {
		asked = kalloc_data(sizeof(*asked), Z_WAITOK);
		if (asked == NULL || what == NULL || (error = copyin(request->req_data, asked, sizeof(*asked))) != 0) {
			error = asked == NULL || what == NULL ? ENOMEM : error;
			goto out;
		}
		if (asked->ssid_length <= sizeof(what->ssid)) {
			what->ssid_length = (uint8_t)asked->ssid_length;
			memcpy(what->ssid, asked->ssid, asked->ssid_length);
		}
		scan_type = asked->scan_type;
		dwell_ms = asked->dwell_ms;
		channel_count = asked->channel_count;
		channels = asked->channels;
		ssid_length = asked->ssid_length;
		name_count = asked->name_count;
		flags = asked->flags;
	}
	what->passive = scan_type == 2;
	what->dwell_ms = dwell_ms;
	/* (more channels than there is room to name: every channel) */
	for (unsigned i = 0; i < channel_count && i < 400 && channel_count <= 64; i++) {
		unsigned frequency = channel_frequency(&channels[i]);

		if (frequency != 0) {
			what->frequencies[what->frequency_count++] = (uint16_t)frequency;
		} else {
			unknown++;
		}
	}
	snprintf(said, said_size, " (a scan%s: type %u, %u channels of which %u are not the radio's, %u ms on each, a name of %u bytes, "
	    "%u more names, flags %#llx)", is_mult ? "-mult" : "", scan_type, channel_count, unknown, dwell_ms, ssid_length,
	    name_count, flags);
	if (channel_count != 0 && channel_count <= 64 && what->frequency_count == 0) {
		error = EINVAL;                 /* (nothing of what is asked for is a channel of this radio's) */
	} else {
		/*
		 * 单 MAC 射频已关联时，wifid 高频发起 2.4GHz 后台被动扫描会导致离信道断流 ~726 ms：
		 * [1] 45 秒内已有扫描缓存且本次为无目标 SSID 的被动扫描，直接复用缓存并通知 SCAN_DONE；
		 * [2] 其余已关联扫描将单信道驻留 dwell_ms 封顶在 40 ms，避免长时断流。
		 */
		struct hakios_sta_state *st = kalloc_data(sizeof(*st), Z_WAITOK | Z_ZERO);
		bool joined = false;
		if (st != NULL) {
			hakios_sta_state(st);
			joined = (st->phase == HAKIOS_STA_JOINED);
			kfree_data(st, sizeof(*st));
		}
		/* Wave B1: 暗屏态通配扫描 60s 合并 (boot-arg fuxi_wifi_dark_scan_ms 可调/0 禁用)；
		 * 亮屏已关联且最近 5s 触控活跃期被动扫描合并扩至 180s（常规 45s），绝不阻断定向 SSID 扫描。 */
		bool panel_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
		static int wb1_wifi_cached = -1;
		static int dark_scan_ms_cached = -1;
		if (dark_scan_ms_cached < 0) {
			uint32_t wb1 = 1u, v = 60000u;
			PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
			PE_parse_boot_argn("fuxi_wifi_dark_scan_ms", &v, sizeof(v));
			wb1_wifi_cached = (wb1 != 0u) ? 1 : 0;
			dark_scan_ms_cached = (wb1 == 0u) ? 0 : ((v > 600000u) ? 600000 : (int)v);
		}
		uint32_t dark_scan_ms = (uint32_t)dark_scan_ms_cached;
		uint64_t coalesce_ns = 0ull;
		if (what->ssid_length == 0) {
			if (panel_dark && dark_scan_ms > 0u) {
				coalesce_ns = (uint64_t)dark_scan_ms * 1000000ull;
			} else if (joined && what->passive) {
				bool touch_active = (wb1_wifi_cached != 0) && (hakios_cpufreq_touch_recent_ms != NULL) &&
				    hakios_cpufreq_touch_recent_ms(5000u);
				coalesce_ns = touch_active ? 180000000000ull : 45000000000ull;
			}
		}
		if (coalesce_ns != 0ull) {
			uint64_t now_ns = apple80211_now_ns();
			uint64_t prev_ns;
			lck_mtx_lock(&apple80211_lock);
			prev_ns = last_scan_done_ns;
			lck_mtx_unlock(&apple80211_lock);
			if (prev_ns != 0 && now_ns >= prev_ns && (now_ns - prev_ns) < coalesce_ns) {
				struct hakios_sta_bss *probe = kalloc_data(sizeof(*probe), Z_WAITOK);
				bool has_cache = (probe != NULL && hakios_sta_heard(0, probe));
				if (probe != NULL) {
					kfree_data(probe, sizeof(*probe));
				}
				if (has_cache) {
					lck_mtx_lock(&apple80211_lock);
					result_next = 0;
					lck_mtx_unlock(&apple80211_lock);
					post(EVENT_SCAN_DONE, NULL, 0);
					error = 0;
					goto out;
				}
			}
		}
		if (joined && (what->dwell_ms == 0 || what->dwell_ms > 40u)) {
			what->dwell_ms = 40u;
		}
		lck_mtx_lock(&apple80211_lock);
		result_next = 0;
		lck_mtx_unlock(&apple80211_lock);
		error = hakios_sta_ask_scan(what);
	}
out:
	if (asked != NULL) {
		kfree_data(asked, sizeof(*asked));
	}
	if (asked_m != NULL) {
		kfree_data(asked_m, sizeof(*asked_m));
	}
	if (what != NULL) {
		kfree_data(what, sizeof(*what));
	}
	return error;
}

static int
set_join(const struct apple80211req *request, char *said, size_t said_size)
{
	struct apple80211_assoc *asked;
	struct hakios_sta_join *what;
	int error;

	if (request->req_len < offsetof(struct apple80211_assoc, rest)) {
		return EINVAL;
	}
	asked = kalloc_data(sizeof(*asked), Z_WAITOK | Z_ZERO);
	what = kalloc_data(sizeof(*what), Z_WAITOK | Z_ZERO);
	if (asked == NULL || what == NULL || (error = copyin(request->req_data, asked, offsetof(struct apple80211_assoc, rest))) != 0) {
		error = asked == NULL || what == NULL ? ENOMEM : error;
		goto out;
	}
	/* (lengths and kinds only: the name, the access point and the key stay out of the log) */
	snprintf(said, said_size, " (a join: a name of %u bytes, %s access point, authentication %#x/%#x, a key of %u bytes of kind %u)",
	    asked->ssid_length, asked->bssid[0] | asked->bssid[1] | asked->bssid[2] | asked->bssid[3] | asked->bssid[4] |
	    asked->bssid[5] ? "a given" : "any", asked->auth_lower, asked->auth_upper, asked->key_length, asked->key_cipher);
	if (asked->ssid_length == 0 || asked->ssid_length > sizeof(what->ssid)) {
		error = EINVAL;
		goto out;
	}
	what->ssid_length = (uint8_t)asked->ssid_length;
	memcpy(what->ssid, asked->ssid, asked->ssid_length);
	memcpy(what->bssid, asked->bssid, sizeof(what->bssid));
	if (asked->key_length == 0) {
		what->security = HAKIOS_STA_OPEN;
	} else if (asked->key_cipher == CIPHER_PASSPHRASE && asked->key_length >= 8 && asked->key_length <= 63) {
		what->security = HAKIOS_STA_WPA2_PSK;
		what->passphrase_length = (uint8_t)asked->key_length;
		memcpy(what->passphrase, asked->key, asked->key_length);
	} else if (asked->key_cipher == CIPHER_PMK && asked->key_length == sizeof(what->pmk)) {
		what->security = HAKIOS_STA_WPA2_PSK;
		memcpy(what->pmk, asked->key, sizeof(what->pmk));
	} else {
		error = EINVAL;
		goto out;
	}
	lck_mtx_lock(&apple80211_lock);
	join_result = 0;
	lck_mtx_unlock(&apple80211_lock);
	error = hakios_sta_ask_join(what);
out:
	if (asked != NULL) {
		memset_s(asked, sizeof(*asked), 0, sizeof(*asked));
		kfree_data(asked, sizeof(*asked));
	}
	if (what != NULL) {
		memset_s(what, sizeof(*what), 0, sizeof(*what));
		kfree_data(what, sizeof(*what));
	}
	return error;
}

static int
set(const struct apple80211req *request, char *said, size_t said_size)
{
	switch (request->req_type) {
	case 20:
		return set_join(request, said, said_size);
	case 22:                                /* leave the network */
		return hakios_sta_ask_leave();
	case 19: {                              /* the radio's power */
		struct {
			uint32_t version, radios, state[4];
		} asked;
		bool on;
		int error;

		if (request->req_len < sizeof(asked) || (error = copyin(request->req_data, &asked, sizeof(asked))) != 0) {
			return request->req_len < sizeof(asked) ? EINVAL : error;
		}
		on = asked.state[0] != 0;
		snprintf(said, said_size, " (power: %s)", on ? "on" : "off");
		lck_mtx_lock(&apple80211_lock);
		power_ui = on;
		power_ui_forced = true;
		lck_mtx_unlock(&apple80211_lock);
		if (!hakios_sta_present()) {
			post(EVENT_POWER_CHANGED, NULL, 0);
			return 0;
		}
		error = hakios_sta_ask_power(on);
		if (error == ENXIO) {
			post(EVENT_POWER_CHANGED, NULL, 0);
			return 0;
		}
		if (error == 0) {
			post(EVENT_POWER_CHANGED, NULL, 0);
		}
		return error;
	}
	case 10:
	case 86:
		return set_scan(request, said, said_size);
	case 25:                                /* HOST_AP_MODE: accept stop/client mode (val != 1) */
		return request->req_val == 1 ? EOPNOTSUPP : 0;
	case 51:                                /* COUNTRY_CODE */
	case 365:                               /* DISPLAY_STATE */
	case 383:                               /* SET_PROPERTY */
	case 419:                               /* LTE_RESTRICTED_CHANNELS */
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

/* ---- events -------------------------------------------------------------------------------------------- */

static void
post(uint32_t code, const void *data, uint32_t length)
{
	struct kev_msg message = { .vendor_code = KEV_VENDOR_APPLE, .kev_class = KEV_IEEE80211_CLASS, .kev_subclass = 1,
		                   .event_code = code };
	char name[16];

	memcpy(name, interface_name, sizeof(name));
	message.dv[0].data_length = sizeof(name);
	message.dv[0].data_ptr = name;
	if (length != 0) {
		message.dv[1].data_length = length;
		message.dv[1].data_ptr = __DECONST(void *, data);
	}
	kev_post_msg(&message);
}

/* What the station side says has happened (drivers/wifi/hakios.sta.c calls this, on its thread or the station's). */
void
hakios_apple80211_event(enum hakios_sta_event event, int status)
{
	static unsigned said;

	if (said < 200) {
		said++;
		printf("apple80211: the station says: %s, %d\n", event == HAKIOS_STA_POWER ? "power" : event == HAKIOS_STA_SCAN_DONE ?
		    "a scan is over" : event == HAKIOS_STA_JOIN_DONE ? "a join is over" : "the link", status);
	}
	switch (event) {
	case HAKIOS_STA_POWER: {
		bool ask_off = false;

		lck_mtx_lock(&apple80211_lock);
		if (status != 0 && power_ui_forced && !power_ui) {
			power_ui_forced = false;
			ask_off = true;
		} else {
			power_ui_forced = false;
			power_ui = hakios_sta_present() ? hakios_sta_powered() : (status != 0);
		}
		lck_mtx_unlock(&apple80211_lock);
		if (ask_off) {
			(void)hakios_sta_ask_power(false);
		} else {
			post(EVENT_POWER_CHANGED, NULL, 0);
		}
		break;
	}
	case HAKIOS_STA_SCAN_DONE:
		lck_mtx_lock(&apple80211_lock);
		result_next = 0;
		if (status == 0) {
			last_scan_done_ns = apple80211_now_ns();
		}
		lck_mtx_unlock(&apple80211_lock);
		post(EVENT_SCAN_DONE, NULL, 0);
		break;
	case HAKIOS_STA_JOIN_DONE:
		lck_mtx_lock(&apple80211_lock);
		join_result = status == 0 ? 1 : status == EAUTH ? 21 : status == ETIMEDOUT ? 9 : 2;
		lck_mtx_unlock(&apple80211_lock);
		post(EVENT_ASSOC_DONE, NULL, 0);
		break;
	case HAKIOS_STA_LINK: {
		struct apple80211_link_changed link = { .down = status != 1, .involuntary = status != 1 && status != 0,
			                                .reason = status != 1 && status != 0 ? 4 : 0 };      /* (4: gone, not asked) */
		struct hakios_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);

		if (state != NULL) {
			hakios_sta_state(state);
			link.rssi = status == 1 ? state->bss.rssi : 0;
			kfree_data(state, sizeof(*state));
		}
		post(EVENT_SSID_CHANGED, NULL, 0);
		post(EVENT_BSSID_CHANGED, NULL, 0);
		post(EVENT_LINK_CHANGED, &link, sizeof(link));
		break;
	}
	}
}

/* ---- the requests as they arrive --------------------------------------------------------------------- */

/*
 * How often each kind of request came and how it fared: said when the run ends, because the
 * lines said along the way can be lost with the middle of a long log.
 */
static struct {
	int32_t type;
	bool set;
	unsigned times, answered;
	int last_error;
} kinds[96];
static unsigned kind_count;

static void
note(const struct apple80211req *request, bool is_set, int error)
{
	unsigned i;

	lck_mtx_lock(&apple80211_lock);
	for (i = 0; i < kind_count && !(kinds[i].type == request->req_type && kinds[i].set == is_set); i++) {
	}
	if (i < sizeof(kinds) / sizeof(kinds[0])) {
		if (i == kind_count) {
			kinds[kind_count++] = (typeof(kinds[0])) { .type = request->req_type, .set = is_set };
		}
		kinds[i].times++;
		kinds[i].answered += error == 0;
		kinds[i].last_error = error != 0 ? error : kinds[i].last_error;
	}
	lck_mtx_unlock(&apple80211_lock);
}

void
hakios_apple80211_summary(void)
{
	static bool said;

	if (said) {
		return;
	}
	said = true;
	for (unsigned i = 0; i < kind_count; i++) {
		printf("apple80211: in this run: %s %d (%s) %u times, answered %u times%s", kinds[i].set ? "set" : "get", kinds[i].type,
		    type_name(kinds[i].type), kinds[i].times, kinds[i].answered, kinds[i].last_error == 0 ? "\n" : "");
		if (kinds[i].last_error != 0) {
			printf("; the last refusal: %d%s\n", kinds[i].last_error, kinds[i].last_error == EOPNOTSUPP ? " (not built)" : "");
		}
	}
}

/* An Apple80211 request for the radio's interface, from the process that is running now. */
errno_t
hakios_apple80211_ioctl(u_long command, void *data)
{
	static unsigned routine_said, important_said;
	struct apple80211req *request = data;
	char who[32] = "?", what[200] = "";
	bool is_set = command == SIOCSA80211;
	bool important, unexpected;
	int error;

	if (command != SIOCSA80211 && command != SIOCGA80211) {
		return EOPNOTSUPP;
	}
	proc_selfname(who, sizeof(who));
	error = is_set ? set(request, what, sizeof(what)) : get(request);
	note(request, is_set, error);
	important = (is_set && (request->req_type == 10 || request->req_type == 19 || request->req_type == 20 ||
	    request->req_type == 22 || request->req_type == 86)) ||
	    (!is_set && request->req_type == 21 && (request->req_val != 0 || error != 0));
	unexpected = error != 0 && error != ENXIO && error != EIO && error != EOPNOTSUPP;
	/* Log state-changing ioctls and errors for the whole run while keeping routine polls bounded. */
	if (((important || unexpected) && important_said < 2000) || (!important && !unexpected && routine_said < 60)) {
		if (important || unexpected) {
			important_said++;
		} else {
			routine_said++;
		}
		printf("apple80211: %s %s %d (%s), value %d, %u bytes%s: %s", who, is_set ? "sets" : "gets", request->req_type,
		    type_name(request->req_type), request->req_val, request->req_len, what, error == 0 ? "answered\n" : error ==
		    EOPNOTSUPP ? "REFUSED\n" : "");
		if (error != 0 && error != EOPNOTSUPP) {
			printf("error %d\n", error);
		}
	}
	return error;
}
