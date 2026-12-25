/*
 * hakios_autotestd.m — Minimal, 0%-idle-CPU, LAN-restricted HTTP verification daemon for fuxi HakiOS.
 *
 * Design principles:
 *   1. Zero performance interference: single-threaded blocking accept() loop, zero background
 *      polling timers, zero persistent fb_rec mirrors.
 *   2. Strict security boundary: binds 0.0.0.0:8123, hard-checks peer IP in {192.168.5.5, 127.0.0.1},
 *      hard-checks header "X-Hakios-Token: hakios-ab-r698", zero arbitrary shell/exec endpoints.
 *   3. Zero PrivateFrameworks hard links: SpringBoardServices and libproc are loaded lazily via dlopen().
 *   4. Dual-compile host unit-test support via -DHAKIOS_AUTOTESTD_UNITTEST (ASan+UBSan).
 */

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AT_LISTEN_PORT       8123u
#define AT_AUTH_TOKEN        "hakios-ab-r698"
#define AT_MAX_REQ_BYTES     8192u
#define AT_MAX_TOUCH_ARGV    12u
#define AT_FUXI_METER_SLOTS  128u

/* Mirror of FuxiFrameMeter.h struct fuxi_frame_meter_v1 (verified byte-identical). */
struct at_frame_meter_v1 {
	uint32_t version, dark;
	uint64_t frames, contacts, dark_entries, vsync_completed, quiet_completed;
	uint64_t done[AT_FUXI_METER_SLOTS];
};

struct at_frame_stats {
	bool     valid;
	uint32_t sample_count;
	uint32_t interval_count;
	double   fps;
	double   p50_ms;
	double   p95_ms;
	double   p99_ms;
	double   max_ms;
	uint32_t jank_16ms_cnt;
	uint32_t jank_33ms_cnt;
	uint64_t sorted_us[AT_FUXI_METER_SLOTS];
};

struct at_http_req {
	char   method[12];
	char   path[128];
	char   query[256];
	char   token[128];
	size_t content_length;
	char   body[4096];
	size_t body_len;
};

struct at_touch_cmd {
	char action[32];
	char args[AT_MAX_TOUCH_ARGV][32];
	int  argc;
};

/* ============================================================================
 * Portable Core Logic (compiled in both iOS daemon and Linux ASan/UBSan tests)
 * ============================================================================ */

static bool
at_ip_allowed(const char *ip)
{
	if (!ip) return false;
	return strcmp(ip, "192.168.5.5") == 0 || strcmp(ip, "127.0.0.1") == 0;
}

static bool
at_token_valid(const char *hdr_val)
{
	if (!hdr_val) return false;
	const char *exp = AT_AUTH_TOKEN;
	size_t elen = strlen(exp);
	size_t hlen = strlen(hdr_val);
	if (hlen != elen) return false;
	unsigned char diff = 0;
	for (size_t i = 0; i < elen; i++) {
		diff |= (unsigned char)(hdr_val[i] ^ exp[i]);
	}
	return diff == 0;
}

static bool
at_bundle_valid(const char *bid)
{
	if (!bid || bid[0] == '\0') return false;
	size_t len = strlen(bid);
	if (len > 127u) return false;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)bid[i];
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
		if (!ok) return false;
		if (c == '.' && i + 1 < len && bid[i + 1] == '.') return false;
	}
	return true;
}

static int
at_ascii_strncasecmp(const char *a, const char *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned char ca = (unsigned char)a[i];
		unsigned char cb = (unsigned char)b[i];
		if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
		if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
		if (ca != cb) return (int)ca - (int)cb;
		if (ca == '\0') return 0;
	}
	return 0;
}

static bool
at_query_get(const char *query, const char *key, char *out, size_t out_cap)
{
	if (!query || !key || !out || out_cap == 0) return false;
	size_t klen = strlen(key);
	const char *p = query;
	while (*p) {
		const char *amp = strchr(p, '&');
		size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
		if (seg_len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
			size_t vlen = seg_len - klen - 1u;
			if (vlen >= out_cap) return false;
			memcpy(out, p + klen + 1u, vlen);
			out[vlen] = '\0';
			return true;
		}
		if (!amp) break;
		p = amp + 1;
	}
	return false;
}

/* Parse raw HTTP/1.x request buffer. Returns 0 on success, -1 on malformed/oversized. */
static int
at_parse_http_request(const char *raw, size_t raw_len, struct at_http_req *req)
{
	if (!raw || raw_len == 0 || raw_len > AT_MAX_REQ_BYTES || !req) return -1;
	memset(req, 0, sizeof(*req));

	/* Locate header/body separator \r\n\r\n */
	const char *hdr_end = NULL;
	for (size_t i = 0; i + 3 < raw_len; i++) {
		if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
			hdr_end = raw + i;
			break;
		}
	}
	if (!hdr_end) return -1;

	/* Parse request line: METHOD TARGET HTTP/1.x */
	const char *line_end = NULL;
	for (const char *q = raw; q + 1 < hdr_end + 2; q++) {
		if (q[0] == '\r' && q[1] == '\n') {
			line_end = q;
			break;
		}
	}
	if (!line_end) return -1;

	const char *sp1 = memchr(raw, ' ', (size_t)(line_end - raw));
	if (!sp1 || sp1 == raw) return -1;
	size_t mlen = (size_t)(sp1 - raw);
	if (mlen >= sizeof(req->method)) return -1;
	memcpy(req->method, raw, mlen);
	req->method[mlen] = '\0';

	const char *target = sp1 + 1;
	const char *sp2 = memchr(target, ' ', (size_t)(line_end - target));
	if (!sp2 || sp2 == target) return -1;
	size_t tlen = (size_t)(sp2 - target);

	const char *qmark = memchr(target, '?', tlen);
	if (qmark) {
		size_t plen = (size_t)(qmark - target);
		size_t qlen = tlen - plen - 1u;
		if (plen == 0 || plen >= sizeof(req->path) || qlen >= sizeof(req->query)) return -1;
		memcpy(req->path, target, plen);
		req->path[plen] = '\0';
		memcpy(req->query, qmark + 1, qlen);
		req->query[qlen] = '\0';
	} else {
		if (tlen == 0 || tlen >= sizeof(req->path)) return -1;
		memcpy(req->path, target, tlen);
		req->path[tlen] = '\0';
	}

	/* Parse headers */
	const char *cur = line_end + 2;
	while (cur < hdr_end) {
		const char *nl = NULL;
		for (const char *q = cur; q + 1 <= hdr_end + 1; q++) {
			if (q[0] == '\r' && q[1] == '\n') {
				nl = q;
				break;
			}
		}
		if (!nl) nl = hdr_end;
		const char *colon = memchr(cur, ':', (size_t)(nl - cur));
		if (colon) {
			size_t nlen = (size_t)(colon - cur);
			const char *val = colon + 1;
			while (val < nl && (*val == ' ' || *val == '\t')) val++;
			const char *vend = nl;
			while (vend > val && (vend[-1] == ' ' || vend[-1] == '\t')) vend--;
			size_t vlen = (size_t)(vend - val);

			if (nlen == 14 && at_ascii_strncasecmp(cur, "X-Hakios-Token", 14) == 0) {
				if (vlen < sizeof(req->token)) {
					memcpy(req->token, val, vlen);
					req->token[vlen] = '\0';
				}
			} else if (nlen == 14 && at_ascii_strncasecmp(cur, "Content-Length", 14) == 0) {
				char clbuf[24];
				if (vlen == 0 || vlen >= sizeof(clbuf)) return -1;
				memcpy(clbuf, val, vlen);
				clbuf[vlen] = '\0';
				char *ep = NULL;
				unsigned long cl = strtoul(clbuf, &ep, 10);
				if (!ep || *ep != '\0' || cl >= sizeof(req->body)) return -1;
				req->content_length = (size_t)cl;
			}
		}
		if (nl >= hdr_end) break;
		cur = nl + 2;
	}

	const char *body_start = hdr_end + 4;
	size_t avail = (size_t)((raw + raw_len) - body_start);
	size_t copy_n = req->content_length > 0 ? req->content_length : avail;
	if (copy_n > avail) copy_n = avail;
	if (copy_n >= sizeof(req->body)) return -1;
	if (copy_n > 0) {
		memcpy(req->body, body_start, copy_n);
	}
	req->body[copy_n] = '\0';
	req->body_len = copy_n;
	return 0;
}

/* Minimal flat-JSON extractors for structured /touch payload (no arbitrary eval/shell). */
static bool
at_json_get_str(const char *json, const char *key, char *out, size_t cap)
{
	if (!json || !key || !out || cap == 0) return false;
	char pat[48];
	int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
	if (pn <= 0 || (size_t)pn >= sizeof(pat)) return false;
	const char *p = strstr(json, pat);
	if (!p) return false;
	p += pn;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (*p != ':') return false;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (*p != '"') return false;
	p++;
	size_t n = 0;
	while (*p && *p != '"') {
		if (*p == '\\' || (unsigned char)*p < 0x20) return false;
		if (n + 1 >= cap) return false;
		out[n++] = *p++;
	}
	if (*p != '"') return false;
	out[n] = '\0';
	return true;
}

static bool
at_json_get_num(const char *json, const char *key, double *out)
{
	if (!json || !key || !out) return false;
	char pat[48];
	int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
	if (pn <= 0 || (size_t)pn >= sizeof(pat)) return false;
	const char *p = strstr(json, pat);
	if (!p) return false;
	p += pn;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (*p != ':') return false;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	char *ep = NULL;
	double v = strtod(p, &ep);
	if (!ep || ep == p || !isfinite(v)) return false;
	if (*ep != '\0' && *ep != ',' && *ep != '}' &&
	    *ep != ' ' && *ep != '\t' && *ep != '\r' && *ep != '\n') {
		return false;
	}
	*out = v;
	return true;
}

