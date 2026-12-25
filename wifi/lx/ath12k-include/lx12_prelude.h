/*
 * Included before every file of ath12k (tools/mk-ath12k.sh), in place of wifi/lx/include/lx_prelude.h
 * for ath11k: the same start, then what ath12k asks beyond ath11k (lx12_more.h). Nothing of ath11k's
 * build reads this directory.
 */
#define CONFIG_ATH12K_TRACING 1
#include <net/mac80211.h>
#undef WME_AC_BE
#undef WME_AC_BK
#undef WME_AC_VI
#undef WME_AC_VO
#undef WME_NUM_AC
#include <lx_more.h>
#include <lx12_more.h>

#ifdef LX12_BUILD
struct wiphy;
struct linuxkpi_ieee80211_regdomain;
int lx12_regulatory_set_wiphy_regd(struct wiphy *wiphy,
    struct linuxkpi_ieee80211_regdomain *regd);
#define regulatory_set_wiphy_regd lx12_regulatory_set_wiphy_regd
#endif
