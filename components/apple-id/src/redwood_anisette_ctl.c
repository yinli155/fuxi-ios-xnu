/*
 * redwood_anisette_ctl.c -- On-device Anisette / FairPlay daemon controller & health prober
 * extracted cleanly from nx789j-hakios-ios26 redwood_bio_ctl.c (AppStore/Anisette subset only).
 *
 * Commands:
 *   redwood_anisette_ctl anisette [local | off | <url> | reprovision | reprovision-store]
 *   redwood_anisette_ctl test-anisette [<url>]
 *   redwood_anisette_ctl fp-status
 *   redwood_anisette_ctl doctor
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "redwood_anisette_util.h"

#define RW_MOBILE_UID 501u
#define RW_MOBILE_GID 501u

static bool
parse_http_resp(const uint8_t *buf, size_t len, int *status_out, size_t *body_len_out)
{
	if (status_out != NULL) *status_out = 0;
	if (body_len_out != NULL) *body_len_out = 0u;
	if (buf == NULL || len < 12u || memcmp(buf, "HTTP/1.", 7u) != 0) {
		return false;
	}
	const char *p = (const char *)buf;
	const char *sp = memchr(p, ' ', len);
	if (sp == NULL || (size_t)(sp - p) + 4u >= len) return false;
	sp++;
	if (sp[0] < '1' || sp[0] > '5' || sp[1] < '0' || sp[1] > '9' || sp[2] < '0' || sp[2] > '9') {
		return false;
	}
	int code = (sp[0] - '0') * 100 + (sp[1] - '0') * 10 + (sp[2] - '0');
	size_t hdr_end = 0u;
	for (size_t i = 0u; i + 3u < len; i++) {
		if (buf[i] == '\r' && buf[i + 1u] == '\n' && buf[i + 2u] == '\r' && buf[i + 3u] == '\n') {
			hdr_end = i + 4u;
			break;
		}
	}
	if (hdr_end == 0u || hdr_end > len) return false;
	if (status_out != NULL) *status_out = code;
	if (body_len_out != NULL) *body_len_out = len - hdr_end;
	return true;
}

static bool
probe_http_get_body(const char *url, int *http_code_out, char *body_out, size_t body_cap, size_t *body_len_out)
{
	if (http_code_out != NULL) *http_code_out = 0;
	if (body_len_out != NULL) *body_len_out = 0u;
	if (body_out != NULL && body_cap > 0u) body_out[0] = '\0';

	char host[128], path[192], port_s[16];
	uint16_t port = 0u;
	if (!rw_anisette_parse_http_endpoint(url, host, sizeof(host), &port, path, sizeof(path))) {
		return false;
	}
	snprintf(port_s, sizeof(port_s), "%u", (unsigned)port);

	struct addrinfo hints, *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, port_s, &hints, &res) != 0 || res == NULL) {
		return false;
	}

	int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (sock < 0) {
		freeaddrinfo(res);
		return false;
	}
	bool is_loopback = (strcmp(host, "127.0.0.1") == 0 || strcmp(host, "localhost") == 0);
	struct timeval tv = { .tv_sec = is_loopback ? 16 : 3, .tv_usec = 0 };
	(void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
		close(sock);
		freeaddrinfo(res);
		return false;
	}
	freeaddrinfo(res);

	char req[512];
	int rlen = snprintf(req, sizeof(req),
	    "GET %s HTTP/1.0\r\nHost: %s:%u\r\nAccept: application/json\r\nConnection: close\r\n\r\n",
	    path, host, (unsigned)port);
	if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
		close(sock);
		return false;
	}
	size_t sent = 0u;
	while (sent < (size_t)rlen) {
		ssize_t w = send(sock, req + sent, (size_t)rlen - sent, 0);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) {
			close(sock);
			return false;
		}
		sent += (size_t)w;
	}

	uint8_t resp[8192];
	size_t total = 0u;
	while (total < sizeof(resp) - 1u) {
		ssize_t r = recv(sock, resp + total, sizeof(resp) - 1u - total, 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		total += (size_t)r;
	}
	close(sock);
	resp[total] = '\0';

	int code = 0;
	size_t blen = 0u;
	if (!parse_http_resp(resp, total, &code, &blen)) {
		return false;
	}
	if (http_code_out != NULL) *http_code_out = code;
	if (code != 200 || blen == 0u || blen > total) {
		return false;
	}
	const char *body = (const char *)(resp + (total - blen));
	if (body_out != NULL && body_cap > 1u) {
		size_t cp = blen < body_cap - 1u ? blen : body_cap - 1u;
		memcpy(body_out, body, cp);
		body_out[cp] = '\0';
		if (body_len_out != NULL) *body_len_out = cp;
	} else if (body_len_out != NULL) {
		*body_len_out = blen;
	}
	return true;
}

static bool
probe_sapd_loopback(int *http_code_out, size_t *sig_bytes_out)
{
	if (http_code_out != NULL) *http_code_out = 0;
	if (sig_bytes_out != NULL) *sig_bytes_out = 0u;

	int sock = socket(AF_INET, SOCK_STREAM, 0);
	if (sock < 0) return false;
	struct timeval tv = { .tv_sec = 8, .tv_usec = 0 };
	(void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(8099);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(sock, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(sock);
		return false;
	}
	static const char k_req[] =
	    "POST /sign HTTP/1.0\r\n"
	    "Host: 127.0.0.1:8099\r\n"
	    "Content-Type: application/octet-stream\r\n"
	    "Content-Length: 4\r\n"
	    "Connection: close\r\n\r\ntest";
	size_t sent = 0u, rlen = sizeof(k_req) - 1u;
	while (sent < rlen) {
		ssize_t w = send(sock, k_req + sent, rlen - sent, 0);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) {
			close(sock);
			return false;
		}
		sent += (size_t)w;
	}
	uint8_t resp[2048];
	size_t total = 0u;
	while (total < sizeof(resp)) {
		ssize_t r = recv(sock, resp + total, sizeof(resp) - total, 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) break;
		total += (size_t)r;
	}
	close(sock);
	int code = 0;
	size_t blen = 0u;
	if (!parse_http_resp(resp, total, &code, &blen)) return false;
	if (http_code_out != NULL) *http_code_out = code;
	if (sig_bytes_out != NULL) *sig_bytes_out = blen;
	return code == 200 && blen >= 64u;
}

static bool
probe_anisette_http(const char *url, int *http_code_out, bool *has_mid_out,
    bool *has_otp_out, bool *has_lu_out, uint64_t *rinfo_out)
{
	if (has_mid_out != NULL) *has_mid_out = false;
	if (has_otp_out != NULL) *has_otp_out = false;
	if (has_lu_out != NULL) *has_lu_out = false;
	if (rinfo_out != NULL) *rinfo_out = RW_ANISETTE_DEFAULT_RINFO;
	char body[4096];
	size_t blen = 0u;
	if (!probe_http_get_body(url, http_code_out, body, sizeof(body), &blen)) {
		return false;
	}
	return rw_anisette_check_json_body(body, blen, has_mid_out, has_otp_out, has_lu_out, rinfo_out);
}

static bool
probe_store_amd_http(const char *base_url, int *http_code_out, bool *has_mid_out, bool *has_otp_out)
{
	if (has_mid_out != NULL) *has_mid_out = false;
	if (has_otp_out != NULL) *has_otp_out = false;
	char full[384], body[4096];
	size_t blen = strlen(base_url);
	while (blen > 0u && base_url[blen - 1u] == '/') blen--;
	int n = snprintf(full, sizeof(full), "%.*s/store", (int)blen, base_url);
	if (n <= 0 || (size_t)n >= sizeof(full)) return false;
	size_t rlen = 0u;
	if (!probe_http_get_body(full, http_code_out, body, sizeof(body), &rlen)) {
		return false;
	}
	return rw_anisette_check_store_json_body(body, rlen, has_mid_out, has_otp_out);
}

static bool
probe_kbsync_http(const char *base_url, int *http_code_out, bool *has_kb_out, uint64_t *bytes_out)
{
	if (has_kb_out != NULL) *has_kb_out = false;
	if (bytes_out != NULL) *bytes_out = 0ULL;
	char full[384], body[4096];
	size_t blen = strlen(base_url);
	while (blen > 0u && base_url[blen - 1u] == '/') blen--;
	int n = snprintf(full, sizeof(full), "%.*s/kbsync?dsid=1", (int)blen, base_url);
	if (n <= 0 || (size_t)n >= sizeof(full)) return false;
	size_t rlen = 0u;
	if (!probe_http_get_body(full, http_code_out, body, sizeof(body), &rlen)) {
		return false;
	}
	return rw_anisette_check_kbsync_json_body(body, rlen, has_kb_out, bytes_out);
}

static int
cmd_doctor(void)
{
	int warnings = 0;

	int http_code = 0;
	size_t sig_len = 0u;
	bool sap_ok = probe_sapd_loopback(&http_code, &sig_len);
	printf("sapd_live: %s (http=%d sig=%zu B)\n", sap_ok ? "PASS" : "FAIL", http_code, sig_len);
	if (!sap_ok) warnings++;

	char ani_raw[320] = "", ani_clean[320] = "";
	bool ani_on = false;
	int afd = open(RW_ANISETTE_URL_PATH, O_RDONLY);
	if (afd >= 0) {
		ssize_t n = read(afd, ani_raw, sizeof(ani_raw) - 1u);
		close(afd);
		if (n > 0) {
			ani_raw[n] = '\0';
			ani_on = rw_anisette_sanitize_url(ani_raw, ani_clean, sizeof(ani_clean));
		}
	}
	printf("anisette_relay: %s\n", ani_on ? ani_clean : "off");
	if (ani_on && strncmp(ani_clean, "http://", 7u) == 0) {
		int ahttp = 0;
		bool amid = false, aotp = false, alu = false;
		uint64_t arinfo = 0ULL;
		bool aok = probe_anisette_http(ani_clean, &ahttp, &amid, &aotp, &alu, &arinfo);
		printf("anisette_live: %s (http=%d mid=%d otp=%d lu=%d rinfo=%llu)\n",
		    aok ? "PASS" : "FAIL", ahttp, amid ? 1 : 0, aotp ? 1 : 0, alu ? 1 : 0,
		    (unsigned long long)arinfo);
		if (!aok) warnings++;
		if (rw_anisette_is_loopback_url(ani_clean)) {
			int shttp = 0, khttp = 0;
			bool smid = false, sotp = false, has_kb = false;
			uint64_t kb_bytes = 0ULL;
			bool sok = probe_store_amd_http(ani_clean, &shttp, &smid, &sotp);
			printf("anisette_store_live: %s (http=%d amd_m=%d amd=%d)\n",
			    sok ? "PASS" : "FAIL", shttp, smid ? 1 : 0, sotp ? 1 : 0);
			if (!sok) warnings++;
			bool kok = probe_kbsync_http(ani_clean, &khttp, &has_kb, &kb_bytes);
			printf("anisette_kbsync_live: %s (http=%d bytes=%llu)\n",
			    kok ? "PASS" : "FAIL", khttp, (unsigned long long)kb_bytes);
			if (!kok) warnings++;
		}
	}

	printf("binaries: anisetted=%s fpdec=%s ldid=%s store_dylib=%s mi_dylib=%s\n",
	    access("/redwood/bin/redwood_anisetted", X_OK) == 0 ? "PASS" : "MISSING",
	    access("/redwood/bin/redwood_fpdec", X_OK) == 0 ? "PASS" : "MISSING",
	    (access("/redwood/bin/ldid", X_OK) == 0 || access("/var/jb/usr/bin/ldid", X_OK) == 0) ? "PASS" : "MISSING",
	    access("/redwood/m", R_OK) == 0 ? "PASS" : "MISSING",
	    access("/redwood/p", R_OK) == 0 ? "PASS" : "MISSING");
	printf("plists: anisetted=%s akd=%s followupd=%s fairplayd_absent=%s\n",
	    access("/System/Library/LaunchDaemons/com.redwood.anisetted.plist", R_OK) == 0 ? "PASS" : "MISSING",
	    access("/System/Library/LaunchDaemons/com.apple.akd.plist", R_OK) == 0 ? "PASS" : "MISSING",
	    access("/System/Library/LaunchDaemons/com.apple.followupd.plist", R_OK) == 0 ? "PASS" : "MISSING",
	    access("/System/Library/LaunchDaemons/com.apple.fairplayd.H2.plist", F_OK) != 0 ? "PASS" : "PRESENT");
	return warnings == 0 ? 0 : 1;
}

static void
usage(void)
{
	fprintf(stderr,
	    "Usage:\n"
	    "  redwood_anisette_ctl anisette [local | off | <url> | reprovision | reprovision-store]\n"
	    "  redwood_anisette_ctl test-anisette [<url>]\n"
	    "  redwood_anisette_ctl fp-status\n"
	    "  redwood_anisette_ctl doctor\n");
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 2;
	}
	const char *cmd = argv[1];
	if (strcmp(cmd, "doctor") == 0) {
		return cmd_doctor();
	}
	if (strcmp(cmd, "fp-status") == 0) {
		int http = 0;
		char body[4096];
		size_t blen = 0u;
		bool ok = probe_http_get_body("http://127.0.0.1:6969/v1/fairplay/status", &http, body, sizeof(body), &blen);
		if (ok && blen > 0u) {
			printf("%s\n", body);
			return 0;
		}
		printf("{\"status\":\"unreachable\",\"http\":%d}\n", http);
		return 1;
	}
	if (strcmp(cmd, "anisette") == 0) {
		if (argc < 3) {
			char raw[320] = "", clean[320] = "";
			int fd = open(RW_ANISETTE_URL_PATH, O_RDONLY);
			if (fd >= 0) {
				ssize_t n = read(fd, raw, sizeof(raw) - 1u);
				close(fd);
				if (n > 0) {
					raw[n] = '\0';
					if (rw_anisette_sanitize_url(raw, clean, sizeof(clean))) {
						printf("ANISETTE_RELAY=%s\n", clean);
						return 0;
					}
				}
			}
			printf("ANISETTE_RELAY=off\n");
			return 0;
		}
		if (strcmp(argv[2], "off") == 0) {
			unlink(RW_ANISETTE_URL_PATH);
			int sh_http = 0;
			(void)probe_http_get_body("http://127.0.0.1:6969/shutdown", &sh_http, NULL, 0u, NULL);
			printf("ANISETTE_RELAY_SET=off\n");
			return 0;
		}
		if (strcmp(argv[2], "reprovision") == 0) {
			int ahttp = 0;
			bool amid = false, aotp = false, alu = false;
			uint64_t arinfo = 0ULL;
			bool aok = probe_anisette_http("http://127.0.0.1:6969/reprovision",
			    &ahttp, &amid, &aotp, &alu, &arinfo);
			printf("ANISETTE_REPROVISION_%s http=%d mid=%d otp=%d lu=%d rinfo=%llu\n",
			    aok ? "PASS" : "FAIL", ahttp, amid ? 1 : 0, aotp ? 1 : 0, alu ? 1 : 0,
			    (unsigned long long)arinfo);
			return aok ? 0 : 1;
		}
		if (strcmp(argv[2], "reprovision-store") == 0) {
			int shttp = 0;
			bool smid = false, sotp = false;
			char body[4096];
			size_t rlen = 0u;
			bool sok = probe_http_get_body("http://127.0.0.1:6969/store?reprovision=1",
			    &shttp, body, sizeof(body), &rlen) &&
			    rw_anisette_check_store_json_body(body, rlen, &smid, &sotp);
			printf("ANISETTE_REPROVISION_STORE_%s http=%d amd_m=%d amd=%d\n",
			    sok ? "PASS" : "FAIL", shttp, smid ? 1 : 0, sotp ? 1 : 0);
			return sok ? 0 : 1;
		}
		const char *url_arg = strcmp(argv[2], "local") == 0 ? "http://127.0.0.1:6969" : argv[2];
		char clean[320] = "";
		if (!rw_anisette_sanitize_url(url_arg, clean, sizeof(clean))) {
			fprintf(stderr, "Invalid Anisette URL\n");
			return 2;
		}
		(void)mkdir("/private/var/hakios_sapd", 0755);
		int fd = open(RW_ANISETTE_URL_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0) {
			perror("open anisette_url.txt");
			return 3;
		}
		size_t clen = strlen(clean);
		ssize_t w1 = write(fd, clean, clen);
		ssize_t w2 = write(fd, "\n", 1);
		(void)fchmod(fd, 0644);
		(void)fchown(fd, RW_MOBILE_UID, RW_MOBILE_GID);
		close(fd);
		if (w1 != (ssize_t)clen || w2 != 1) {
			return 3;
		}
		printf("ANISETTE_RELAY_SET=%s\n", clean);
		return 0;
	}
	if (strcmp(cmd, "test-anisette") == 0) {
		char url[320] = "";
		if (argc >= 3) {
			if (!rw_anisette_sanitize_url(argv[2], url, sizeof(url))) {
				printf("ANISETTE_TEST_FAIL invalid_url\n");
				return 2;
			}
		} else {
			char raw[320] = "";
			int fd = open(RW_ANISETTE_URL_PATH, O_RDONLY);
			if (fd >= 0) {
				ssize_t n = read(fd, raw, sizeof(raw) - 1u);
				close(fd);
				if (n > 0) {
					raw[n] = '\0';
					(void)rw_anisette_sanitize_url(raw, url, sizeof(url));
				}
			}
			if (url[0] == '\0') {
				printf("ANISETTE_TEST_OFF\n");
				return 2;
			}
		}
		if (strncmp(url, "https://", 8u) == 0) {
			printf("ANISETTE_TEST_SKIP_HTTPS url=%s\n", url);
			return 0;
		}
		int ahttp = 0;
		bool amid = false, aotp = false, alu = false;
		uint64_t arinfo = 0ULL;
		bool aok = probe_anisette_http(url, &ahttp, &amid, &aotp, &alu, &arinfo);
		printf("ANISETTE_TEST_%s url=%s http=%d mid=%d otp=%d lu=%d rinfo=%llu\n",
		    aok ? "PASS" : "FAIL", url, ahttp, amid ? 1 : 0, aotp ? 1 : 0, alu ? 1 : 0,
		    (unsigned long long)arinfo);
		bool all_ok = aok;
		if (rw_anisette_is_loopback_url(url)) {
			int shttp = 0, khttp = 0;
			bool smid = false, sotp = false, has_kb = false;
			uint64_t kb_bytes = 0ULL;
			bool sok = probe_store_amd_http(url, &shttp, &smid, &sotp);
			printf("ANISETTE_STORE_TEST_%s http=%d amd_m=%d amd=%d\n",
			    sok ? "PASS" : "FAIL", shttp, smid ? 1 : 0, sotp ? 1 : 0);
			bool kok = probe_kbsync_http(url, &khttp, &has_kb, &kb_bytes);
			printf("ANISETTE_KBSYNC_TEST_%s http=%d bytes=%llu\n",
			    kok ? "PASS" : "FAIL", khttp, (unsigned long long)kb_bytes);
			all_ok = all_ok && sok && kok;
		}
		return all_ok ? 0 : 1;
	}
	usage();
	return 2;
}