static bool
at_coord_ok(double v)
{
	return isfinite(v) && v >= 0.0 && v <= 1.0;
}

static bool
at_int_range_ok(double v, int lo, int hi, int *out)
{
	if (!isfinite(v) || v < (double)lo || v > (double)hi) return false;
	*out = (int)(v + 0.5);
	return *out >= lo && *out <= hi;
}

static int
at_parse_touch_json(const char *json, struct at_touch_cmd *cmd)
{
	if (!json || !cmd) return -1;
	memset(cmd, 0, sizeof(*cmd));
	if (!at_json_get_str(json, "action", cmd->action, sizeof(cmd->action))) return -1;

	if (strcmp(cmd->action, "tap") == 0) {
		double x = 0, y = 0;
		if (!at_json_get_num(json, "x", &x) || !at_json_get_num(json, "y", &y)) return -1;
		if (!at_coord_ok(x) || !at_coord_ok(y)) return -1;
		snprintf(cmd->args[0], sizeof(cmd->args[0]), "tap");
		snprintf(cmd->args[1], sizeof(cmd->args[1]), "%.4f", x);
		snprintf(cmd->args[2], sizeof(cmd->args[2]), "%.4f", y);
		cmd->argc = 3;
		return 0;
	}
	if (strcmp(cmd->action, "swipe") == 0) {
		double x0 = 0, y0 = 0, x1 = 0, y1 = 0, ms_d = 300.0;
		int ms = 300;
		if (!at_json_get_num(json, "x0", &x0) || !at_json_get_num(json, "y0", &y0) ||
		    !at_json_get_num(json, "x1", &x1) || !at_json_get_num(json, "y1", &y1)) return -1;
		if (!at_coord_ok(x0) || !at_coord_ok(y0) || !at_coord_ok(x1) || !at_coord_ok(y1)) return -1;
		if (at_json_get_num(json, "ms", &ms_d) && !at_int_range_ok(ms_d, 10, 15000, &ms)) return -1;
		snprintf(cmd->args[0], sizeof(cmd->args[0]), "swipe");
		snprintf(cmd->args[1], sizeof(cmd->args[1]), "%.4f", x0);
		snprintf(cmd->args[2], sizeof(cmd->args[2]), "%.4f", y0);
		snprintf(cmd->args[3], sizeof(cmd->args[3]), "%.4f", x1);
		snprintf(cmd->args[4], sizeof(cmd->args[4]), "%.4f", y1);
		snprintf(cmd->args[5], sizeof(cmd->args[5]), "%d", ms);
		cmd->argc = 6;
		return 0;
	}
	if (strcmp(cmd->action, "drag") == 0) {
		double x0 = 0, y0 = 0, x1 = 0, y1 = 0, ms_d = 300.0, hold_d = 0.0, grab_d = 0.0;
		int ms = 300, hold = 0, grab = 0;
		if (!at_json_get_num(json, "x0", &x0) || !at_json_get_num(json, "y0", &y0) ||
		    !at_json_get_num(json, "x1", &x1) || !at_json_get_num(json, "y1", &y1)) return -1;
		if (!at_coord_ok(x0) || !at_coord_ok(y0) || !at_coord_ok(x1) || !at_coord_ok(y1)) return -1;
		if (at_json_get_num(json, "ms", &ms_d) && !at_int_range_ok(ms_d, 10, 15000, &ms)) return -1;
		if (at_json_get_num(json, "hold", &hold_d) && !at_int_range_ok(hold_d, 0, 15000, &hold)) return -1;
		if (at_json_get_num(json, "grab", &grab_d) && !at_int_range_ok(grab_d, 0, 5000, &grab)) return -1;
		snprintf(cmd->args[0], sizeof(cmd->args[0]), "drag");
		snprintf(cmd->args[1], sizeof(cmd->args[1]), "%.4f", x0);
		snprintf(cmd->args[2], sizeof(cmd->args[2]), "%.4f", y0);
		snprintf(cmd->args[3], sizeof(cmd->args[3]), "%.4f", x1);
		snprintf(cmd->args[4], sizeof(cmd->args[4]), "%.4f", y1);
		snprintf(cmd->args[5], sizeof(cmd->args[5]), "%d", ms);
		snprintf(cmd->args[6], sizeof(cmd->args[6]), "%d", hold);
		cmd->argc = 7;
		if (grab > 0) {
			snprintf(cmd->args[7], sizeof(cmd->args[7]), "%d", grab);
			cmd->argc = 8;
		}
		return 0;
	}
	if (strcmp(cmd->action, "hold") == 0) {
		double x = 0, y = 0, ms_d = 500.0;
		int ms = 500;
		if (!at_json_get_num(json, "x", &x) || !at_json_get_num(json, "y", &y)) return -1;
		if (!at_coord_ok(x) || !at_coord_ok(y)) return -1;
		if (at_json_get_num(json, "ms", &ms_d) && !at_int_range_ok(ms_d, 20, 15000, &ms)) return -1;
		snprintf(cmd->args[0], sizeof(cmd->args[0]), "hold");
		snprintf(cmd->args[1], sizeof(cmd->args[1]), "%.4f", x);
		snprintf(cmd->args[2], sizeof(cmd->args[2]), "%.4f", y);
		snprintf(cmd->args[3], sizeof(cmd->args[3]), "%d", ms);
		cmd->argc = 4;
		return 0;
	}
	if (strcmp(cmd->action, "zigzag") == 0) {
		double x = 0.5, y0 = 0.35, y1 = 0.72, ms_d = 500.0, n_d = 5.0, step_d = 8.0;
		int ms = 500, n = 5, step = 8;
		if (!at_json_get_num(json, "x", &x) || !at_json_get_num(json, "y0", &y0) ||
		    !at_json_get_num(json, "y1", &y1)) return -1;
		if (!at_coord_ok(x) || !at_coord_ok(y0) || !at_coord_ok(y1)) return -1;
		if (at_json_get_num(json, "ms", &ms_d) && !at_int_range_ok(ms_d, 50, 5000, &ms)) return -1;
		if (at_json_get_num(json, "n", &n_d) && !at_int_range_ok(n_d, 1, 50, &n)) return -1;
		if (at_json_get_num(json, "step", &step_d) && !at_int_range_ok(step_d, 4, 100, &step)) return -1;
		snprintf(cmd->args[0], sizeof(cmd->args[0]), "zigzag");
		snprintf(cmd->args[1], sizeof(cmd->args[1]), "%.4f", x);
		snprintf(cmd->args[2], sizeof(cmd->args[2]), "%.4f", y0);
		snprintf(cmd->args[3], sizeof(cmd->args[3]), "%.4f", y1);
		snprintf(cmd->args[4], sizeof(cmd->args[4]), "%d", ms);
		snprintf(cmd->args[5], sizeof(cmd->args[5]), "%d", n);
		snprintf(cmd->args[6], sizeof(cmd->args[6]), "%d", step);
		cmd->argc = 7;
		return 0;
	}
	if (strcmp(cmd->action, "button") == 0) {
		char name[16];
		double ms_d = 80.0;
		int ms = 80;
		if (!at_json_get_str(json, "name", name, sizeof(name))) return -1;
		if (strcmp(name, "home") != 0 && strcmp(name, "lock") != 0 &&
		    strcmp(name, "volup") != 0 && strcmp(name, "voldown") != 0) return -1;
		if (at_json_get_num(json, "ms", &ms_d) && !at_int_range_ok(ms_d, 20, 5000, &ms)) return -1;
		snprintf(cmd->args[0], sizeof(cmd->args[0]), "button");
		snprintf(cmd->args[1], sizeof(cmd->args[1]), "%s", name);
		snprintf(cmd->args[2], sizeof(cmd->args[2]), "%d", ms);
		cmd->argc = 3;
		return 0;
	}
	if (strcmp(cmd->action, "screenshot_chord") == 0) {
		double ms_d = 120.0;
		int ms = 120;
		if (at_json_get_num(json, "ms", &ms_d) && !at_int_range_ok(ms_d, 40, 300, &ms)) return -1;
		snprintf(cmd->args[0], sizeof(cmd->args[0]), "%d", ms);
		cmd->argc = 1;
		return 0;
	}
	return -1;
}

static int
at_cmp_u64(const void *a, const void *b)
{
	uint64_t va = *(const uint64_t *)a;
	uint64_t vb = *(const uint64_t *)b;
	return (va > vb) - (va < vb);
}

static int
at_cmp_dbl(const void *a, const void *b)
{
	double va = *(const double *)a;
	double vb = *(const double *)b;
	return (va > vb) - (va < vb);
}

static uint64_t
at_ticks_to_us(uint64_t ticks, uint32_t numer, uint32_t denom)
{
	if (denom == 0) return 0;
	return ((ticks / denom) * numer + ((ticks % denom) * numer) / denom) / 1000ULL;
}

static void
at_compute_fb_meter_stats(const struct at_frame_meter_v1 *m, uint32_t numer, uint32_t denom,
                          struct at_frame_stats *out)
{
	memset(out, 0, sizeof(*out));
	if (!m || m->version != 1u || denom == 0) return;

