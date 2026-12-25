/*
 * The kernel's own UFS driver (hakios.ufshc.c), as hakios.ufs.c uses it.
 */
#ifndef _HAKIOS_UFSHC_H_
#define _HAKIOS_UFSHC_H_

#include <stdbool.h>
#include <stdint.h>

/* darwin 分区只读根卷区 [0..2042367] 与可写数据区 [2042368..end) 的 4K 块硬分界 */
#define HAKIOS_UFS_WRITE_FIRST 2042368ULL

/* what the loader's page says about it (struct loader_block's native sections) */
struct ufshc_loader {
	uint64_t hc_pa;                         /* the controller's registers; 0: not offered */
	uint64_t area_pa;                       /* the loader's memory for this kernel's list and command descriptors */
	uint32_t area_size, ucd_offset, ucd_size, slots;
	uint32_t uefi_lo, uefi_hi;              /* UEFI's list */
	volatile uint32_t *take_back;           /* the loader's: it takes the controller back, send nothing more */
	volatile uint32_t *list_in;             /* this kernel's: its list is in */
	uint32_t *switched_in, *switched_out;
	volatile uint32_t *cnr_at_switch;       /* this kernel's: UTRLCNR when its list went in */
};

bool ufshc_probe(const struct ufshc_loader *loader, bool only);
bool ufshc_probe_fuxi(uint64_t area_pa, uint32_t area_size);
bool ufshc_available(void);
void ufshc_set_luns(uint32_t mask);
int ufshc_switch_in(bool prove);
int ufshc_switch_out(const char *why);
bool ufshc_list_in(void);
int ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len);
/* r882 K19-UFS-UPL-ZeroCopy: scatter-gather physical DMA read directly into UPL pages */
struct ufshc_sg {
	uint64_t pa;
	uint32_t len;
};
int ufshc_read_sg(uint8_t lun, uint64_t offset, const struct ufshc_sg *segs, uint32_t nsegs, uint64_t total_len);
void ufshc_note_zc_fallback(void);
bool ufshc_darwin_arm(uint8_t lun, uint64_t start_lba, uint64_t block_count);
int ufshc_darwin_write(uint8_t lun, uint64_t offset, const uint8_t *src, uint64_t len);
int ufshc_darwin_flush(void);
void ufshc_report(const char *when);
void hakios_ufs_quiesce(void);
int hakios_ufs_root_mode(void);
int hakios_wait_root_switched(uint32_t timeout_ms);

#endif
