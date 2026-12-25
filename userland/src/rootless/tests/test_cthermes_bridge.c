/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_r957_cthermes_bridge.c — Host O2 + ASan/UBSan unit tests for CTHermes Status Bridge.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cthermes_bridge_policy.h"

static bool
atomic_write_test_file(const char *dir, const char *content, size_t len)
{
	char tmp[512];
	char dst[512];
	snprintf(tmp, sizeof(tmp), "%s/.CTHermesStatus.tmp.%d", dir, (int)getpid());
	snprintf(dst, sizeof(dst), "%s/CTHermesStatus.txt", dir);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		return false;
	}
	ssize_t wr = write(fd, content, len);
	int cr = close(fd);
	if (wr != (ssize_t)len || cr != 0) {
		(void)unlink(tmp);
		return false;
	}
	if (chmod(tmp, 0644) != 0 || rename(tmp, dst) != 0) {
		(void)unlink(tmp);
		return false;
	}
	return true;
}

int
main(int argc, char **argv)
{
	/* 1. Escape hatch */
	assert(cth_bridge_should_enable(NULL) == true);
	assert(cth_bridge_should_enable("") == true);
	assert(cth_bridge_should_enable("0") == true);
	assert(cth_bridge_should_enable("false") == true);
	assert(cth_bridge_should_enable("no") == true);
	assert(cth_bridge_should_enable("1") == false);
	assert(cth_bridge_should_enable("true") == false);
	assert(cth_bridge_should_enable("yes") == false);

	/* 2. Frequency selection & clamping */
	assert(cth_pick_display_freq_mhz(1200, 1804, 2016, 1804) == 2016);
	assert(cth_pick_display_freq_mhz(1200, 0, 0, 1500) == 1500);
	assert(cth_pick_display_freq_mhz(691, 0, 0, 0) == 691);
	assert(cth_pick_display_freq_mhz(-5, -1, -1, -1) == 0);
	assert(cth_pick_display_freq_mhz(0, 0, 99999, 0) == 10000);

	/* 3. Qualcomm -> Apple current sign normalization */
	assert(cth_normalize_qcom_ma_to_apple(961) == -961);
	assert(cth_normalize_qcom_ma_to_apple(-1800) == 1800);
	assert(cth_normalize_qcom_ma_to_apple(0) == 0);
	assert(cth_normalize_qcom_ma_to_apple(99999) == -20000);
	assert(cth_normalize_qcom_ma_to_apple(-99999) == 20000);

	/* 4. Power Watts rounding */
	assert(cth_calc_power_watts(-961, 4100) == 4);
	assert(cth_calc_power_watts(-521, 4000) == 2);
	assert(cth_calc_power_watts(1500, 4200) == 6);
	assert(cth_calc_power_watts(0, 4100) == 0);
	assert(cth_calc_power_watts(-500, -100) == 0);

	/* 5. Dark-screen zero-wakeup state machine */
	/* Lit + dir present -> 2s write */
	assert(cth_eval_wait_mode(true, 0, 0, true) == CTH_WAIT_LIT_2S);
	/* Kernel explicitly says lit (fb_dark==0) overrides stale sb_blanked==1 */
	assert(cth_eval_wait_mode(true, 0, 1, true) == CTH_WAIT_LIT_2S);
	/* Lit + dir absent -> 30s no-dir check */
	assert(cth_eval_wait_mode(false, 0, 0, true) == CTH_WAIT_NO_DIR_30S);
	/* Dark confirmed by both kernel & SpringBoard notify -> 0 wakeups indefinite sleep! */
	assert(cth_eval_wait_mode(true, 1, 1, true) == CTH_WAIT_DARK_INDEFINITE);
	assert(cth_eval_wait_mode(false, 1, 1, true) == CTH_WAIT_DARK_INDEFINITE);
	/* Dark by kernel before SpringBoard notify -> 15s fallback */
	assert(cth_eval_wait_mode(true, 1, 0, true) == CTH_WAIT_DARK_FALLBACK_15S);
	/* Dark by kernel when notify failed -> 15s fallback */
	assert(cth_eval_wait_mode(true, 1, 1, false) == CTH_WAIT_DARK_FALLBACK_15S);
	/* Kernel sysctl unavailable (-1), fallback to SpringBoard blanked */
	assert(cth_eval_wait_mode(true, -1, 1, true) == CTH_WAIT_DARK_INDEFINITE);
	assert(cth_eval_wait_mode(true, -1, 0, true) == CTH_WAIT_LIT_2S);

	/* 6. Exact wire format verification */
	char buf[256];
	cth_sample_t s1 = {
		.freq_mhz = 2016,
		.cur_ma = -521,
		.volt_mv = 4080,
		.soc_pct = 84,
		.temp_deci_c = 335,
		.charging = 0,
		.cpu_pct = 18
	};
	size_t n1 = cth_format_status_line(&s1, buf, sizeof(buf));
	assert(n1 > 0u);
	assert(strcmp(buf, "freq=2016 mode=SMART deep=0 boost=0 video=0 chg=0 pw=2 cap=84 cr=- cur=-521 net=0 temp=33.5 cpu=18\n") == 0);

	cth_sample_t s2 = {
		.freq_mhz = 2803,
		.cur_ma = 2450,
		.volt_mv = 4200,
		.soc_pct = 100,
		.temp_deci_c = -15,
		.charging = 1,
		.cpu_pct = 95
	};
	size_t n2 = cth_format_status_line(&s2, buf, sizeof(buf));
	assert(n2 > 0u);
	assert(strcmp(buf, "freq=2803 mode=SMART deep=0 boost=1 video=0 chg=1 pw=10 cap=100 cr=- cur=2450 net=0 temp=-1.5 cpu=95\n") == 0);

	/* Small buffer rejection */
	assert(cth_format_status_line(&s1, buf, 32u) == 0u);
	assert(cth_format_status_line(NULL, buf, sizeof(buf)) == 0u);

	/* 7. CPU usage delta */
	assert(cth_calc_cpu_pct(100, 1000, 150, 1200) == 25);
	assert(cth_calc_cpu_pct(100, 1000, 100, 1000) == 0);
	assert(cth_calc_cpu_pct(100, 1000, 90, 1200) == 0);
	assert(cth_calc_cpu_pct(0, 0, 500, 500) == 100);

	/* 8. Optional real atomic write test when dir passed as argv[1] */
	if (argc >= 2 && argv[1][0] != '\0') {
		n1 = cth_format_status_line(&s1, buf, sizeof(buf));
		assert(atomic_write_test_file(argv[1], buf, n1));
		char check_path[512];
		snprintf(check_path, sizeof(check_path), "%s/CTHermesStatus.txt", argv[1]);
		FILE *fp = fopen(check_path, "rb");
		assert(fp != NULL);
		char rbuf[256] = { 0 };
		size_t rd = fread(rbuf, 1u, sizeof(rbuf) - 1u, fp);
		fclose(fp);
		assert(rd == n1 && memcmp(rbuf, buf, n1) == 0);
	}

	puts("PASS: test_r957_cthermes_bridge");
	return 0;
}