	uint64_t ts[AT_FUXI_METER_SLOTS];
	uint32_t n = 0;
	for (uint32_t i = 0; i < AT_FUXI_METER_SLOTS; i++) {
		if (m->done[i] != 0) {
			ts[n++] = at_ticks_to_us(m->done[i], numer, denom);
		}
	}
	if (n == 0) return;
	qsort(ts, n, sizeof(uint64_t), at_cmp_u64);

	/* Deduplicate identical timestamps */
	uint32_t u = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (u == 0 || ts[i] > out->sorted_us[u - 1]) {
			out->sorted_us[u++] = ts[i];
		}
	}
	out->sample_count = u;
	if (u < 2) {
		out->valid = true;
		return;
	}

	double dt[AT_FUXI_METER_SLOTS];
	uint32_t m_dt = 0;
	double span_ms = 0.0;
	for (uint32_t i = 1; i < u; i++) {
		double d = (double)(out->sorted_us[i] - out->sorted_us[i - 1]) / 1000.0;
		if (d <= 0.1 || d > 5000.0) continue;
		dt[m_dt++] = d;
		span_ms += d;
		if (d > 16.7) out->jank_16ms_cnt++;
		if (d > 33.4) out->jank_33ms_cnt++;
	}
	out->interval_count = m_dt;
	out->valid = true;
	if (m_dt == 0 || span_ms <= 0.0) return;

	qsort(dt, m_dt, sizeof(double), at_cmp_dbl);
	out->fps = (1000.0 * (double)m_dt) / span_ms;
	out->p50_ms = dt[(size_t)((m_dt - 1u) * 50u / 100u)];
	out->p95_ms = dt[(size_t)((m_dt - 1u) * 95u / 100u)];
	out->p99_ms = dt[(size_t)((m_dt - 1u) * 99u / 100u)];
	out->max_ms = dt[m_dt - 1u];
}

static bool
at_launch_ack(bool posted, int sb_result)
{
    return posted && sb_result == 1;
}

static size_t
at_format_meter_header(char *out, size_t cap, const char *key,
                       const struct at_frame_meter_v1 *fm, uint32_t numer, uint32_t denom,
                       uint64_t uptime_ms)
{
    struct at_frame_stats fs;
    if (!out || !cap) return 0;
    out[0] = 0;
    if (!fm || !numer || !denom || fm->version != 1) return 0;
    at_compute_fb_meter_stats(fm, numer, denom, &fs);
    if (!fs.valid || fs.sample_count != (fm->frames < AT_FUXI_METER_SLOTS ? fm->frames : AT_FUXI_METER_SLOTS)) return 0;
    int n = snprintf(out, cap, "%s: %llu;%llu;%u;", key, (unsigned long long)uptime_ms,
                     (unsigned long long)fm->frames, fs.sample_count);
    if (n < 0 || (size_t)n >= cap) goto short_buf;
    size_t pos = (size_t)n;
    for (unsigned i = 0; i < fs.sample_count; i++) {
        n = snprintf(out + pos, cap - pos, "%s%llu", i ? "," : "", (unsigned long long)fs.sorted_us[i]);
        if (n < 0 || (size_t)n >= cap - pos) goto short_buf;
        pos += (size_t)n;
    }
    if (cap - pos < 3) goto short_buf;
    memcpy(out + pos, "\r\n", 3);
    return pos + 2;
short_buf:
    out[0] = 0;
    return 0;
}

static void
at_json_escape(const char *src, char *dst, size_t cap)
{
	if (!dst || cap == 0) return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)src; *p && o + 2 < cap; p++) {
		if (*p == '"' || *p == '\\') {
			if (o + 3 >= cap) break;
			dst[o++] = '\\';
			dst[o++] = (char)*p;
		} else if (*p >= 0x20 && *p < 0x7f) {
			dst[o++] = (char)*p;
		} else {
			dst[o++] = ' ';
		}
	}
	dst[o] = '\0';
}

static void
at_decide_return5(bool sysctl_exists, int *out_status, const char **out_status_text, const char **out_json)
{
	if (sysctl_exists) {
		*out_status = 200;
		*out_status_text = "OK";
		*out_json = "{\"ok\":true,\"method\":\"sysctl\",\"sysctl\":\"kern.hakios.orderly_return\",\"scheduled\":true,\"delay_ms\":200}\n";
	} else {
		*out_status = 501;
		*out_status_text = "Not Implemented";
		*out_json = "{\"ok\":false,\"err\":\"orderly_return_sysctl_unavailable\"}\n";
	}
}

static void
at_screenshot_err_payload(int mrc, bool snap_supported, int *out_status, const char **out_status_text,
                          char *out_json, size_t cap)
{
	if (mrc == -EBUSY) {
		*out_status = 409;
		*out_status_text = "Conflict";
		snprintf(out_json, cap, "{\"ok\":false,\"err\":\"mirror_busy_recording\"}\n");
	} else if (mrc == -ETIMEDOUT) {
		*out_status = 503;
		*out_status_text = "Service Unavailable";
		snprintf(out_json, cap,
		    "{\"ok\":false,\"err\":\"mirror_idle_timeout\",\"fb_rec_snap_supported\":%s}\n",
		    snap_supported ? "true" : "false");
	} else {
		*out_status = 503;
		*out_status_text = "Service Unavailable";
		snprintf(out_json, cap, "{\"ok\":false,\"err\":\"capture_failed\",\"rc\":%d}\n", mrc);
	}
}

/* ============================================================================
 * iOS Daemon Implementation (Darwin / arm64-apple-ios16.5)
 * ============================================================================ */
#ifndef HAKIOS_AUTOTESTD_UNITTEST

#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/mach_time.h>
#include <netinet/in.h>
#include <notify.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>
#include "hakios.input.h"

#include "fuxi_screenshot_pixels.h"

extern char **environ;

typedef CFStringRef (*at_sbs_copy_frontmost_fn)(void);
typedef int (*at_proc_pid_rusage_fn)(int, int, rusage_info_t *);

static at_sbs_copy_frontmost_fn g_sbs_frontmost = NULL;
static at_proc_pid_rusage_fn    g_proc_rusage   = NULL;
static mach_timebase_info_data_t g_tb;
static volatile sig_atomic_t    g_stop = 0;
static int                      g_orient_tok = NOTIFY_TOKEN_INVALID;

static void
at_sig_handler(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void
at_lazy_init_apis(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		mach_timebase_info(&g_tb);
		if (g_tb.denom == 0) {
			g_tb.numer = 1;
			g_tb.denom = 1;
		}
		void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices",
		                   RTLD_LAZY | RTLD_LOCAL);
		if (sbs) {
			g_sbs_frontmost = (at_sbs_copy_frontmost_fn)dlsym(sbs, "SBSCopyFrontmostApplicationDisplayIdentifier");
		}
		void *libproc = dlopen("/usr/lib/libproc.dylib", RTLD_LAZY | RTLD_LOCAL);
		if (libproc) {
			g_proc_rusage = (at_proc_pid_rusage_fn)dlsym(libproc, "proc_pid_rusage");
		}
		(void)notify_register_check("com.hakios.display.orientation", &g_orient_tok);
	});
}

static uint64_t
at_now_ms(void)
{
	return at_ticks_to_us(mach_absolute_time(), g_tb.numer, g_tb.denom) / 1000ULL;
}

static uint64_t
at_read_orient(void)
{
	if (g_orient_tok == NOTIFY_TOKEN_INVALID) return 1;
	uint64_t st = 0;
	if (notify_get_state(g_orient_tok, &st) == NOTIFY_STATUS_OK && st >= 1 && st <= 4) {
		return st;
	}
	return 1;
}

static bool
at_sysctl_int(const char *name, int *out)
{
	int v = 0;
	size_t sz = sizeof(v);
	if (sysctlbyname(name, &v, &sz, NULL, 0) == 0 && sz == sizeof(v)) {
		*out = v;
		return true;
	}
	return false;
}

static bool
at_sysctl_write_int(const char *name, int val)
{
	return sysctlbyname(name, NULL, NULL, &val, sizeof(val)) == 0;
}

static bool
at_sysctl_exists(const char *name)
{
	int mib[8];
	size_t mlen = sizeof(mib) / sizeof(mib[0]);
	return sysctlnametomib(name, mib, &mlen) == 0;
}

static bool
at_sysctl_str(const char *name, char *out, size_t cap)
{
	if (!out || cap == 0) return false;
	size_t sz = cap - 1u;
	if (sysctlbyname(name, out, &sz, NULL, 0) == 0) {
		if (sz >= cap) sz = cap - 1u;
		out[sz] = '\0';
		return true;
	}
	out[0] = '\0';
	return false;
}

static void
at_get_frontmost(char *out, size_t cap)
{
	out[0] = '\0';
	if (!g_sbs_frontmost) return;
	CFStringRef s = g_sbs_frontmost();
	if (!s) return;
	if (!CFStringGetCString(s, out, (CFIndex)cap, kCFStringEncodingUTF8)) {
		out[0] = '\0';
	}
	CFRelease(s);
}

static int
at_find_pid_by_comm(const char *comm)
{
	if (!comm || !comm[0]) return -1;
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t sz = 0;
	if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0 || sz > 16u * 1024u * 1024u) {
		return -1;
	}
	sz += 32u * sizeof(struct kinfo_proc);
	struct kinfo_proc *rows = (struct kinfo_proc *)malloc(sz);
	if (!rows) return -1;
	int pid = -1;
	if (sysctl(mib, 4, rows, &sz, NULL, 0) == 0 && sz >= sizeof(*rows)) {
		size_t cnt = sz / sizeof(*rows);
		for (size_t i = 0; i < cnt; i++) {
			if (strncmp(rows[i].kp_proc.p_comm, comm, sizeof(rows[i].kp_proc.p_comm)) == 0) {
				pid = rows[i].kp_proc.p_pid;
				break;
			}
		}
	}
	free(rows);
	return pid;
}

