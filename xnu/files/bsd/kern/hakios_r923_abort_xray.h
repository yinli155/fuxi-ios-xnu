#ifndef HAKIOS_R923_ABORT_XRAY_H
#define HAKIOS_R923_ABORT_XRAY_H

/*
 * R923-KERNEL-ABORT-XRAY: Pure-Integer (0-FP/SIMD) Policy & Sanitizer Header
 *
 * Shared single-source-of-truth header compiled into BOTH:
 *   - XNU kernel (`bsd/kern/kern_exit.c`, compiled with `-mgeneral-regs-only`)
 *   - Host O2+ASan/UBSan unit test suite (`test_r923_kernel_abort_xray.c`)
 *
 * Design:
 *   1. Captures `abort_with_payload_internal()` userspace reason strings (<= 224 B,
 *      strictly <= 256 B to keep stack frame well under 384 B) via `copyinstr()`.
 *   2. Boot-arg kill-switch `abort_xray=0` (default `1`) and lock-free atomic rate
 *      cap (`HAKIOS_R923_ABORT_LOG_CAP = 64`) prevent crash-loop serial flooding.
 *   3. Strictly NUL-terminates and sanitizes all control / non-printable ASCII bytes
 *      (`< 0x20` or `>= 0x7f`) into spaces `' '` without touching FP/SIMD or libc
 *      vectorized `memcpy`/`memset`.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__) && !defined(HAKIOS_ABORT_XRAY_HOST_TEST)
#define HAKIOS_R923_ABORT_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R923_ABORT_NOFP
#endif

/* <= 256 B cap (224 B keeps hakios_r923_abort_xray_log frame comfortably <= 384 B) */
#define HAKIOS_R923_ABORT_REASON_MAX  224u
#define HAKIOS_R923_ABORT_LOG_CAP     64u

static inline bool HAKIOS_R923_ABORT_NOFP
hakios_r923_abort_xray_should_log(uint32_t enabled, uint32_t prior_count)
{
	return (enabled != 0u) && (prior_count < HAKIOS_R923_ABORT_LOG_CAP);
}

static inline void HAKIOS_R923_ABORT_NOFP
hakios_r923_abort_copy_tag(char *buf, size_t buf_cap, const char *tag)
{
	if (buf == NULL || buf_cap == 0u) {
		return;
	}
	if (tag == NULL) {
		buf[0] = '\0';
		return;
	}
	size_t i = 0u;
	while ((i + 1u) < buf_cap && tag[i] != '\0') {
		buf[i] = tag[i];
		i++;
	}
	buf[i] = '\0';
}

/*
 * Sanitize a copied reason buffer in place:
 *   - Guarantees `buf[buf_cap - 1] = '\0'` and NUL termination at `<= limit`.
 *   - Replaces non-printable bytes (`< 0x20` or `>= 0x7f`) with `' '`.
 *   - Returns the final sanitized length (excluding NUL).
 */
static inline size_t HAKIOS_R923_ABORT_NOFP
hakios_r923_abort_sanitize_reason(char *buf, size_t buf_cap, size_t copied_len)
{
	if (buf == NULL || buf_cap == 0u) {
		return 0u;
	}
	buf[buf_cap - 1u] = '\0';

	size_t max_chars = buf_cap - 1u;
	size_t limit = (copied_len < max_chars) ? copied_len : max_chars;
	size_t i = 0u;

	while (i < limit && buf[i] != '\0') {
		unsigned char c = (unsigned char)buf[i];
		if (c < 0x20u || c >= 0x7fu) {
			buf[i] = ' ';
		}
		i++;
	}
	buf[i] = '\0';
	return i;
}

static inline void HAKIOS_R923_ABORT_NOFP
hakios_r923_abort_copy_fallback(char *buf, size_t buf_cap, int copy_err, bool has_reason_addr)
{
	if (!has_reason_addr) {
		hakios_r923_abort_copy_tag(buf, buf_cap, "(null)");
	} else if (copy_err != 0) {
		hakios_r923_abort_copy_tag(buf, buf_cap, "(unreadable)");
	} else {
		hakios_r923_abort_copy_tag(buf, buf_cap, "(empty)");
	}
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R923_ABORT_XRAY_H */
