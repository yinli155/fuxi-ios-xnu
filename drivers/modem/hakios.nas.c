/*
 * Small QMI NAS parser. Wire IDs and TLVs follow libqmi's qmi-service-nas.json:
 * Serving System (0x24), Get Signal Info (0x4f), Signal Info indication (0x51).
 * It only consumes reports. It never changes modem registration or radio power.
 */
#include <sys/hakios.nas.h>
#include <sys/systm.h>
#include <sys/hakios.qrtr.h>

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint8_t
bars_for(int16_t dbm)
{
	if (dbm < -120) return 1;
	if (dbm < -110) return 2;
	if (dbm < -100) return 3;
	return 4;
}

static void
nas_decode_spn_to_utf8(const uint8_t *raw, size_t len, char *out, size_t out_sz)
{
	size_t o = 0;

	if (len == 0 || out_sz < 2) {
		return;
	}
	if (raw[0] == 0x80 && len >= 3) {
		/* 3GPP TS 23.038 0x80: UCS-2 大端编码（如 4e 2d 56 fd 5e 7f 75 35 = "中国广电"） */
		for (size_t i = 1; i + 1 < len; i += 2) {
			uint16_t cp = (uint16_t)((raw[i] << 8) | raw[i + 1]);
			if (cp == 0x0000 || cp == 0xffff) {
				break;
			}
			if (cp < 0x80) {
				if (o + 1 >= out_sz) break;
				out[o++] = (char)cp;
			} else if (cp < 0x800) {
				if (o + 2 >= out_sz) break;
				out[o++] = (char)(0xc0 | (cp >> 6));
				out[o++] = (char)(0x80 | (cp & 0x3f));
			} else {
				if (o + 3 >= out_sz) break;
				out[o++] = (char)(0xe0 | (cp >> 12));
				out[o++] = (char)(0x80 | ((cp >> 6) & 0x3f));
				out[o++] = (char)(0x80 | (cp & 0x3f));
			}
		}
		out[o] = 0;
		return;
	}
	/* 可打印 ASCII */
	for (size_t i = 0; i < len && o + 1 < out_sz; i++) {
		if (raw[i] == 0 || raw[i] == 0xff) {
			break;
		}
		if (raw[i] >= 0x20 && raw[i] < 0x7f) {
			out[o++] = (char)raw[i];
		}
	}
	out[o] = 0;
}

static void
nas_fill_plmn_name(struct hakios_nas_state *next)
{
	if (next->operator_name[0] != 0) {
		return;
	}
	if (next->mcc == 460) {
		const char *cn = NULL;
		switch (next->mnc) {
		case 15: cn = "中国广电"; break;
		case 0: case 2: case 4: case 7: case 8: cn = "中国移动"; break;
		case 1: case 6: case 9: cn = "中国联通"; break;
		case 3: case 5: case 11: cn = "中国电信"; break;
		default: break;
		}
		if (cn != NULL) {
			strlcpy(next->operator_name, cn, sizeof(next->operator_name));
			return;
		}
	}
	if (next->mcc != 0) {
		snprintf(next->operator_name, sizeof(next->operator_name), "%u-%02u", next->mcc, next->mnc);
	}
}

static void
nas_parse_bcd_plmn(const uint8_t *p, uint16_t *mcc, uint16_t *mnc)
{
	/* 3GPP 24.008 3-byte PLMN: [MCC2|MCC1], [MNC3|MCC3], [MNC2|MNC1] */
	uint8_t mcc1 = p[0] & 0x0f, mcc2 = p[0] >> 4, mcc3 = p[1] & 0x0f;
	uint8_t mnc3 = p[1] >> 4, mnc1 = p[2] & 0x0f, mnc2 = p[2] >> 4;
	if (mcc1 > 9 || mcc2 > 9 || mcc3 > 9 || mnc1 > 9 || mnc2 > 9) {
		return;
	}
	*mcc = (uint16_t)(mcc1 * 100 + mcc2 * 10 + mcc3);
	if (mnc3 <= 9) {
		*mnc = (uint16_t)(mnc1 * 100 + mnc2 * 10 + mnc3);
	} else {
		*mnc = (uint16_t)(mnc1 * 10 + mnc2);
	}
}