static const char *
at_bundle_to_comm(const char *bid)
{
	if (!bid || !bid[0]) return "SpringBoard";
	if (strcmp(bid, "com.apple.Preferences") == 0) return "Preferences";
	if (strcmp(bid, "com.apple.AppStore") == 0) return "AppStore";
	if (strcmp(bid, "com.apple.mobilesafari") == 0) return "MobileSafari";
	if (strcmp(bid, "com.apple.mobileslideshow") == 0) return "MobileSlideShow";
	if (strcmp(bid, "tv.danmaku.bilianime") == 0) return "bili-universal";
	if (strcmp(bid, "com.kiloo.subwaysurfers") == 0) return "SubwaySurf";
	if (strcmp(bid, "com.tencent.smoba") == 0) return "smoba";
	if (strcmp(bid, "com.tencent.mqq") == 0) return "QQ";
	if (strcmp(bid, "com.ss.iphone.ugc.Aweme") == 0) return "Aweme";
	const char *dot = strrchr(bid, '.');
	return (dot && dot[1]) ? (dot + 1) : bid;
}

static bool
at_read_pid_usage(int pid, double *cpu_ms, double *mem_mb)
{
	*cpu_ms = 0.0;
	*mem_mb = 0.0;
	if (pid <= 0 || !g_proc_rusage) return false;
	struct rusage_info_v2 ri;
	memset(&ri, 0, sizeof(ri));
	if (g_proc_rusage(pid, RUSAGE_INFO_V2, (rusage_info_t *)(void *)&ri) != 0) {
		return false;
	}
	uint64_t total_ticks = ri.ri_user_time + ri.ri_system_time;
	*cpu_ms = (double)at_ticks_to_us(total_ticks, g_tb.numer, g_tb.denom) / 1000.0;
	*mem_mb = (double)ri.ri_phys_footprint / (1024.0 * 1024.0);
	return true;
}

static ssize_t
at_send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(fd, p + sent, len - sent, 0);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (n == 0) return -1;
		sent += (size_t)n;
	}
	return (ssize_t)sent;
}

static void
at_send_json(int fd, int status, const char *status_text, const char *json)
{
	char hdr[512];
	size_t blen = strlen(json);
	int hn = snprintf(hdr, sizeof(hdr),
	    "HTTP/1.1 %d %s\r\n"
	    "Content-Type: application/json\r\n"
	    "Content-Length: %zu\r\n"
	    "Connection: close\r\n"
	    "\r\n",
	    status, status_text, blen);
	if (hn > 0) {
		(void)at_send_all(fd, hdr, (size_t)hn);
		(void)at_send_all(fd, json, blen);
	}
}

static int
at_spawn_rwtouch(char *const argv[])
{
	pid_t child = -1;
	int rc = posix_spawn(&child, "/redwood/bin/rwtouch", NULL, NULL, argv, environ);
	if (rc != 0) return -rc;
	int status = 0;
	for (int waited = 0; waited < 2000; waited++) {
		pid_t r = waitpid(child, &status, WNOHANG);
		if (r == child) {
			return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		}
		if (r < 0 && errno != EINTR) return -1;
		usleep(10000);
	}
	(void)kill(child, SIGKILL);
	(void)waitpid(child, &status, 0);
	return -ETIMEDOUT;
}

/* ---- Endpoint 1: GET /health ---- */
static void
at_handle_health(int fd)
{
	char ver[128] = "", front[160] = "", ver_esc[256], front_esc[256];
	(void)at_sysctl_str("kern.hakios.version", ver, sizeof(ver));
	at_get_frontmost(front, sizeof(front));
	at_json_escape(ver, ver_esc, sizeof(ver_esc));
	at_json_escape(front, front_esc, sizeof(front_esc));

	int sensors_online = 0;
	if (!at_sysctl_int("kern.hakios.sensors_online", &sensors_online)) {
		sensors_online = 0;
	}
	struct at_frame_meter_v1 fm;
	size_t fmsz = sizeof(fm);
	int fmtr_ok = (sysctlbyname("kern.hakios.fb_meter", &fm, &fmsz, NULL, 0) == 0 && fmsz == sizeof(fm)) ? 1 : 0;
	int or_ok = at_sysctl_exists("kern.hakios.orderly_return") ? 1 : 0;
	int snap_ok = at_sysctl_exists("kern.hakios.fb_rec_snap") ? 1 : 0;

	char out[1024];
	snprintf(out, sizeof(out),
	    "{\"ok\":true,\"daemon\":\"hakios_autotestd\",\"version\":\"%s\",\"frontmost\":\"%s\","
	    "\"orient\":%llu,\"uptime_ms\":%llu,\"sensors_online\":%d,\"fmtr_enabled\":%d,"
	    "\"orderly_return_available\":%d,\"fb_rec_snap_available\":%d}\n",
	    ver_esc, front_esc, (unsigned long long)at_read_orient(),
	    (unsigned long long)at_now_ms(), sensors_online, fmtr_ok, or_ok, snap_ok);
	at_send_json(fd, 200, "OK", out);
}

/* ---- Endpoint 2: GET /metrics ---- */
static void
at_handle_metrics(int fd)
{
	struct at_frame_meter_v1 fm;
	memset(&fm, 0, sizeof(fm));
	size_t fmsz = sizeof(fm);
	bool fm_ok = (sysctlbyname("kern.hakios.fb_meter", &fm, &fmsz, NULL, 0) == 0 && fmsz == sizeof(fm));
	struct at_frame_stats fs;
	at_compute_fb_meter_stats(fm_ok ? &fm : NULL, g_tb.numer, g_tb.denom, &fs);

	int thermal_max_mc = -1, thermal_gpu_mc = -1;
	int gpu_freq_mhz = -1, gpu_dvfs_scales = -1;
	int cpu_freq_mhz = -1, cpu_gov_scales = -1, ddr_vote_cur = -1;
	int batt_mv = -1, batt_ma = 0, batt_soc = -1, batt_temp_c = -1, brightness = -1;
	char hottest[64] = "", hottest_esc[128] = "";

	(void)at_sysctl_int("kern.hakios.thermal_max_mc", &thermal_max_mc);
	(void)at_sysctl_int("kern.hakios.thermal_gpu_mc", &thermal_gpu_mc);
	(void)at_sysctl_str("kern.hakios.thermal_hottest", hottest, sizeof(hottest));
	at_json_escape(hottest, hottest_esc, sizeof(hottest_esc));
	(void)at_sysctl_int("kern.hakios.gpu_freq_mhz", &gpu_freq_mhz);
	(void)at_sysctl_int("kern.hakios.gpu_dvfs_scales", &gpu_dvfs_scales);
	(void)at_sysctl_int("kern.hakios.cpu_freq_mhz", &cpu_freq_mhz);
	(void)at_sysctl_int("kern.hakios.cpu_gov_scales", &cpu_gov_scales);
	(void)at_sysctl_int("kern.hakios.ddr_vote_cur", &ddr_vote_cur);
	(void)at_sysctl_int("kern.hakios.battery_voltage_mv", &batt_mv);
	(void)at_sysctl_int("kern.hakios.battery_current_ma", &batt_ma);
	(void)at_sysctl_int("kern.hakios.battery_soc", &batt_soc);
	(void)at_sysctl_int("kern.hakios.battery_temperature_c", &batt_temp_c);
	(void)at_sysctl_int("kern.hakios.fuxi_brightness", &brightness);

	double free_mb = -1.0, wired_mb = -1.0, comp_mb = -1.0;
	vm_statistics64_data_t vmst;
	mach_msg_type_number_t vmcnt = HOST_VM_INFO64_COUNT;
	if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vmst, &vmcnt) == KERN_SUCCESS) {
		double ps = (double)vm_page_size / (1024.0 * 1024.0);
		free_mb  = (double)(vmst.free_count + vmst.speculative_count) * ps;
		wired_mb = (double)vmst.wire_count * ps;
		comp_mb  = (double)vmst.compressor_page_count * ps;
	}

	char front[160] = "", front_esc[256] = "";
	at_get_frontmost(front, sizeof(front));
	at_json_escape(front, front_esc, sizeof(front_esc));

	int bb_pid = at_find_pid_by_comm("backboardd");
	double bb_cpu_ms = 0.0, bb_mem_mb = 0.0;
	(void)at_read_pid_usage(bb_pid, &bb_cpu_ms, &bb_mem_mb);

	int front_pid = at_find_pid_by_comm(at_bundle_to_comm(front));
	double front_cpu_ms = 0.0, front_mem_mb = 0.0;
	(void)at_read_pid_usage(front_pid, &front_cpu_ms, &front_mem_mb);

	size_t cap = 8192;
	char *buf = (char *)malloc(cap);
	if (!buf) {
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"oom\"}\n");
		return;
	}
	int n = snprintf(buf, cap,
	    "{\"ok\":true,\"uptime_ms\":%llu,\"orient\":%llu,\"frontmost\":\"%s\","
	    "\"fmtr_ok\":%s,\"fb_frames\":%llu,\"fb_contacts\":%llu,\"fb_dark\":%u,"
	    "\"fb_vsync\":%llu,\"fb_quiet\":%llu,"
	    "\"fps\":%.2f,\"p50_ms\":%.2f,\"p95_ms\":%.2f,\"p99_ms\":%.2f,\"max_ms\":%.2f,"
	    "\"jank_16ms_cnt\":%u,\"jank_33ms_cnt\":%u,\"sample_count\":%u,"
	    "\"thermal_max_mc\":%d,\"thermal_gpu_mc\":%d,\"thermal_hottest\":\"%s\","
	    "\"gpu_freq_mhz\":%d,\"gpu_dvfs_scales\":%d,"
	    "\"cpu_freq_mhz\":%d,\"cpu_gov_scales\":%d,\"ddr_vote_cur\":%d,"
	    "\"batt_mv\":%d,\"batt_ma\":%d,\"batt_soc\":%d,\"batt_temp_c\":%d,\"brightness\":%d,"
	    "\"free_mem_mb\":%.1f,\"wired_mem_mb\":%.1f,\"compressed_mem_mb\":%.1f,"
	    "\"backboardd_pid\":%d,\"backboardd_cpu_ms\":%.2f,\"backboardd_mem_mb\":%.1f,"
	    "\"front_pid\":%d,\"front_cpu_ms\":%.2f,\"front_mem_mb\":%.1f,\"done_us\":[",
	    (unsigned long long)at_now_ms(), (unsigned long long)at_read_orient(), front_esc,
	    fm_ok ? "true" : "false",
	    (unsigned long long)fm.frames, (unsigned long long)fm.contacts, (unsigned)fm.dark,
	    (unsigned long long)fm.vsync_completed, (unsigned long long)fm.quiet_completed,
	    fs.fps, fs.p50_ms, fs.p95_ms, fs.p99_ms, fs.max_ms,
	    fs.jank_16ms_cnt, fs.jank_33ms_cnt, fs.sample_count,
	    thermal_max_mc, thermal_gpu_mc, hottest_esc,
	    gpu_freq_mhz, gpu_dvfs_scales,
	    cpu_freq_mhz, cpu_gov_scales, ddr_vote_cur,
	    batt_mv, batt_ma, batt_soc, batt_temp_c, brightness,
	    free_mb, wired_mb, comp_mb,
	    bb_pid, bb_cpu_ms, bb_mem_mb,
	    front_pid, front_cpu_ms, front_mem_mb);

	size_t off = (n > 0 && (size_t)n < cap) ? (size_t)n : cap - 1u;
	for (uint32_t i = 0; i < fs.sample_count && off + 32 < cap; i++) {
		int k = snprintf(buf + off, cap - off, "%s%llu", i ? "," : "", (unsigned long long)fs.sorted_us[i]);
		if (k > 0) off += (size_t)k;
	}
	if (off + 4 < cap) {
		memcpy(buf + off, "]}\n", 4);
	} else {
		memcpy(buf + cap - 4, "]}\n", 4);
	}
	at_send_json(fd, 200, "OK", buf);
	free(buf);
}

/* ---- Endpoint 3: POST /launch?bundle=<bid> ---- */
static void
at_handle_launch(int fd, const struct at_http_req *req)
{
	char bid[128] = "";
	if (!at_query_get(req->query, "bundle", bid, sizeof(bid)) || !at_bundle_valid(bid)) {
		at_send_json(fd, 400, "Bad Request", "{\"ok\":false,\"err\":\"invalid_bundle\"}\n");
		return;
	}
	if (strcmp(bid, "home") == 0) {
		char *argv[] = { "/redwood/bin/rwtouch", "button", "home", NULL };
		int rc = at_spawn_rwtouch(argv);
		char out[256];
		snprintf(out, sizeof(out), "{\"ok\":%s,\"bundle\":\"home\",\"rc\":%d}\n",
		         rc == 0 ? "true" : "false", rc);
		at_send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "OK" : "Internal Server Error", out);
		return;
	}

	(void)unlink("/private/var/tmp/hakios_open_result.txt");
	int bfd = open("/private/var/tmp/hakios_open_bundle.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (bfd < 0) {
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"open_bundle_file_failed\"}\n");
		return;
	}
	(void)fchmod(bfd, 0644);
	char line[132];
	int ln = snprintf(line, sizeof(line), "%s\n", bid);
	bool wr_ok = (ln > 0 && write(bfd, line, (size_t)ln) == (ssize_t)ln);
	close(bfd);
	if (!wr_ok) {
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"write_bundle_failed\"}\n");
		return;
	}

	uint32_t nst = notify_post("com.hakios.open-app");
	int sb_res = -1;
	for (int i = 0; i < 30; i++) {
		int rfd = open("/private/var/tmp/hakios_open_result.txt", O_RDONLY);
		if (rfd >= 0) {
			char rb[8] = "";
			ssize_t rn = read(rfd, rb, sizeof(rb) - 1u);
			close(rfd);
			if (rn > 0) {
				sb_res = (rb[0] == '1') ? 1 : 0;
				break;
			}
		}
		usleep(40000);
	}
	char front[160] = "", front_esc[256] = "";
	at_get_frontmost(front, sizeof(front));
	at_json_escape(front, front_esc, sizeof(front_esc));

	char out[512];
	snprintf(out, sizeof(out),
	    "{\"ok\":%s,\"bundle\":\"%s\",\"notify_rc\":%u,\"sb_result\":%d,\"frontmost\":\"%s\"}\n",
	    at_launch_ack(nst == NOTIFY_STATUS_OK, sb_res) ? "true" : "false",
	    bid, (unsigned)nst, sb_res, front_esc);
	at_send_json(fd, 200, "OK", out);
}

static int
at_write_touch_rec(int tfd, uint32_t type, uint32_t finger)
{
	struct hakios_touch rec;
	memset(&rec, 0, sizeof(rec));
	rec.type = type;
	rec.finger = finger;
	ssize_t n;
	do {
		n = write(tfd, &rec, sizeof(rec));
	} while (n < 0 && errno == EINTR);
	return (n == (ssize_t)sizeof(rec)) ? 0 : -1;
}

/* ---- Endpoint 4: POST /touch ---- */
static void
at_handle_touch(int fd, const struct at_http_req *req)
{
	struct at_touch_cmd cmd;
	if (at_parse_touch_json(req->body, &cmd) != 0) {
		at_send_json(fd, 400, "Bad Request", "{\"ok\":false,\"err\":\"invalid_touch_json\"}\n");
		return;
	}
	if (strcmp(cmd.action, "screenshot_chord") == 0) {
		int ms = atoi(cmd.args[0]);
		if (ms < 40) ms = 40;
		if (ms > 300) ms = 300;
		int tfd = open(HAKIOS_TOUCH_DEVICE, O_WRONLY);
		int rc = -1;
		if (tfd >= 0) {
			/* r867 S4 (#1310): 严格先按 VOLUME_UP 再按 LOCK，先放 LOCK 再放 VOLUME_UP，零误锁屏触发真系统截屏 */
			int r0 = at_write_touch_rec(tfd, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_VOLUME_UP);
			usleep(15000);
			int r1 = at_write_touch_rec(tfd, HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK);
			usleep((useconds_t)ms * 1000u);
			int r2 = at_write_touch_rec(tfd, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK);
			usleep(15000);
			int r3 = at_write_touch_rec(tfd, HAKIOS_BUTTON_UP, HAKIOS_BUTTON_VOLUME_UP);
			close(tfd);
			rc = (r0 == 0 && r1 == 0 && r2 == 0 && r3 == 0) ? 0 : -1;
		}
		char out[256];
		snprintf(out, sizeof(out), "{\"ok\":%s,\"action\":\"screenshot_chord\",\"ms\":%d,\"rc\":%d}\n",
		         rc == 0 ? "true" : "false", ms, rc);
		at_send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "OK" : "Internal Server Error", out);
		return;
	}
	char *argv[AT_MAX_TOUCH_ARGV + 2];
	argv[0] = "/redwood/bin/rwtouch";
	for (int i = 0; i < cmd.argc; i++) {
		argv[i + 1] = cmd.args[i];
	}
	argv[cmd.argc + 1] = NULL;

	int rc = at_spawn_rwtouch(argv);
	char out[256];
	snprintf(out, sizeof(out), "{\"ok\":%s,\"action\":\"%s\",\"rc\":%d}\n",
	         rc == 0 ? "true" : "false", cmd.action, rc);
	at_send_json(fd, rc == 0 ? 200 : 500, rc == 0 ? "OK" : "Internal Server Error", out);
}

/* ---- Endpoint 5: POST /return5 ---- */
static void
at_handle_return5(int fd)
{
	bool has_sysctl = at_sysctl_exists("kern.hakios.orderly_return");
	int status = 501;
	const char *stext = "Not Implemented";
	const char *body = NULL;
	at_decide_return5(has_sysctl, &status, &stext, &body);
	at_send_json(fd, status, stext, body);
	if (!has_sysctl) {
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(200LL * NSEC_PER_MSEC)),
	               dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		(void)at_sysctl_write_int("kern.hakios.orderly_return", 1);
	});
}