int
hakios_nas_apply(struct hakios_nas_state *state, const void *frame, size_t length)
{
	const uint8_t *data = frame;
	struct hakios_nas_state next;
	uint16_t message, payload_size;
	size_t at;
	bool serving = false, signal = false, success = false, result_seen = false, extra = false;
	int16_t level = 0;
	uint8_t radio = 0;

	if (state == NULL || data == NULL || length < 7) return -1;
	if (data[0] != 2 && data[0] != 4) return 0;
	message = le16(data + 3);
	if (message != 0x24 && message != 0x4f && message != 0x51 && message != 0x39 && message != 0x4d) return 0;
	if ((message == 0x4f && data[0] != 2) || (message == 0x51 && data[0] != 4)) return 0;
	payload_size = le16(data + 5);
	if ((size_t)payload_size != length - 7) return -1;
	next = *state;
	for (at = 7; at < length;) {
		uint8_t type;
		uint16_t size;
		const uint8_t *value;
		if (length - at < 3) return -1;
		type = data[at];
		size = le16(data + at + 1);
		at += 3;
		if (size > length - at) return -1;
		value = data + at;
		at += size;
		if (type == 2 && data[0] == 2) {
			if (size != 4) return -1;
			result_seen = true;
			success = le16(value) == 0;
		} else if (message == 0x24 && type == 1) {
			static unsigned shown;

			if (size < 5 || size < (size_t)5 + value[4]) return -1;
			if (shown++ < 4) {
				printf("nas: serving system: registration %u (0 none, 1 registered, 2 searching, 3 denied, 4 unknown), "
				    "CS %u, PS %u, network %u, %u radios%s%u\n", value[0], value[1], value[2], value[3], value[4],
				    value[4] ? ", the first " : "", value[4] ? value[5] : 0);
			}
			next.registered = value[0] == 1;
			next.bars = next.registered && next.has_signal ? bars_for(next.dbm) : 0;
			serving = true;
		} else if (message == 0x24 && type == 0x10 && size >= 5 && size >= (size_t)5 + value[4]) {
			/* the current PLMN: MCC, MNC (16 bits each), the description's length and bytes */
			unsigned n = value[4] < sizeof(next.operator_name) - 1 ? value[4] : sizeof(next.operator_name) - 1;

			next.mcc = le16(value);
			next.mnc = le16(value + 2);
			if (n > 0) {
				memcpy(next.operator_name, value + 5, n);
				next.operator_name[n] = 0;
			}
			nas_fill_plmn_name(&next);
			extra = true;
		} else if (message == 0x39 && (type == 0x10 || type == 0x11 || type == 0x12) && size >= 2) {
			/* NAS Get Operator Name (0x39): TLV 0x10 SPN / 0x12 Operator String */
			static unsigned op_shown;
			if (op_shown++ < 6) {
				printf("nas: opname(0x39) tlv=%#x len=%u head=%02x %02x %02x %02x\n",
				    type, size, value[0], value[1], size > 2 ? value[2] : 0, size > 3 ? value[3] : 0);
			}
			if (type == 0x10 && size >= 3 && value[1] > 0 && (size_t)2 + value[1] <= size && next.operator_name[0] == 0) {
				nas_decode_spn_to_utf8(value + 2, value[1], next.operator_name, sizeof(next.operator_name));
				if (next.operator_name[0] != 0) {
					extra = true;
				}
			} else if (type == 0x11 && size >= 7 && next.mcc == 0) {
				/* TLV 0x11 PLMN Name List: [cnt, ... ASCII MCC/MNC 如 "46015"] */
				for (size_t k = 0; k + 5 <= size; k++) {
					if (value[k] == '4' && value[k + 1] == '6' && value[k + 2] == '0' &&
					    value[k + 3] >= '0' && value[k + 3] <= '9' && value[k + 4] >= '0' && value[k + 4] <= '9') {
						next.mcc = 460;
						next.mnc = (uint16_t)((value[k + 3] - '0') * 10 + (value[k + 4] - '0'));
						nas_fill_plmn_name(&next);
						extra = true;
						break;
					}
				}
			}
		} else if (message == 0x4d && (type == 0x18 || type == 0x17 || type == 0x16 || type == 0x15 || type == 0x29 || type == 0x4a)) {
			/* NAS Get Sys Info (0x4d): LTE(0x18) / WCDMA(0x17) / GSM(0x16) / NR5G(0x4a) */
			static unsigned sys_shown;
			if (sys_shown++ < 8) {
				printf("nas: sysinfo(0x4d) tlv=%#x len=%u bytes=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
				    type, size,
				    size > 0 ? value[0] : 0, size > 1 ? value[1] : 0, size > 2 ? value[2] : 0, size > 3 ? value[3] : 0,
				    size > 4 ? value[4] : 0, size > 5 ? value[5] : 0, size > 6 ? value[6] : 0, size > 7 ? value[7] : 0,
				    size > 8 ? value[8] : 0, size > 9 ? value[9] : 0, size > 10 ? value[10] : 0, size > 11 ? value[11] : 0,
				    size > 12 ? value[12] : 0, size > 13 ? value[13] : 0, size > 14 ? value[14] : 0, size > 15 ? value[15] : 0);
			}
			/* QMI NAS Sys Info: LTE(0x18) 中 offset 11..13 为 3-byte ASCII/BCD PLMN (MCC/MNC)，NR5G(0x4a) 中 offset 10..12 或 11..13 */
			if (type == 0x18 && size >= 15 && value[10] == 1 && next.mcc == 0) {
				/* ASCII MCC(3) + MNC(2/3) 或 BCD */
				if (value[11] >= '0' && value[11] <= '9' && value[12] >= '0' && value[12] <= '9' && value[13] >= '0' && value[13] <= '9') {
					next.mcc = (uint16_t)((value[11] - '0') * 100 + (value[12] - '0') * 10 + (value[13] - '0'));
					if (size >= 17 && value[14] >= '0' && value[14] <= '9' && value[15] >= '0' && value[15] <= '9') {
						if (value[16] >= '0' && value[16] <= '9') {
							next.mnc = (uint16_t)((value[14] - '0') * 100 + (value[15] - '0') * 10 + (value[16] - '0'));
						} else {
							next.mnc = (uint16_t)((value[14] - '0') * 10 + (value[15] - '0'));
						}
					}
					nas_fill_plmn_name(&next);
					extra = true;
				}
			} else if (type == 0x4a && size >= 14 && next.mcc == 0) {
				/* 扫描 TLV 0x4a 中紧跟 0x01 valid flag 后的 3-byte ASCII MCC (如 "460") 或 3-byte BCD PLMN (如 0x64 0xf0 0x51) */
				for (size_t k = 0; k + 5 < size; k++) {
					if (value[k] == '4' && value[k + 1] == '6' && value[k + 2] == '0' &&
					    value[k + 3] >= '0' && value[k + 3] <= '9' && value[k + 4] >= '0' && value[k + 4] <= '9') {
						next.mcc = 460;
						next.mnc = (uint16_t)((value[k + 3] - '0') * 10 + (value[k + 4] - '0'));
						nas_fill_plmn_name(&next);
						extra = true;
						break;
					}
				}
				if (next.mcc == 0) {
					for (size_t k = 0; k + 3 <= size; k++) {
						uint16_t tmcc = 0, tmnc = 0;
						nas_parse_bcd_plmn(value + k, &tmcc, &tmnc);
						if (tmcc == 460 && tmnc <= 99) {
							next.mcc = tmcc;
							next.mnc = tmnc;
							nas_fill_plmn_name(&next);
							extra = true;
							break;
						}
					}
				}
			}
		} else if ((message == 0x4f || message == 0x51) && type == 0x17 && size >= 4) {
			level = (int16_t)le16(value); radio = 12; signal = true;
		} else if ((message == 0x4f || message == 0x51) && type == 0x14 && size >= 6 && radio != 12) {
			level = (int16_t)le16(value + 2); radio = 8; signal = true;
		} else if ((message == 0x4f || message == 0x51) && type == 0x13 && size >= 3 && !signal) {
			level = (int8_t)value[0]; radio = 5; signal = true;
		} else if ((message == 0x4f || message == 0x51) && type == 0x12 && size >= 1 && !signal) {
			level = (int8_t)value[0]; radio = 4; signal = true;
		}
	}
	if (data[0] == 2 && (!result_seen || !success)) return 0;
	if (signal && level >= -150 && level <= -30) {
		next.has_signal = true;
		next.dbm = level;
		next.radio_interface = radio;
		next.bars = next.registered ? bars_for(level) : 0;
	}
	if (!serving && !signal && !extra) return 0;
	if (next.registered == state->registered && next.has_signal == state->has_signal && next.mcc == state->mcc && next.mnc == state->mnc &&
	    strcmp(next.operator_name, state->operator_name) == 0 &&
	    next.radio_interface == state->radio_interface && next.dbm == state->dbm && next.bars == state->bars) return 0;
	*state = next;
	return 1;
}