/* ---- Endpoint 6: GET /screenshot ---- */
static bool
at_try_capture_fb_surface(uint8_t **out_bgra, size_t *out_w, size_t *out_h, size_t *out_bpr, uint64_t *out_orient)
{
	int sid = 0;
	if (!at_sysctl_int("kern.hakios.fb_surface", &sid) || sid <= 0) return false;
	IOSurfaceRef surf = IOSurfaceLookup((IOSurfaceID)sid);
	if (!surf) return false;
	if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != KERN_SUCCESS) {
		CFRelease(surf);
		return false;
	}
	const void *base = IOSurfaceGetBaseAddress(surf);
	struct hk_ss_layout lay;
	bool ok = hk_ss_layout(base,
	                       IOSurfaceGetWidth(surf),
	                       IOSurfaceGetHeight(surf),
	                       IOSurfaceGetBytesPerRow(surf),
	                       IOSurfaceGetAllocSize(surf),
	                       IOSurfaceGetPlaneCount(surf),
	                       IOSurfaceGetBytesPerElement(surf),
	                       IOSurfaceGetPixelFormat(surf),
	                       &lay);
	uint8_t *copy = NULL;
	uint64_t orient = 1;
	if (ok) {
		copy = (uint8_t *)malloc(lay.output_bytes);
		if (copy) {
			orient = at_read_orient();
			hk_ss_copy_visible(copy, base, &lay);
		} else {
			ok = false;
		}
	}
	(void)IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
	CFRelease(surf);
	if (!ok) {
		free(copy);
		return false;
	}
	*out_bgra = copy;
	*out_w = lay.w;
	*out_h = lay.h;
	*out_bpr = lay.output_row;
	*out_orient = orient;
	return true;
}

/*
 * Transient 1-frame capture via kern.hakios.fb_rec_sid0/sid1 (1080x2400 BGRA bpr=4352).
 * Uses optional root-only kern.hakios.fb_rec_snap for instant zero-perturbation capture on static HKDP screens.
 * Always unarms sid0/sid1 -> 0 before returning, restoring zero-overhead Direct/DualPipe scanout.
 */
static int
at_try_capture_mirror_1frame(uint8_t **out_bgra, size_t *out_w, size_t *out_h, size_t *out_bpr,
                             uint64_t *out_orient, bool *out_snap_supported, bool *out_snap_used)
{
	const char *sidkeys[2] = { "kern.hakios.fb_rec_sid0", "kern.hakios.fb_rec_sid1" };
	*out_snap_supported = false;
	*out_snap_used = false;
	int cur0 = 0, cur1 = 0, seq0 = 0;
	if (!at_sysctl_int(sidkeys[0], &cur0) || !at_sysctl_int(sidkeys[1], &cur1)) {
		return -ENODEV;
	}
	if (cur0 != 0 || cur1 != 0) {
		return -EBUSY; /* replayd or another consumer is actively recording */
	}
	if (!at_sysctl_int("kern.hakios.fb_rec_seq", &seq0)) {
		return -ENODEV;
	}

	const size_t W = 1080u, H = 2400u, BPR = 4352u;
	IOSurfaceRef slots[2] = { NULL, NULL };
	int ids[2] = { 0, 0 };
	int armed = 0;
	int rc = -ETIMEDOUT;
	uint8_t *copy = NULL;
	uint64_t orient = 1;

	@autoreleasepool {
		NSDictionary *props = @{
			(id)kIOSurfaceWidth: @(W),
			(id)kIOSurfaceHeight: @(H),
			(id)kIOSurfaceBytesPerElement: @4,
			(id)kIOSurfaceBytesPerRow: @(BPR),
			(id)kIOSurfaceAllocSize: @(BPR * H),
			(id)kIOSurfacePixelFormat: @(0x42475241u),
			(__bridge id)CFSTR("IOSurfaceIsGlobal"): @YES,
		};
		for (int i = 0; i < 2; i++) {
			slots[i] = IOSurfaceCreate((CFDictionaryRef)props);
			if (!slots[i]) { rc = -ENOMEM; goto cleanup; }
			ids[i] = (int)IOSurfaceGetID(slots[i]);
			if (ids[i] <= 0) { rc = -EINVAL; goto cleanup; }
		}
		if (ids[0] == ids[1]) { rc = -EINVAL; goto cleanup; }

		for (int i = 0; i < 2; i++) {
			if (!at_sysctl_write_int(sidkeys[i], ids[i])) {
				rc = -EIO;
				goto cleanup;
			}
			armed++;
		}

		bool snap_avail = at_sysctl_exists("kern.hakios.fb_rec_snap");
		*out_snap_supported = snap_avail;
		bool snap_ok = false;
		int snap_tries = 0;
		if (snap_avail) {
			snap_tries = 1;
			if (at_sysctl_write_int("kern.hakios.fb_rec_snap", 1)) {
				snap_ok = true;
				*out_snap_used = true;
			}
		}

		/* Poll up to 800 ms for 1 composed frame (retries fb_rec_snap up to 2x on transient EAGAIN) */
		uint64_t t0 = at_now_ms();
		while (at_now_ms() - t0 < 800ULL) {
			int seq = 0, front = 0;
			if (at_sysctl_int("kern.hakios.fb_rec_seq", &seq) && seq != seq0 &&
			    at_sysctl_int("kern.hakios.fb_rec_front", &front) && (unsigned)front < 2u) {
				IOSurfaceRef s = slots[front];
				if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS) {
					const void *base = IOSurfaceGetBaseAddress(s);
					size_t stride = IOSurfaceGetBytesPerRow(s);
					size_t alloc_sz = IOSurfaceGetAllocSize(s);
					if (base && stride >= W * 4u && alloc_sz >= stride * H) {
						copy = (uint8_t *)malloc(BPR * H);
						if (copy) {
							orient = at_read_orient();
							for (size_t y = 0; y < H; y++) {
								memcpy(copy + y * BPR, (const uint8_t *)base + y * stride, W * 4u);
								if (BPR > W * 4u) {
									memset(copy + y * BPR + W * 4u, 0, BPR - W * 4u);
								}
							}
							rc = 0;
						} else {
							rc = -ENOMEM;
						}
					}
					(void)IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
				}
				break;
			}
			if (snap_avail && !snap_ok && snap_tries < 3 && (at_now_ms() - t0) >= (uint64_t)(snap_tries * 60)) {
				snap_tries++;
				if (at_sysctl_write_int("kern.hakios.fb_rec_snap", 1)) {
					snap_ok = true;
					*out_snap_used = true;
				}
			}
			usleep(5000);
		}
	}

cleanup:
	for (int i = 0; i < armed; i++) {
		int live = 0;
		if (at_sysctl_int(sidkeys[i], &live) && live == ids[i]) {
			(void)at_sysctl_write_int(sidkeys[i], 0);
		}
	}
	for (int i = 0; i < 2; i++) {
		if (slots[i]) CFRelease(slots[i]);
	}
	if (rc == 0 && copy) {
		*out_bgra = copy;
		*out_w = W;
		*out_h = H;
		*out_bpr = BPR;
		*out_orient = orient;
		return 0;
	}
	free(copy);
	return rc;
}

static void
at_snap_meter_header(char *out, size_t cap, const char *key)
{
    struct at_frame_meter_v1 fm;
    size_t sz = sizeof(fm);
    out[0] = 0;
    if (sysctlbyname("kern.hakios.fb_meter", &fm, &sz, NULL, 0) == 0 && sz == sizeof(fm)) {
        (void)at_format_meter_header(out, cap, key, &fm, g_tb.numer, g_tb.denom, at_now_ms());
    }
}

#include "cc-stroke.inc"

static bool
at_cc_exclusive(void)
{
	struct at_frame_meter_v1 fm;
	size_t sz = sizeof(fm);
	int slot0 = -1, slot1 = -1;
	return sysctlbyname("kern.hakios.fb_meter", &fm, &sz, NULL, 0) == 0 && sz == sizeof(fm) &&
	    !fm.dark && fm.contacts == 0 && at_sysctl_int("kern.hakios.fb_rec_sid0", &slot0) &&
	    at_sysctl_int("kern.hakios.fb_rec_sid1", &slot1) && slot0 == 0 && slot1 == 0;
}

static void
at_handle_screenshot(int fd, const struct at_http_req *req, unsigned cc_expected)
{
	char mode[24] = "", cc_header[192] = "";
	char ring_before[3072], ring_pixels[3072], ring_encoded[3072];
	struct cc_stroke stroke = { .input = -1 };
	(void)at_query_get(req->query, "mode", mode, sizeof(mode));
	bool force_mirror = cc_expected || strcmp(mode, "mirror") == 0;
	if (force_mirror) (void)notify_post("com.hakios.diag.cc.observe");
	if (cc_expected && (!at_cc_exclusive() || !cc_begin(&stroke, cc_expected))) {
		at_send_json(fd, 409, "Conflict", "{\"ok\":false,\"err\":\"cc_stroke_not_ready\"}\n");
		return;
	}
	at_snap_meter_header(ring_before, sizeof(ring_before), "X-Fuxi-Fm-Before");

	uint8_t *bgra = NULL;
	size_t w = 0, h = 0, bpr = 0;
	uint64_t orient = 1;
	const char *source = "fb_surface";

	bool got = false;
	if (!force_mirror) {
		got = at_try_capture_fb_surface(&bgra, &w, &h, &bpr, &orient);
	}
	if (!got) {
		bool snap_supported = false, snap_used = false;
		int mrc = at_try_capture_mirror_1frame(&bgra, &w, &h, &bpr, &orient, &snap_supported, &snap_used);
		if (mrc == 0) {
			got = true;
			source = snap_used ? "fb_rec_snap" : "fb_rec";
		} else {
			if (stroke.input >= 0) (void)cc_release(&stroke);
			int est = 503;
			const char *etxt = "Service Unavailable";
			char errbuf[256];
			at_screenshot_err_payload(mrc, snap_supported, &est, &etxt, errbuf, sizeof(errbuf));
			at_send_json(fd, est, etxt, errbuf);
			return;
		}
	}

	at_snap_meter_header(ring_pixels, sizeof(ring_pixels), "X-Fuxi-Fm-Pixels");
	if (cc_expected) {
		stroke.acquired = at_now_ms();
		bool moved = at_cc_exclusive() && cc_slide(&stroke, 760);
		bool released = cc_release(&stroke);
		if (!moved || !released || !ring_pixels[0] || strcmp(source, "fb_rec_snap") ||
		    !(stroke.down < stroke.held && stroke.held < stroke.acquired && stroke.acquired < stroke.up)) {
			free(bgra);
			at_send_json(fd, 409, "Conflict", "{\"ok\":false,\"err\":\"cc_stroke_unusable\"}\n");
			return;
		}
		(void)snprintf(cc_header, sizeof(cc_header), "X-Fuxi-CC-Stroke: %u;%llu;%llu;%llu;%llu\r\n",
		    stroke.orientation, (unsigned long long)stroke.down, (unsigned long long)stroke.held,
		    (unsigned long long)stroke.acquired, (unsigned long long)stroke.up);
	}
	size_t raw_bytes = bpr * h;
	uLongf zcap = compressBound((uLong)raw_bytes);
	uint8_t *zbuf = (uint8_t *)malloc((size_t)zcap);
	if (!zbuf) {
		free(bgra);
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"oom_zbuf\"}\n");
		return;
	}
	uLongf zlen = zcap;
	int zrc = compress2(zbuf, &zlen, bgra, (uLong)raw_bytes, Z_BEST_SPEED);
	free(bgra);
	if (zrc != Z_OK) {
		free(zbuf);
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"zlib_failed\"}\n");
		return;
	}

	at_snap_meter_header(ring_encoded, sizeof(ring_encoded), "X-Fuxi-Fm-Encoded");
	char hdr[512];
	int hn = snprintf(hdr, sizeof(hdr),
	    "HTTP/1.1 200 OK\r\n"
	    "Content-Type: application/octet-stream\r\n"
	    "Content-Length: %lu\r\n"
	    "X-Width: %zu\r\n"
	    "X-Height: %zu\r\n"
	    "X-BPR: %zu\r\n"
	    "X-Orient: %llu\r\n"
	    "X-Source: %s\r\n"
	    "X-Compression: zlib\r\n"
	    "X-Raw-Bytes: %zu\r\n"
	    "Connection: close\r\n",
	    (unsigned long)zlen, w, h, bpr,
	    (unsigned long long)orient, source, raw_bytes);
	if (hn > 0 && (size_t)hn < sizeof(hdr)) {
		(void)at_send_all(fd, hdr, (size_t)hn);
		if (cc_header[0]) (void)at_send_all(fd, cc_header, strlen(cc_header));
		(void)at_send_all(fd, ring_before, strlen(ring_before));
		(void)at_send_all(fd, ring_pixels, strlen(ring_pixels));
		(void)at_send_all(fd, ring_encoded, strlen(ring_encoded));
		(void)at_send_all(fd, "\r\n", 2);
		(void)at_send_all(fd, zbuf, (size_t)zlen);
	}
	free(zbuf);
}

/* r854: 动态六象限 Metal 诊断位掩码写入器 (GET /diag?mask=0x...)，落盘至全沙盒可读目录 */
static void
at_handle_diag(int fd, const struct at_http_req *req)
{
	char qbuf[32] = "";
	unsigned mask = 0u;
	if (at_query_get(req->query, "mask", qbuf, sizeof(qbuf))) {
		mask = (unsigned)strtoul(qbuf, NULL, 0);
	}
	const char *path = "/private/var/db/az-metal-cache/diag_flags";
	const char *tmp = "/private/var/db/az-metal-cache/.diag_flags.tmp";
	(void)mkdir("/private/var/db/az-metal-cache", 0777);
	(void)chmod("/private/var/db/az-metal-cache", 0777);
	FILE *fp = fopen(tmp, "wb");
	if (!fp) {
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"fopen_failed\"}\n");
		return;
	}
	fprintf(fp, "0x%x\n", mask);
	fclose(fp);
	(void)chmod(tmp, 0666);
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"rename_failed\"}\n");
		return;
	}
	(void)chmod(path, 0666);
	if ((mask & 0x800u) != 0u) {
		(void)unlink("/private/var/db/az-metal-cache/frame_dump.txt");
		(void)unlink("/private/var/db/az-metal-cache/.frame_dump.tmp");
	}
	char resp[128];
	snprintf(resp, sizeof(resp), "{\"ok\":true,\"mask\":%u,\"hex\":\"0x%x\"}\n", mask, mask);
	at_send_json(fd, 200, "OK", resp);
}

/* r856: 拉取 smoba 选英雄 X 光帧解剖单 (GET /dump) */
static void
at_handle_dump(int fd)
{
	const char *path = "/private/var/db/az-metal-cache/frame_dump.txt";
	FILE *fp = fopen(path, "rb");
	if (!fp) {
		at_send_json(fd, 404, "Not Found", "{\"ok\":false,\"err\":\"no_dump_yet\"}\n");
		return;
	}
	(void)fseek(fp, 0, SEEK_END);
	long sz = ftell(fp);
	if (sz < 0) sz = 0;
	if (sz > 524288L) sz = 524288L;
	(void)fseek(fp, 0, SEEK_SET);
	char *buf = (char *)malloc((size_t)sz + 1u);
	if (!buf) {
		fclose(fp);
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"oom\"}\n");
		return;
	}
	size_t nr = fread(buf, 1, (size_t)sz, fp);
	fclose(fp);
	char hdr[256];
	int hn = snprintf(hdr, sizeof(hdr),
	    "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
	    "Content-Length: %zu\r\nConnection: close\r\n\r\n", nr);
	if (hn > 0) {
		size_t off = 0u;
		while (off < (size_t)hn) {
			ssize_t w = write(fd, hdr + off, (size_t)hn - off);
			if (w <= 0) break;
			off += (size_t)w;
		}
	}
	if (nr > 0) {
		size_t off = 0u;
		while (off < nr) {
			ssize_t w = write(fd, buf + off, nr - off);
			if (w <= 0) break;
			off += (size_t)w;
		}
	}
	free(buf);
}

/* r853: 硬件乒乓镜像 60FPS 零丢帧手机端 RAM 连拍流 (GET /burst?frames=80&step=4&ms=2500)
 * 一次注册 fb_rec_sid0/1 乒乓表面，先全速零丢帧连拍至手机 RAM（上限 64 MiB），拍完立刻解除镜像并一次性回传 PC！ */