static void
nas_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct hakios_nas_client *client = context;

	if (!client->connected || node != client->peer_node || port != client->peer_port) return;
	client->answers++;
	if (hakios_nas_apply(&client->state, data, length) == 1 && client->changed != NULL)
		client->changed(client->context, &client->state);
}

static void
nas_server(void *context, bool arrived, uint32_t service, uint32_t version, uint32_t instance,
    uint32_t node, uint32_t port)
{
	struct hakios_nas_client *client = context;
	(void)version;
	(void)instance;
	if (service != 3) return; /* QMI NAS */
	if (arrived && !client->connected) {
		client->connected = true;
		client->peer_node = node;
		client->peer_port = port;
		if (client->port != NULL) (void)hakios_nas_client_poll(client);
	} else if (!arrived && client->connected && node == client->peer_node && port == client->peer_port) {
		client->connected = false;
		client->state = (struct hakios_nas_state){0};
		if (client->changed != NULL) client->changed(client->context, &client->state);
	}
}

int
hakios_nas_client_open(struct hakios_nas_client *client, const struct hakios_qrtr_ops *transport,
    void (*changed)(void *, const struct hakios_nas_state *), void *context)
{
	int error;
	if (client == NULL || transport == NULL || transport->open == NULL || transport->lookup == NULL ||
	    transport->send == NULL || transport->close == NULL) return -1;
	*client = (struct hakios_nas_client){0};
	client->transport = transport;
	client->changed = changed;
	client->context = context;
	client->port = transport->open(nas_receive, nas_server, client);
	if (client->port == NULL) return -1;
	error = transport->lookup(client->port, 3, 0, 0);
	if (error != 0) {
		hakios_nas_client_close(client);
		return error;
	}
	return 0;
}

int
hakios_nas_client_poll(struct hakios_nas_client *client)
{
	uint8_t request[7] = {0};
	const uint16_t messages[4] = {0x24, 0x4f, 0x4d, 0x39};
	unsigned count = client->state.operator_name[0] != 0 ? 2 : 4;
	int error;
	if (client == NULL || client->port == NULL || !client->connected) return -1;
	for (unsigned i = 0; i < count; i++) {
		client->transaction++;
		if (client->transaction == 0) client->transaction++;
		request[1] = (uint8_t)client->transaction;
		request[2] = (uint8_t)(client->transaction >> 8);
		request[3] = (uint8_t)messages[i];
		request[4] = (uint8_t)(messages[i] >> 8);
		error = client->transport->send(client->port, client->peer_node, client->peer_port, request, sizeof(request));
		if (error != 0) return error;
	}
	return 0;
}

void
hakios_nas_client_close(struct hakios_nas_client *client)
{
	if (client != NULL && client->port != NULL) {
		client->transport->close(client->port);
		client->port = NULL;
		client->connected = false;
	}
}