static void
at_handle_burst(int fd, const struct at_http_req *req)
{
	char qbuf[24] = "";
	unsigned max_frames = 80u, step = 4u, max_ms = 2500u;
	if (at_query_get(req->query, "frames", qbuf, sizeof(qbuf))) {
		int v = atoi(qbuf);
		if (v >= 1 && v <= 180) max_frames = (unsigned)v;
	}
	if (at_query_get(req->query, "step", qbuf, sizeof(qbuf))) {
		int v = atoi(qbuf);
		if (v >= 1 && v <= 4) step = (unsigned)v;
	}
	if (at_query_get(req->query, "ms", qbuf, sizeof(qbuf))) {
		int v = atoi(qbuf);
		if (v >= 400 && v <= 12000) max_ms = (unsigned)v;
	}

	const char *sidkeys[2] = { "kern.hakios.fb_rec_sid0", "kern.hakios.fb_rec_sid1" };
	int cur0 = 0, cur1 = 0, last_seq = 0;
	if (!at_sysctl_int(sidkeys[0], &cur0) || !at_sysctl_int(sidkeys[1], &cur1) ||
	    !at_sysctl_int("kern.hakios.fb_rec_seq", &last_seq)) {
		at_send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"err\":\"no_fb_rec\"}\n");
		return;
	}
	if (cur0 != 0 || cur1 != 0) {
		at_send_json(fd, 409, "Conflict", "{\"ok\":false,\"err\":\"fb_rec_busy\"}\n");
		return;
	}

	const size_t W = 1080u, H = 2400u, BPR = 4352u;
	const size_t out_w = W / step;
	const size_t out_h = H / step;
	const size_t frame_bytes = out_w * out_h * 3u;
	const size_t rec_stride = 16u + frame_bytes;
	/* 硬帽 64 MiB，防手机内存压力 */
	const size_t max_ram = 64u * 1024u * 1024u;
	if (max_frames * rec_stride > max_ram) {
		max_frames = (unsigned)(max_ram / rec_stride);
		if (max_frames < 1u) max_frames = 1u;
	}
	uint8_t *ring_buf = (uint8_t *)malloc((size_t)max_frames * rec_stride);
	if (!ring_buf) {
		at_send_json(fd, 500, "Internal Server Error", "{\"ok\":false,\"err\":\"oom_burst\"}\n");
		return;
	}

	IOSurfaceRef slots[2] = { NULL, NULL };
	int ids[2] = { 0, 0 };
	int armed = 0;
	unsigned got = 0u;
	@autoreleasepool {
		NSDictionary *props = @{
			(id)kIOSurfaceWidth: @(W),
			(id)kIOSurfaceHeight: @(H),
			(id)kIOSurfaceBytesPerElement: @4,
			(id)kIOSurfaceBytesPerRow: @(BPR),
			(id)kIOSurfaceAllocSize: @(BPR * H),
			(id)kIOSurfacePixelFormat: @(0x42475241u),
			(__bridge id)CFSTR("IOSurfaceIsGlobal"): @YES,
		};
		for (int i = 0; i < 2; i++) {
			slots[i] = IOSurfaceCreate((CFDictionaryRef)props);
			if (!slots[i]) goto fail_pre;
			ids[i] = (int)IOSurfaceGetID(slots[i]);
			if (ids[i] <= 0) goto fail_pre;
		}
		if (ids[0] == ids[1]) goto fail_pre;
		for (int i = 0; i < 2; i++) {
			if (!at_sysctl_write_int(sidkeys[i], ids[i])) goto fail_pre;
			armed++;
		}

		/* Phase 1: 零网络阻塞，纯本地 60FPS 极速连拍入 RAM */
		uint64_t t0 = at_now_ms();
		while (got < max_frames) {
			uint64_t el = at_now_ms() - t0;
			if (el >= (uint64_t)max_ms) break;
			int seq = 0, front = 0;
			if (at_sysctl_int("kern.hakios.fb_rec_seq", &seq) && seq != last_seq &&
			    at_sysctl_int("kern.hakios.fb_rec_front", &front) && (unsigned)front < 2u) {
				last_seq = seq;
				IOSurfaceRef s = slots[front];
				bool ok_frame = false;
				uint64_t orient = at_read_orient();
				uint8_t *rec = ring_buf + (size_t)got * rec_stride;
				uint8_t *rgb = rec + 16u;
				if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS) {
					const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(s);
					size_t stride = IOSurfaceGetBytesPerRow(s);
					size_t alloc_sz = IOSurfaceGetAllocSize(s);
					if (base && stride >= W * 4u && alloc_sz >= stride * H) {
						uint8_t *dst = rgb;
						for (size_t y = 0; y < out_h; y++) {
							const uint8_t *row = base + (y * step) * stride;
							for (size_t x = 0; x < out_w; x++) {
								const uint8_t *p = row + (x * step) * 4u;
								dst[0] = p[2]; /* R */
								dst[1] = p[1]; /* G */
								dst[2] = p[0]; /* B */
								dst += 3;
							}
						}
						ok_frame = true;
					}
					(void)IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
				}
				if (ok_frame) {
					uint32_t fhdr[4] = {
						0x46524D31u, /* 'FRM1' */
						(uint32_t)seq,
						(uint32_t)(at_now_ms() - t0),
						(uint32_t)orient
					};
					memcpy(rec, fhdr, 16u);
					got++;
				}
				continue;
			}
			usleep(500);
		}

		/* 拍完立即释放 fb_rec 硬件镜像，避免回传期间占着拷贝通道 */
		for (int i = 0; i < armed; i++) {
			int live = 0;
			if (at_sysctl_int(sidkeys[i], &live) && live == ids[i]) {
				(void)at_sysctl_write_int(sidkeys[i], 0);
			}
		}
		armed = 0;

		/* Phase 2: 整包高速推流至 PC */
		struct timeval stv = { .tv_sec = 30, .tv_usec = 0 };
		(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
		char hdr[384];
		int hn = snprintf(hdr, sizeof(hdr),
		    "HTTP/1.1 200 OK\r\n"
		    "Content-Type: application/octet-stream\r\n"
		    "Connection: close\r\n"
		    "X-Burst-W: %zu\r\n"
		    "X-Burst-H: %zu\r\n"
		    "X-Burst-Step: %u\r\n"
		    "X-Burst-Max-Frames: %u\r\n"
		    "X-Burst-Captured: %u\r\n"
		    "\r\n",
		    out_w, out_h, step, max_frames, got);
		if (hn > 0 && at_send_all(fd, hdr, (size_t)hn) > 0 && got > 0u) {
			(void)at_send_all(fd, ring_buf, (size_t)got * rec_stride);
		}
		goto cleanup;
fail_pre:
		at_send_json(fd, 503, "Service Unavailable", "{\"ok\":false,\"err\":\"burst_arm_failed\"}\n");
cleanup:
		for (int i = 0; i < armed; i++) {
			int live = 0;
			if (at_sysctl_int(sidkeys[i], &live) && live == ids[i]) {
				(void)at_sysctl_write_int(sidkeys[i], 0);
			}
		}
		for (int i = 0; i < 2; i++) {
			if (slots[i]) CFRelease(slots[i]);
		}
	}
	free(ring_buf);
}

static void
at_serve_client(int cfd, const char *peer_ip)
{
	struct timeval rtv = { .tv_sec = 3, .tv_usec = 0 };
	struct timeval stv = { .tv_sec = 10, .tv_usec = 0 };
	(void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
	(void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

	if (!at_ip_allowed(peer_ip)) {
		at_send_json(cfd, 403, "Forbidden", "{\"ok\":false,\"err\":\"ip_forbidden\"}\n");
		return;
	}

	char raw[AT_MAX_REQ_BYTES + 1];
	size_t total = 0;
	size_t need_total = 0;
	while (total < AT_MAX_REQ_BYTES) {
		ssize_t n = recv(cfd, raw + total, AT_MAX_REQ_BYTES - total, 0);
		if (n < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (n == 0) break;
		total += (size_t)n;
		raw[total] = '\0';
		if (need_total == 0) {
			char *hend = strstr(raw, "\r\n\r\n");
			if (hend) {
				size_t hlen = (size_t)((hend + 4) - raw);
				struct at_http_req tmp;
				if (at_parse_http_request(raw, total, &tmp) == 0) {
					need_total = hlen + tmp.content_length;
					if (need_total > AT_MAX_REQ_BYTES) {
						at_send_json(cfd, 413, "Payload Too Large", "{\"ok\":false,\"err\":\"too_large\"}\n");
						return;
					}
					if (total >= need_total) break;
				} else {
					at_send_json(cfd, 400, "Bad Request", "{\"ok\":false,\"err\":\"bad_http\"}\n");
					return;
				}
			}
		} else if (total >= need_total) {
			break;
		}
	}

	if (need_total == 0 || total < need_total) {
		at_send_json(cfd, 400, "Bad Request", "{\"ok\":false,\"err\":\"incomplete_request\"}\n");
		return;
	}

	struct at_http_req req;
	if (at_parse_http_request(raw, total, &req) != 0) {
		at_send_json(cfd, 400, "Bad Request", "{\"ok\":false,\"err\":\"malformed_request\"}\n");
		return;
	}
	if (!at_token_valid(req.token)) {
		at_send_json(cfd, 401, "Unauthorized", "{\"ok\":false,\"err\":\"bad_token\"}\n");
		return;
	}

	if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/health") == 0) {
		at_handle_health(cfd);
	} else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/metrics") == 0) {
		at_handle_metrics(cfd);
	} else if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/launch") == 0) {
		at_handle_launch(cfd, &req);
	} else if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/touch") == 0) {
		char action[24] = "";
		if (at_json_get_str(req.body, "action", action, sizeof(action)) && !strcmp(action, "cc_frame")) {
			double expected = 0;
			if (!at_json_get_num(req.body, "expect", &expected) || (expected != 1 && expected != 3 && expected != 4)) {
				at_send_json(cfd, 400, "Bad Request", "{\"ok\":false,\"err\":\"cc_expected_orientation_required\"}\n");
			} else at_handle_screenshot(cfd, &req, (unsigned)expected);
		} else at_handle_touch(cfd, &req);
	} else if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/return5") == 0) {
		at_handle_return5(cfd);
	} else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/screenshot") == 0) {
		at_handle_screenshot(cfd, &req, 0);
	} else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/burst") == 0) {
		at_handle_burst(cfd, &req);
	} else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/diag") == 0) {
		at_handle_diag(cfd, &req);
	} else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/dump") == 0) {
		at_handle_dump(cfd);
	} else {
		at_send_json(cfd, 404, "Not Found", "{\"ok\":false,\"err\":\"not_found\"}\n");
	}
}

int
main(void)
{
	umask(0022);
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = at_sig_handler;
	sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGINT, &sa, NULL);

	at_lazy_init_apis();

	int sfd = socket(AF_INET, SOCK_STREAM, 0);
	if (sfd < 0) {
		fprintf(stderr, "hakios-autotestd: socket failed: %s\n", strerror(errno));
		return 1;
	}
	int yes = 1;
	(void)setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)AT_LISTEN_PORT);
	addr.sin_addr.s_addr = htonl(INADDR_ANY);

	if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		fprintf(stderr, "hakios-autotestd: bind :%u failed: %s\n", AT_LISTEN_PORT, strerror(errno));
		close(sfd);
		return 1;
	}
	if (listen(sfd, 8) != 0) {
		fprintf(stderr, "hakios-autotestd: listen failed: %s\n", strerror(errno));
		close(sfd);
		return 1;
	}
	fprintf(stderr, "hakios-autotestd: ready on 0.0.0.0:%u (idle=0%% CPU, peer=192.168.5.5|127.0.0.1)\n", AT_LISTEN_PORT);

	while (!g_stop) {
		struct sockaddr_in cli;
		socklen_t clen = sizeof(cli);
		int cfd = accept(sfd, (struct sockaddr *)&cli, &clen);
		if (cfd < 0) {
			if (errno == EINTR) continue;
			usleep(50000);
			continue;
		}
		char peer_ip[INET_ADDRSTRLEN] = "";
		(void)inet_ntop(AF_INET, &cli.sin_addr, peer_ip, sizeof(peer_ip));
		@autoreleasepool {
			at_serve_client(cfd, peer_ip);
		}
		close(cfd);
	}
	close(sfd);
	return 0;
}

#endif /* !HAKIOS_AUTOTESTD_UNITTEST */
