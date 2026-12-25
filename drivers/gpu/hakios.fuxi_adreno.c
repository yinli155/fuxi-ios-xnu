/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi 13 (fuxi / SM8550) Adreno 740 staged GPU bring-up and HakiosGPU backend.
 *
 * Driven by boot-arg `fuxi_gpu=<stage>` (0 = off / safe no-op for QEMU):
 *   1  Board power & clocks (GCC/GPUCC CX GDSC/SMMU vote) -> GPU SMMU GR0 & GMU bank 1 (SID 5) ->
 *      GMU clocks (GPLL0, PLL0/PLL1, HUB 200 MHz, GMU 220 MHz) & AOP Command DB ->
 *      GMU cold start (fw/gmu_gen70200.bin) & HFI startup -> GX power-on (HFI vote + OOB GPU_SET) ->
 *      clean shutdown.
 *   2  Stage 1 + GPU SMMU bank 0 (SIDs 0/1, ACTLR=0x301) -> SQE (fw/a740_sqe.fw) + A740 hw_init ->
 *      Ring 0 + A740 pwrup_reglist + CP_ME_INIT -> real fenced CP_MEM_WRITE & CP_MEMCPY (1023 dwords)
 *      with readback verification -> signed Zap shader (fw/a740_zap.mdt + fw/a740_zap.b01, PAS 13) +
 *      CP_SET_SECURE_MODE 0 -> clean shutdown.
 *   3  Stage 2, kept alive for userspace rendering via HakiosGPU (drivers/gpu/hakios.gpu.cpp),
 *      with clean quiesce & teardown in hakios_adreno_stop() / hakios_adreno_quiesce().
 *
 * Optional boot-args:
 *   fuxi_gpu_speed=<1..8>  initial OPP index (1=220 MHz .. 8=680 MHz; default 1 for probe, 8 for stage 3)
 *   fuxi_gpu_nozap=1       skip Zap shader / CP_SET_SECURE_MODE 0 (diagnostic)
 *   gpu_exact=0|1          wait for idle before end timestamp (default 1)
 *   gpu_log=0|1            emit per-submission timing lines
 *
 * Board addresses, register layouts, and sequences follow verified fuxi live DTB,
 * UniXNU-sheng GpuPowerBoard.h / GpuPowerProbe.cpp, Sm8550Platform ShengGmu*,
 * Adreno740 NativeAdrenoA740HwInit.h / NativeAdrenoRing.cpp / NativeAdrenoPwrupRegs.h,
 * and Linux sm8550 / a6xx_gmu / a6xx_gpu / arm-smmu.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include "hakios_r945_k53_smooth_power.h"
#include "hakios_r946_k54_deep_power.h"
#include "hakios_r947_k55_fusion.h"
#include "hakios_r953_k56_batt_power_vpn.h"
#include "hakios_r954_k57_standby_power.h"
#include "hakios_r956_k61_pwr_hud.h"
#include "hakios_r957_k63_subwatt.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void loader_log_putc(char c);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern void HakiosGPUStart(void);
extern void HakiosGPUStop(void);
extern int hakios_thermal_max_mc(void);
extern int hakios_thermal_gpu_mc(void);
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
extern bool hakios_fuxi_fb_is_display_sid(uint32_t sid) __attribute__((weak));

uint32_t gpu_log;

static int fuxi_say(const char *format, ...) __printflike(1, 2);

static int
fuxi_say(const char *format, ...)
{
	char line[384];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static void
settle(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
to_memory(vm_offset_t start, vm_size_t size)
{
	if (start == 0 || size == 0) {
		settle();
		return;
	}
	for (vm_offset_t line = start & ~(vm_offset_t)63; line < start + size; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	settle();
}

/* Explicit single-instruction MMIO (never store wzr to Qualcomm hyp-trapped registers). */
static uint32_t __attribute__((noinline))
rd32(vm_offset_t addr)
{
	uint32_t val;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (val) : "r" (addr) : "memory");
	return val;
}

static void __attribute__((noinline))
wr32(vm_offset_t addr, uint32_t val)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (val), "r" (addr) : "memory");
}

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)le16(p) | ((uint32_t)le16(p + 2) << 16);
}

/* ---- Physical windows (fuxi SM8550 DTB verified) ---------------------------------------------------- */

#define PHYS_GCC_GPU            0x00171000UL
#define SIZE_GCC_GPU            0x00001000UL
#define PHYS_GCC_VOTE           0x00152000UL
#define SIZE_GCC_VOTE           0x00001000UL
#define PHYS_GPUCC              0x03d90000UL
#define SIZE_GPUCC              0x0000a000UL
#define PHYS_SMMU               0x03da0000UL
#define SIZE_SMMU               0x00040000UL
#define PHYS_GMU                0x03d6a000UL
#define SIZE_GMU                0x00035000UL
#define PHYS_RSCC               0x03d50000UL
#define SIZE_RSCC               0x00010000UL
#define PHYS_PDC                0x0b280000UL
#define SIZE_PDC                0x00010000UL
#define PHYS_GPU                0x03d00000UL
#define SIZE_GPU                0x00040000UL
#define PHYS_CX_MISC            0x03d9e000UL
#define SIZE_CX_MISC            0x00001000UL
#define PHYS_CMD_DB             0x81c60000UL
#define SIZE_CMD_DB             0x00020000UL
#define PHYS_ZAP_MEM            0x9b09a000ULL
#define SIZE_ZAP_MEM            0x00002000ULL

/* GCC offsets inside PHYS_GCC_GPU (0x171000) and PHYS_GCC_VOTE (0x152000) */
#define GCC_GPU_CFG_AHB         0x004u
#define GCC_GPU_MEMNOC_GFX      0x010u
#define GCC_GPU_SNOC_DVM_GFX    0x018u
#define GCC_DDRSS_GPU_AXI       0x154u
#define GCC_GPLL0_VOTES         ((1u << 15) | (1u << 16))
#define CBCR_ENABLE             (1u << 0)
#define CBCR_CLK_OFF            (1u << 31)

/* GPUCC offsets (0x3d90000) */
#define CC_PLL0                 0x0000u
#define CC_PLL1                 0x1000u
#define PLL_MODE                0x00u
#define PLL_OPMODE              0x04u
#define PLL_L_VAL               0x10u
#define PLL_USER_CTL            0x18u
#define PLL_OUTCTRL             (1u << 0)
#define PLL_RESET_N             (1u << 2)
#define PLL_LOCK_DET            (1u << 31)
#define CC_SMMU_VOTE_CLK        0x7000u
#define CC_CXO_AON_CLK          0x9004u
#define CC_DEMET_CLK            0x900cu
#define CC_GX_GDSCR             0x905cu
#define CC_CX_GDSCR             0x9108u
#define CC_AHB_CLK              0x911cu
#define CC_CX_GMU_CLK           0x913cu
#define CC_CXO_CLK              0x9144u
#define CC_HUB_CX_INT_CLK       0x9148u
#define CC_GMU_RCGR             0x9318u
#define CC_HUB_RCGR             0x93ecu
#define CC_CX_GDS_HW_CTRL       0x953cu
#define GDSC_SW_COLLAPSE        (1u << 0)
#define GDSC_RETAIN_FF          (1u << 11)
#define GDSC_RETAIN_PERIPH      (1u << 13)
#define GDSC_RETAIN_MEM         (1u << 14)
#define GDSC_PWR_ON             (1u << 31)
#define RCG_UPDATE              (1u << 0)
#define RCG_ROOT_EN             (1u << 1)
#define RCG_ROOT_OFF            (1u << 31)
#define RCG_CFG_CLEAR           (0x1fu | (7u << 8) | (3u << 12) | (1u << 20))

/* GMU dword offsets converted to byte offsets inside PHYS_GMU (0x3d6a000) */
#define GMU_OFF(dword)          (((uint32_t)(dword) * 4u) - 0x6a000u)
#define REG_GMU_CM3_ITCM_START  0x1b400u
#define REG_GMU_CM3_DTCM_START  0x1c400u
#define REG_GMU_ICACHE_CONFIG   0x1f400u
#define REG_GMU_DCACHE_CONFIG   0x1f401u
#define REG_GMU_SYS_BUS_CONFIG  0x1f40fu
#define REG_GMU_CM3_SYSRESET    0x1f800u
#define REG_GMU_CM3_BOOT_CONFIG 0x1f801u
#define REG_GMU_CM3_FW_INIT_RES 0x1f81cu
#define REG_GMU_CM3_CFG         0x1f82du
#define REG_GMU_PWR_CNTR_EN     0x1f840u
#define REG_GMU_PWR_CNTR_SEL_1  0x1f842u
#define REG_GMU_PWR_CNTR_XO4_L  0x1f84cu
#define REG_GMU_PWR_CNTR_XO4_H  0x1f84du
#define REG_GMU_PWR_COL_KEEPALIVE 0x1f8c3u
#define REG_GMU_SPTPRAC_STATUS  0x1f8d0u
#define REG_GMU_RPMH_PWR_STATE  0x1f8ecu
#define REG_GMU_CX_FAL_INTF     0x1f8f0u
#define REG_GMU_CX_FALNEXT_INTF 0x1f8f1u
#define REG_GMU_HFI_CTRL_STATUS 0x1f980u
#define REG_GMU_HFI_QTBL_INFO   0x1f984u
#define REG_GMU_HFI_QTBL_ADDR   0x1f985u
#define REG_GMU_HFI_CTRL_INIT   0x1f986u
#define REG_GMU_G2H_INTR_CLR    0x1f991u
#define REG_GMU_G2H_INTR_INFO   0x1f992u
#define REG_GMU_G2H_INTR_MASK   0x1f993u
#define REG_GMU_H2G_INTR_SET    0x1f994u
#define REG_GMU_GENERAL_8       0x1f9cdu
#define REG_GMU_GENERAL_9       0x1f9ceu
#define REG_GMU_GENERAL_10      0x1f9cfu
#define REG_GMU_AO_IRQ_CLR      0x23b04u
#define REG_GMU_AO_IRQ_STATUS   0x23b05u
#define REG_GMU_AO_IRQ_MASK     0x23b06u
#define REG_GMU_RSCC_CTRL_REQ   0x23b07u
#define REG_GMU_RSCC_CTRL_ACK   0x23b08u
#define REG_GMU_CGC_MODE_CNTL   0x23b09u
#define REG_GMU_CGC_DELAY_CNTL  0x23b0au
#define REG_GMU_CGC_HYST_CNTL   0x23b0bu
#define REG_GMU_AO_CX_BUSY      0x23b0cu
#define REG_GMU_AO_FENCE_CTRL   0x23b10u
#define REG_GMU_AHB_FENCE_RNG0  0x23b11u
#define REG_GMU_AHB_FENCE_STAT  0x23b13u
#define REG_GMU_AHB_FENCE_CLR   0x23b14u
#define REG_GMU_RBBM_UNMASKED   0x23b15u
#define GMU_AO_FATAL_MASK       0x29u
#define GMU_CM3_FATAL_MASK      0x800000u

/* RSCC & CX_MISC offsets */
#define RSCC_STATUS0_DRV0       (0x004u * 4u)
#define RSCC_SEQ_BUSY_DRV0      (0x101u * 4u)
#define RSCC_ASLEEP_BIT         (1u << 16)
#define CX_MISC_TCM_RET_CNTL    (0x039u * 4u)

/* SMMU offsets */
#define SMMU_SCR0               0x000u
#define SMMU_IDR0               0x020u
#define SMMU_IDR1               0x024u
#define SMMU_IDR2               0x028u
#define SMMU_SGFSR              0x048u
#define SMMU_SMR(n)             (0x800u + 4u * (n))
#define SMMU_S2CR(n)            (0xc00u + 4u * (n))
#define SMMU_CBAR(n)            (4u * (n))
#define SMMU_CBA2R(n)           (0x800u + 4u * (n))
#define SMMU_CB_SCTLR           0x000u
#define SMMU_CB_ACTLR           0x004u
#define SMMU_CB_TCR2            0x010u
#define SMMU_CB_TTBR0           0x020u
#define SMMU_CB_TTBR1           0x028u
#define SMMU_CB_TCR             0x030u
#define SMMU_CB_MAIR0           0x038u
#define SMMU_CB_MAIR1           0x03cu
#define SMMU_CB_FSR             0x058u
#define SMMU_CB_FAR             0x060u
#define SMMU_CB_FSYNR0          0x068u
#define SMMU_CB_FSYNR1          0x06cu
#define A740_RB_MRT0_BASE       0x08825u
#define A740_RB_DEPTH_BUF_BASE  0x08875u
#define A740_VFD_FETCH0_BASE    0x0a010u
#define A740_SP_VS_TEX_BASE     0x0a8a8u
#define A740_SP_PS_TEX_BASE     0x0a9e4u
#define A740_SP_GFX_UAV_BASE    0x0ab1au
#define SMMU_CB_TLBIASID        0x610u
#define SMMU_CB_TLBIALL         0x618u
#define SMMU_CB_TLBSYNC         0x7f0u
#define SMMU_CB_TLBSTATUS       0x7f4u
#define SMMU_S2CR_FAULT         (2u << 16)
#define SMMU_FSR_ALL            0xc00001feu

/* A740 GPU dword registers */
#define A740_RBBM_GBIF_QOS      0x00011u
#define A740_RBBM_GBIF_HALT     0x00016u
#define A740_RBBM_GBIF_HALT_ACK 0x00017u
#define A740_RBBM_HANG_INT_CNTL 0x0001fu
#define A740_RBBM_INT_CLEAR_CMD 0x00037u
#define A740_RBBM_INT_0_MASK    0x00038u
#define A740_RBBM_SW_RESET_CMD  0x00043u
#define A740_RBBM_CLOCK_CNTL    0x000aeu
#define A740_RBBM_INT_0_STATUS  0x00201u
#define A740_RBBM_STATUS        0x00210u
#define A740_RBBM_STATUS3       0x00213u
#define A740_RBBM_PERFCTR_CNTL  0x00500u
#define A740_RBBM_GPU_BUSY_MASK 0x0050bu
#define A740_RBBM_SRAM_INIT_CMD 0x0050eu
#define A740_RBBM_SRAM_INIT_ST  0x0050fu
#define A740_RBBM_NC_MODE_CNTL  0x00534u
#define A740_CP_RB_BASE         0x00800u
#define A740_CP_RB_CNTL         0x00802u
#define A740_CP_RB_RPTR_ADDR    0x00804u
#define A740_CP_RB_RPTR         0x00806u
#define A740_CP_RB_WPTR         0x00807u
#define A740_CP_SQE_CNTL        0x00808u
#define A740_CP_HW_FAULT        0x00821u
#define A740_CP_INT_STATUS      0x00823u
#define A740_CP_PROTECT_STATUS  0x00824u
#define A740_CP_SQE_INSTR_BASE  0x00830u
#define A740_CP_APRIV_CNTL      0x00844u
#define A740_CP_PROTECT_CNTL    0x0084fu
#define A740_CP_PROTECT         0x00850u
#define A740_CP_SCRATCH_REG2    0x00885u
#define A740_CP_IB1_BASE        0x00928u
#define A740_CP_IB1_REM_SIZE    0x0092au
#define A740_CP_IB2_BASE        0x0092bu
#define A740_CP_IB2_REM_SIZE    0x0092du
#define A740_CP_ALWAYS_ON_CNTR  0x00980u
#define A740_CP_AHB_CNTL        0x0098du
#define A740_CP_APERTURE_HOST   0x00a00u
#define A740_CP_BV_RB_RPTR_ADDR 0x00a98u
#define A740_CP_BV_APRIV_CNTL   0x00ad0u
#define A740_CP_LPAC_APRIV_CNTL 0x00b31u
#define A740_UCHE_MODE_CNTL     0x00e01u
#define A740_UCHE_WT_BASE       0x00e07u
#define A740_UCHE_TRAP_BASE     0x00e09u
#define A740_UCHE_GMEM_MIN      0x00e0bu
#define A740_UCHE_GMEM_MAX      0x00e0du
#define A740_UCHE_UNKNOWN_0E10  0x00e10u
#define A740_UCHE_UNKNOWN_0E11  0x00e11u
#define A740_UCHE_UNKNOWN_0E12  0x00e12u
#define A740_UCHE_CACHE_WAYS    0x00e17u
#define A740_UCHE_CLIENT_PF     0x00e19u
#define A740_UCHE_GBIF_GX_CFG   0x00e3au
#define A740_UCHE_CMDQ_CONFIG   0x00e3cu
#define A740_GBIF_QSB_SIDE0     0x03c03u
#define A740_GBIF_HALT          0x03c45u
#define A740_GBIF_HALT_ACK      0x03c46u
#define A740_GRAS_DBG_ECO_CNTL  0x08600u
#define A740_GRAS_NC_MODE_CNTL  0x08602u
#define A740_RB_CCU_DBG_ECO     0x08e06u
#define A740_RB_NC_MODE_CNTL    0x08e08u
#define A740_RB_CMP_DBG_ECO     0x08e28u
#define A740_VPC_DBG_ECO_CNTL   0x09600u
#define A740_PC_MODE_CNTL       0x09804u
#define A740_PC_DBG_ECO_CNTL    0x09e00u
#define A740_PC_UNKNOWN_9E24    0x09e24u
#define A740_VFD_DBG_ECO_CNTL   0x0a600u
#define A740_SP_DBG_ECO_CNTL    0x0ae00u
#define A740_SP_NC_MODE_CNTL    0x0ae02u
#define A740_SP_CHICKEN_BITS    0x0ae03u
#define A740_SP_CHICKEN_BITS_1  0x0ae08u
#define A740_SP_CHICKEN_BITS_2  0x0ae09u
#define A740_SP_CHICKEN_BITS_3  0x0ae0au
#define A740_SP_HLSQ_TIMEOUT_DP 0x0ae6bu
#define A740_TPL1_DBG_ECO_CNTL  0x0b600u
#define A740_TPL1_DBG_ECO_CNTL1 0x0b602u
#define A740_TPL1_NC_MODE_CNTL  0x0b604u
#define A740_TPL1_BICUBIC_TBL0  0x0b608u
#define A740_SECVID_TSB_BASE    0x0f800u
#define A740_SECVID_TSB_SIZE    0x0f802u
#define A740_SECVID_TSB_CNTL    0x0f803u

/* A740 PM4 opcodes */
#define PM4_NOP                 0x10u
#define PM4_WAIT_MEM_WRITES     0x12u
#define PM4_WAIT_TIMESTAMP      0x14u
#define PM4_THREAD_CONTROL      0x17u
#define PM4_RESET_CTX_STATE     0x1fu
#define PM4_WAIT_FOR_IDLE       0x26u
#define PM4_WAIT_REG_MEM        0x3cu
#define PM4_MEM_WRITE           0x3du
#define PM4_REG_TO_MEM          0x3eu
#define PM4_INDIRECT_BUFFER     0x3fu
#define PM4_EVENT_WRITE7        0x46u
#define PM4_ME_INIT             0x48u
#define PM4_SET_MARKER          0x65u
#define PM4_SET_SECURE_MODE     0x66u
#define PM4_MEMCPY              0x75u

#define A740_CHIP_ID            0x43050a01ULL
#define A740_GMU_FW_CHIP_ID     0x07020100u
#define A740_GMEM_BASE          0x01000000ULL
#define A740_GMEM_SIZE          (3u * 1024u * 1024u)

/* GPU SMMU fixed kernel IOVAs (below A740 16 MiB GMEM window) */
#define GPU_SQE_IOVA            0x00100000ULL
#define GPU_SQE_SIZE            0x00014000u
#define GPU_RING_IOVA           0x00200000ULL
#define GPU_RING_SIZE           0x00008000u
#define GPU_RING_WORDS          (GPU_RING_SIZE / 4u)
#define GPU_MEMPTRS_IOVA        0x00300000ULL
#define GPU_PWRUP_IOVA          0x00301000ULL
#define GPU_SCRATCH_IOVA        0x00302000ULL
#define GPU_COH_SRC_IOVA        0x00310000ULL
#define GPU_COH_DST_IOVA        0x00314000ULL
#define GPU_COH_TEST_SIZE       16384u
#define GPU_CLIENT_VA_START     0x20000000ULL
#define GPU_CLIENT_VA_SIZE      0xe0000000ULL
#define GPU_CLIENT_VA_LOW4G_END 0x100000000ULL
#define GPU_CLIENT_VA_SIZE_K34  0x1e0000000ULL  /* r896 K34A: 7.5 GiB [0x20000000..0x200000000) in 39-bit SMMU */
#define GPU_IOVA_HUGE_THRESHOLD (16ULL << 20)   /* r896 K34A: >=16 MiB huge textures segregated into [4G..8G) */
#define GPU_TIMES_OFF           0x200u
#define GPU_TIMES_COUNT         64u

/* GMU SMMU fixed IOVAs */
#define GMU_ITCM_BASE           0x00000000u
#define GMU_DTCM_BASE           0x10004000u
#define GMU_TCM_SIZE            0x00004000u
#define GMU_DUMMY_IOVA          0x60000000u
#define GMU_DUMMY_SIZE          0x00004000u
#define GMU_LOG_IOVA            0x60004000u
#define GMU_LOG_SIZE            0x00004000u
#define GMU_HFI_IOVA            0x60008000u
#define GMU_DEBUG_IOVA          0x60400000u
#define GMU_DEBUG_SIZE          0x00007000u
#define GMU_SID                 5u
#define GMU_SMR_SLOT            2u
#define GMU_BANK                1u
#define GMU_ASID                1u
#define CORE_BANK               0u
#define CORE_ASID               2u

/* A740 HWCG table (54 entries, a6xx_catalog.c a740_hwcg) */
static const uint32_t a740_hwcg[][2] = {
	{ 0x000b0, 0x02222222 }, { 0x000b4, 0x22022222 }, { 0x000bc, 0x003cf3cf }, { 0x000b8, 0x00000080 },
	{ 0x000c0, 0x22222220 }, { 0x000c4, 0x22222222 }, { 0x000c8, 0x22222222 }, { 0x000cc, 0x00222222 },
	{ 0x000e0, 0x77777777 }, { 0x000e4, 0x77777777 }, { 0x000e8, 0x77777777 }, { 0x000ec, 0x00077777 },
	{ 0x000d0, 0x11111111 }, { 0x000d4, 0x11111111 }, { 0x000d8, 0x11111111 }, { 0x000dc, 0x00011111 },
	{ 0x0010b, 0x22222222 }, { 0x0010c, 0x00222222 }, { 0x00110, 0x00000444 }, { 0x0010f, 0x00000222 },
	{ 0x000f0, 0x22222222 }, { 0x000f4, 0x01002222 }, { 0x000f8, 0x00002220 }, { 0x00100, 0x44000f00 },
	{ 0x00104, 0x25222022 }, { 0x00105, 0x00555555 }, { 0x00106, 0x00000011 }, { 0x00107, 0x00440044 },
	{ 0x00108, 0x04222222 }, { 0x00286, 0x00000222 }, { 0x00285, 0x00222222 }, { 0x00114, 0x02222223 },
	{ 0x00111, 0x00222222 }, { 0x00288, 0x00222222 }, { 0x00287, 0x00002222 }, { 0x0010a, 0x00000000 },
	{ 0x00116, 0x04104004 }, { 0x00113, 0x00000000 }, { 0x00109, 0x00000000 }, { 0x00115, 0x00000200 },
	{ 0x00112, 0x00000000 }, { 0x0011b, 0x00002222 }, { 0x0011c, 0x00000000 }, { 0x0011d, 0x00000000 },
	{ 0x00284, 0x55555552 }, { 0x0012f, 0x00000000 }, { 0x00260, 0x00000222 }, { 0x000ae, 0x8aa8aa82 },
	{ 0x00533, 0x00000182 }, { 0x00044, 0x00000000 }, { 0x00042, 0x00000000 }, { 0x00118, 0x00000222 },
	{ 0x00119, 0x00000111 }, { 0x0011a, 0x00000555 },
};

/* A740 CP_PROTECT table (46 entries, a6xx_catalog.c a730_protect) */
static const uint32_t a740_protect[][2] = {
	{  0, 0x13fc0000 }, {  1, 0x0160050b }, {  2, 0x8000050e }, {  3, 0x80000510 },
	{  4, 0x80000534 }, {  5, 0x027405fb }, {  6, 0x87a40699 }, {  7, 0x802008a0 },
	{  8, 0x809008ab }, {  9, 0x800408de }, { 10, 0x052c08e7 }, { 11, 0x81340900 },
	{ 12, 0x82c8098d }, { 13, 0x86f80a41 }, { 14, 0x80040df0 }, { 15, 0x80000e01 },
	{ 16, 0x80200e07 }, { 17, 0x830c3c00 }, { 18, 0x7ffc3cc4 }, { 19, 0x873c8630 },
	{ 20, 0x80008e00 }, { 21, 0x80008e08 }, { 22, 0x807c8e50 }, { 23, 0x8a008e80 },
	{ 24, 0x876c9624 }, { 25, 0x80009e40 }, { 26, 0x80349e64 }, { 27, 0x861c9e78 },
	{ 28, 0x873ca630 }, { 29, 0x8000ae02 }, { 30, 0x803cae50 }, { 31, 0x800cae66 },
	{ 32, 0x800cae6f }, { 33, 0x800cb604 }, { 34, 0xbffcec00 }, { 35, 0x7ffcfc00 },
	{ 36, 0x814d8400 }, { 37, 0x00118454 }, { 38, 0xfffd8459 }, { 39, 0xfffda459 },
	{ 40, 0xfffdc459 }, { 41, 0x910df400 }, { 42, 0x01edf844 }, { 43, 0x8001f860 },
	{ 44, 0x80a9f878 }, { 47, 0x8001f8c0 },
};

/* A740 power-up register list (19 entries: a7xx_pwrup_reglist + UCHE 0x0e10..0x0e12) */
static const uint32_t a740_pwrup_regs[] = {
	0x00e09, 0x00e0a, 0x00e07, 0x00e08, 0x00e0b, 0x00e0c, 0x00e0d, 0x00e0e,
	0x00e10, 0x00e11, 0x00e12,
	0x00e17, 0x00e01, 0x08e08, 0x08e28, 0x08e50, 0x00e3a, 0x00e19, 0x0b602,
};

/*
 * A740 static IFPC-only restore register list (71 entries, total core_pwrup = 760B <= 4096B):
 *   TPL1/SP/GRAS/VPC/PC/VFD/RB_CCU Mesa 26.2 a740_raw_magic_regs (prevents 1.5ms GMU IFPC
 *   collapse from resetting TPL1_DBG_ECO_CNTL / SP_CHICKEN_BITS* / RB_CCU_DBG_ECO back to 0),
 *   TPL1_BICUBIC_WEIGHTS_TABLE(0..4), RBBM_PERFCTR_CNTL, TPL1_NC_MODE_CNTL,
 *   SP_NC_MODE_CNTL, CP_DBG_ECO_CNTL, CP_PROTECT_CNTL, CP_PROTECT(0..47).
 */
static const uint32_t a740_ifpc_regs[] = {
	0x0b600, 0x0ae00, 0x0ae03, 0x0ae08, 0x0ae09, 0x0ae6b,
	0x09804, 0x09e00, 0x09e24, 0x0a600, 0x08600, 0x08e06, 0x09600,
	0x0b608, 0x0b609, 0x0b60a, 0x0b60b, 0x0b60c,
	0x00500, 0x0b604, 0x0ae02, 0x00843, 0x0084f,
	0x00850, 0x00851, 0x00852, 0x00853, 0x00854, 0x00855, 0x00856, 0x00857,
	0x00858, 0x00859, 0x0085a, 0x0085b, 0x0085c, 0x0085d, 0x0085e, 0x0085f,
	0x00860, 0x00861, 0x00862, 0x00863, 0x00864, 0x00865, 0x00866, 0x00867,
	0x00868, 0x00869, 0x0086a, 0x0086b, 0x0086c, 0x0086d, 0x0086e, 0x0086f,
	0x00870, 0x00871, 0x00872, 0x00873, 0x00874, 0x00875, 0x00876, 0x00877,
	0x00878, 0x00879, 0x0087a, 0x0087b, 0x0087c, 0x0087d, 0x0087e, 0x0087f,
};

/* SM8550 RSCC / PDC initialization writes (ShengGmuSource.h, fuxi DTB verified) */
static const struct {
	uint8_t is_pdc;
	uint32_t off;
	uint32_t val;
} sm8550_rsc_setup[] = {
	{ 0, 0x010, 0x01000000 }, { 0, 0x02c, 0x00000001 }, { 0, 0x038, 0x00000000 },
	{ 0, 0x034, 0x00000000 }, { 0, 0x040, 0x00000000 }, { 0, 0x03c, 0x00000000 },
	{ 0, 0x048, 0x80000021 }, { 0, 0x044, 0x00000000 }, { 0, 0x400, 0x00000000 },
	{ 0, 0x020, 0x00004520 }, { 0, 0x024, 0x00004510 }, { 0, 0x028, 0x00004514 },
	{ 0, 0x550, 0xeaaae5a0 }, { 0, 0x554, 0xe1a1ebab }, { 0, 0x558, 0xa2e0a581 },
	{ 0, 0x55c, 0xecac82e2 }, { 0, 0x560, 0x0020edad },
	{ 1, 0x4520, 0x00000000 }, { 1, 0x4500, 0x80000001 },
};

/* Fuxi stock qcom,gpu-pwrlevels-1 / mainline sm8550.dtsi OPPs (safe on all SM8550 speed bins) */
static const struct {
	uint32_t khz;
	uint32_t level;
	uint32_t kbps;
} fuxi_gpu_opps[] = {
	{      0,   0,        0 },
	{ 220000,  52,  2136718 },
	{ 295000,  56,  6074218 },
	{ 348000,  60,  6074218 },
	{ 401000,  64,  6074218 },
	{ 475000,  80,  6074218 },
	{ 550000, 128, 10687500 }, /* r697: 提升至 10.69 GB/s，彻底消除 76°C 降档 OPP 6 时的 -43.2% 带宽悬崖 */
	{ 615000, 144, 10687500 },
	{ 680000, 192, 16500000 },
};
#define FUXI_GPU_OPP_COUNT      (sizeof(fuxi_gpu_opps) / sizeof(fuxi_gpu_opps[0]))

static const uint32_t fuxi_bw_table[] = { 0, 2136718, 6074218, 10687500, 16500000 };
#define FUXI_BW_COUNT           (sizeof(fuxi_bw_table) / sizeof(fuxi_bw_table[0]))

static const struct {
	uint32_t khz;
	uint32_t level;
} fuxi_gmu_opps[] = {
	{      0,   0 },
	{ 220000,  64 },
	{ 550000, 128 },
};
#define FUXI_GMU_OPP_COUNT      (sizeof(fuxi_gmu_opps) / sizeof(fuxi_gmu_opps[0]))

/* ---- Driver state ----------------------------------------------------------------------------------- */

static vm_offset_t va_gcc_gpu, va_gcc_vote, va_gpucc, va_smmu, va_gmu, va_rscc, va_pdc, va_gpu, va_cx_misc;
static uint32_t smmu_page, smmu_pages, smmu_banks, smmu_smrs, smmu_exids, smmu_oas_code;
static bool cx_powered, gmu_smmu_on, gmu_running, gmu_hfi_up, rsc_awake, oob_gpu_set;
static bool core_smmu_on, core_running, zap_loaded, gpu_kept, core_stuck, cx_stopped;
static bool gpu_ifpc_want = true, gpu_ifpc_hfi_ok, gpu_ifpc_active;
static uint32_t gpu_ifpc_hits;
static bool gpu_ifpc_ka_held;           /* r821: 高帧率活跃期动态持 GMU OOB 保活 GX/UCHE 1MB L2 */
static uint32_t gpu_ifpc_ka_cycles;     /* r821: 动态 L2 保活切换次数遥测 */
static LCK_GRP_DECLARE(gmu_oob_lck_grp, "fuxi-adreno-oob");
static LCK_MTX_DECLARE(gmu_oob_lock, &gmu_oob_lck_grp);
static uint32_t core_khz;
static uint32_t gpu_cur_opp, gpu_max_opp = 8u;
static int gpu_freq_mhz_sysctl, gpu_dvfs_scales_sysctl;
static volatile bool gpu_dvfs_stop, gpu_dvfs_running;
static uint32_t gpu_k31_eco = 1u;
static uint32_t gpu_k53_en = 1u;
static uint32_t gpu_k54_en = 1u;
static uint32_t gpu_k55_en = 1u;
static uint32_t gpu_k56_en = 1u;
static uint32_t gpu_k61_en = 1u;
static uint32_t gpu_k63_en = 1u;
static volatile uint32_t gpu_k63_dark_boost_skip = 0u;
static void __attribute__((noinline)) HAKIOS_K61_NOFP
k61b_gpu_classify_submit_nofp(uint64_t submit_words, uint32_t win_cnt,
    uint64_t win_words, uint32_t ewma_work_us, uint32_t cur_busy_pct,
    bool *out_heavy, bool *out_burst)
{
	hakios_k61_gpu_classify_submit(submit_words, win_cnt, win_words,
	    ewma_work_us, cur_busy_pct, out_heavy, out_burst);
}
static uint32_t gpu_k57_standby_en = 1u;
static uint32_t gpu_k57_lit_eco_en = 0u;
static uint32_t gpu_k57_cx_sleep_en = 0u;
static uint32_t gpu_k57_wakeup_en = 1u;
static bool gpu_k57_bw0_supported = true;
static volatile uint32_t gpu_k57_bw0_active = 0u;
static volatile uint32_t gpu_k57_bw0_hits = 0u;
static uint32_t gpu_cur_bw = 1u;
static LCK_GRP_DECLARE(gpu_cx_lck_grp, "fuxi-adreno-cx");
static LCK_MTX_DECLARE(gpu_cx_lock, &gpu_cx_lck_grp);
static volatile uint32_t gpu_cx_sleeping = 0u;
static volatile uint32_t gpu_cx_sleep_armed = 1u;
static volatile uint32_t gpu_cx_wake_dead = 0u;
static volatile uint32_t gpu_submit_inflight = 0u;
static volatile uint32_t gpu_tlb_inflight = 0u;
static volatile uint32_t gpu_cx_sleeps = 0u;
static volatile uint32_t gpu_cx_wakes = 0u;
static volatile uint32_t gpu_cx_errs = 0u;
static bool gpu_cx_sleep_ready = false;
static bool gpu_gmu_bufs_allocated = false;
static const uint8_t *gpu_saved_gmu_fw = NULL;
static uint64_t gpu_saved_gmu_fw_size = 0ULL;
static struct hfi_tables gpu_saved_tables;
static vm_offset_t gpu_va_zap_low4g = 0;
static vm_offset_t gpu_va_zap_hi16k = 0;
static vm_offset_t gpu_va_zap_mem = 0;
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
extern void hakios_rpmh_standby_ensure_awake(void) __attribute__((weak));
extern void hakios_rpmh_k57_lift_cx_nom(void) __attribute__((weak));
static bool gpu_cx_sleep_enter(void) __attribute__((noinline));
static bool gpu_cx_ensure_awake(const char *why) __attribute__((noinline));
static uint32_t gpu_dvfs_wake;

void hakios_gpu_k57_stats(uint32_t *bw0_active, uint32_t *bw0_hits);
void
hakios_gpu_k57_stats(uint32_t *bw0_active, uint32_t *bw0_hits)
{
	if (bw0_active != NULL) {
		*bw0_active = os_atomic_load(&gpu_k57_bw0_active, relaxed);
	}
	if (bw0_hits != NULL) {
		*bw0_hits = os_atomic_load(&gpu_k57_bw0_hits, relaxed);
	}
}

void hakios_gpu_k57_cx_stats(uint32_t *sleeping, uint32_t *sleeps, uint32_t *wakes, uint32_t *errs);
void HAKIOS_K57_NOFP
hakios_gpu_k57_cx_stats(uint32_t *sleeping, uint32_t *sleeps, uint32_t *wakes, uint32_t *errs)
{
	if (sleeping != NULL) {
		*sleeping = os_atomic_load(&gpu_cx_sleeping, relaxed);
	}
	if (sleeps != NULL) {
		*sleeps = os_atomic_load(&gpu_cx_sleeps, relaxed);
	}
	if (wakes != NULL) {
		*wakes = os_atomic_load(&gpu_cx_wakes, relaxed);
	}
	if (errs != NULL) {
		*errs = os_atomic_load(&gpu_cx_errs, relaxed);
	}
}

void hakios_gpu_k57_on_panel_wake(void);
void HAKIOS_K57_NOFP
hakios_gpu_k57_on_panel_wake(void)
{
	if (os_atomic_load(&gpu_cx_sleeping, acquire) != 0u &&
	    os_atomic_load(&gpu_dvfs_running, acquire) &&
	    ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&gpu_dvfs_wake);
	}
}
static volatile uint32_t gpu_k53_last_work_us = 0u;
static volatile uint32_t gpu_k54_ewma_work_us = 0u;

uint32_t hakios_gpu_ewma_work_us(void);
uint32_t HAKIOS_K54_NOFP
hakios_gpu_ewma_work_us(void)
{
	return os_atomic_load(&gpu_k54_ewma_work_us, relaxed);
}

static void __attribute__((noinline)) HAKIOS_K54_NOFP
k54b_gpu_classify_submit_nofp(uint64_t submit_words, uint32_t win_cnt,
    uint64_t win_words, uint32_t ewma_work_us, uint32_t cur_busy_pct,
    bool *out_heavy, bool *out_burst)
{
	hakios_k54_gpu_classify_submit(submit_words, win_cnt, win_words,
	    ewma_work_us, cur_busy_pct, out_heavy, out_burst);
}

static void __attribute__((noinline)) HAKIOS_K53_NOFP
k53b_gpu_classify_submit_nofp(uint64_t submit_words, uint32_t win_cnt,
    uint64_t win_words, uint32_t last_work_us, uint32_t cur_busy_pct,
    bool *out_heavy, bool *out_burst)
{
	hakios_k53_gpu_classify_submit(submit_words, win_cnt, win_words,
	    last_work_us, cur_busy_pct, out_heavy, out_burst);
}
static uint32_t gpu_dvfs_wake;
static volatile uint64_t gpu_last_submit_at;
static volatile uint64_t gpu_anim_boost_until;
static volatile uint64_t gpu_touch_boost_until;
static volatile uint64_t gpu_burst_boost_until;
static volatile uint64_t gpu_heavy_boost_until;
static uint64_t gpu_burst_win_start;
static uint32_t gpu_burst_win_cnt;
static uint64_t gpu_burst_win_words;
static volatile uint32_t gpu_submit_seq;
static volatile uint64_t gpu_dvfs_work_ticks;
static volatile uint32_t gpu_dvfs_busy_pct;
static bool gpu_io_coherent;
static uint32_t ring_wptr, gpu_fence, gpu_timed, gpu_timed_count;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, gpu_freq_mhz, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_freq_mhz_sysctl, 0,
    "current Adreno 740 GPU frequency in MHz");
SYSCTL_INT(_kern_hakios, OID_AUTO, gpu_dvfs_scales, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_dvfs_scales_sysctl, 0,
    "number of dynamic Adreno 740 GMU HFI DVFS transitions");
static uint32_t gpu_timed_by[7];
static uint64_t gpu_ticks;
/* 默认开启 PM4_WAIT_FOR_IDLE 排空确保 CCU_INVALIDATE 顺序与缓存一致性（杜绝字体微闪，可由 gpu_exact=0 覆盖） */
static uint32_t gpu_exact = 1;
static bool ring_reset_pending = true;

/* SMMU 3-level 4K page table space (supports 32-bit or 39-bit VA starting at L1) */
#define PTE_TABLE               3ULL
#define PTE_PAGE                3ULL
#define PTE_ATTR_WBWA           (1ULL << 2)     /* SMMU_CB_MAIR0 AttrIndx=1 -> 0xff Normal WBWA */
#define PTE_UNPRIV              (1ULL << 6)
#define PTE_RO                  (1ULL << 7)
#define PTE_SH_OUTER            (2ULL << 8)
#define PTE_SH_INNER            (3ULL << 8)
#define PTE_AF                  (1ULL << 10)
#define PTE_NG                  (1ULL << 11)
#define PTE_XN                  (3ULL << 53)
#define PTE_ADDR_MASK           0x0000fffffffff000ULL
#define PTE_GMU_EXEC            (PTE_SH_OUTER | PTE_AF | PTE_NG)
#define PTE_GMU_DATA            (PTE_SH_OUTER | PTE_AF | PTE_NG | PTE_XN)
#define PTE_CORE_RW             (PTE_SH_OUTER | PTE_AF | PTE_NG | PTE_UNPRIV)
#define PTE_CORE_RO             (PTE_CORE_RW | PTE_RO)
#define PTE_CORE_COH_RW         (PTE_SH_INNER | PTE_ATTR_WBWA | PTE_AF | PTE_NG | PTE_UNPRIV)
#define PTE_CORE_COH_RO         (PTE_CORE_COH_RW | PTE_RO)

#define MAX_SPACE_TABLES        4096u  /* r896 K34A: 4096 x 2 MiB = 8 GiB VA capacity */

struct smmu_space {
	const char *name;
	uint32_t bank;
	uint32_t asid;
	uint32_t input_bits;
	uint32_t table_count;
	uint64_t *root;
	struct {
		uint64_t phys;
		uint64_t *table;
		bool changed;
	} tables[MAX_SPACE_TABLES];
	uint16_t dirty_list[MAX_SPACE_TABLES];  /* r896 K34B: O(dirty) space_commit queue */
	uint32_t dirty_count;
	uint64_t *last_l1_entry;
	uint64_t *last_l2_table;
	uint64_t *last_l2_entry;
	uint64_t *last_l3_table;
	uint32_t last_changed;
};

struct gpu_buf {
	uint64_t iova;
	uint32_t size;
	vm_offset_t kva;
	vm_offset_t wcva;       /* optional single-page or contiguous WC mapping */
};

static struct smmu_space gmu_space = { .name = "gmu", .bank = GMU_BANK, .asid = GMU_ASID, .input_bits = 32 };
static struct smmu_space core_space = { .name = "gpu", .bank = CORE_BANK, .asid = CORE_ASID, .input_bits = 39 };

static struct gpu_buf gmu_fw_bufs[8];
static uint32_t gmu_fw_buf_count;
static struct gpu_buf gmu_dummy, gmu_log, gmu_debug;
static struct gpu_buf gmu_hfi_pages[4];  /* 4 separate 4K pages: hdr, q0, q1, q2 -> always contiguous individually */
static volatile uint32_t *hfi_hdr, *hfi_q[3];
static uint32_t hfi_seq;

static struct gpu_buf core_sqe, core_ring, core_memptrs, core_pwrup, core_scratch;

#define GPU_FREE_MAX 8192u
#define GPU_IOVA_LARGE_THRESHOLD (1ULL << 20)

static struct {
	uint64_t start, size;
} gpu_free[GPU_FREE_MAX];
static uint32_t gpu_free_count;
static uint32_t gpu_k34_iova = 1u;
static uint64_t gpu_va_end = GPU_CLIENT_VA_START + GPU_CLIENT_VA_SIZE;

/* ---- SMMU page table management --------------------------------------------------------------------- */

static uint64_t *
space_alloc_table(struct smmu_space *s)
{
	vm_offset_t va = 0;

	if (s->table_count >= MAX_SPACE_TABLES) {
		return NULL;
	}
	if (kmem_alloc(kernel_map, &va, 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	const uint32_t idx = s->table_count;
	s->tables[idx].phys = kvtophys(va);
	s->tables[idx].table = (uint64_t *)va;
	s->tables[idx].changed = true;
	if (s->dirty_count < MAX_SPACE_TABLES) {
		s->dirty_list[s->dirty_count++] = (uint16_t)idx;
	}
	s->table_count++;
	return (uint64_t *)va;
}

static inline void
space_mark_idx_dirty(struct smmu_space *s, uint32_t idx)
{
	if (!s->tables[idx].changed) {
		s->tables[idx].changed = true;
		if (s->dirty_count < MAX_SPACE_TABLES) {
			s->dirty_list[s->dirty_count++] = (uint16_t)idx;
		}
	}
}

static void
space_mark_changed(struct smmu_space *s, const uint64_t *entry)
{
	if (s->last_changed < s->table_count &&
	    (uintptr_t)entry - (uintptr_t)s->tables[s->last_changed].table < 4096) {
		space_mark_idx_dirty(s, s->last_changed);
		return;
	}
	for (uint32_t i = s->table_count; i-- > 0;) {
		if ((uintptr_t)entry - (uintptr_t)s->tables[i].table < 4096) {
			space_mark_idx_dirty(s, i);
			s->last_changed = i;
			return;
		}
	}
}

static void
space_commit(struct smmu_space *s)
{
	/* r896 K34B: O(dirty) flush eliminates per-BO 2048..4096 linear scan under gGPULock */
	for (uint32_t k = 0; k < s->dirty_count; k++) {
		const uint32_t i = s->dirty_list[k];
		if (i < s->table_count && s->tables[i].changed) {
			to_memory((vm_offset_t)s->tables[i].table, 4096);
			s->tables[i].changed = false;
		}
	}
	s->dirty_count = 0;
}

static uint64_t *
space_next(struct smmu_space *s, uint64_t *entry)
{
	if (*entry & 1ULL) {
		uint64_t target = *entry & PTE_ADDR_MASK;
		for (uint32_t i = 0; i < s->table_count; i++) {
			if (s->tables[i].phys == target) {
				return s->tables[i].table;
			}
		}
		return NULL;
	}
	uint64_t *tbl = space_alloc_table(s);
	if (tbl == NULL) {
		return NULL;
	}
	*entry = kvtophys((vm_offset_t)tbl) | PTE_TABLE;
	space_mark_changed(s, entry);
	return tbl;
}

static bool
space_map_page(struct smmu_space *s, uint64_t iova, uint64_t phys, uint64_t attr)
{
	uint64_t l1_mask = (1ULL << (s->input_bits - 30)) - 1ULL;

	if ((iova >> s->input_bits) != 0) {
		return false;
	}
	if (s->root == NULL && (s->root = space_alloc_table(s)) == NULL) {
		return false;
	}
	/* 1-entry L1->L2 缓存：避免每个 4KB 页映射都对 s->tables[] 做 O(N) 线性扫描 */
	uint64_t *l1e = &s->root[(iova >> 30) & l1_mask];
	uint64_t *l2;
	if (s->last_l1_entry == l1e && s->last_l2_table != NULL) {
		l2 = s->last_l2_table;
	} else {
		l2 = space_next(s, l1e);
		s->last_l1_entry = l1e;
		s->last_l2_table = l2;
	}
	if (l2 == NULL) {
		s->last_l1_entry = NULL;
		return false;
	}
	uint64_t *l2e = &l2[(iova >> 21) & 0x1ffu];
	uint64_t *l3;
	if (s->last_l2_entry == l2e && s->last_l3_table != NULL) {
		l3 = s->last_l3_table;
	} else {
		l3 = space_next(s, l2e);
		s->last_l2_entry = l2e;
		s->last_l3_table = l3;
	}
	if (l3 == NULL) {
		s->last_l2_entry = NULL;
		return false;
	}
	l3[(iova >> 12) & 0x1ffu] = (phys == 0 && attr == 0) ? 0ULL : (phys | attr | PTE_PAGE);
	space_mark_changed(s, l3);
	return true;
}

/* r896 K34B: Chunked 2 MiB L3 bulk mapper/unmapper (marks each L3 dirty once per 2 MiB chunk) */
static bool
space_map_range(struct smmu_space *s, uint64_t iova, uint64_t phys, uint64_t len, uint64_t attr, bool unmap)
{
	if (len == 0ULL || (iova & 4095ULL) != 0ULL || (len & 4095ULL) != 0ULL) {
		return false;
	}
	const uint64_t l1_mask = (1ULL << (s->input_bits - 30u)) - 1ULL;
	if (((iova + len - 4096ULL) >> s->input_bits) != 0ULL || iova + len < iova) {
		return false;
	}
	if (s->root == NULL && (s->root = space_alloc_table(s)) == NULL) {
		return false;
	}
	uint64_t off = 0ULL;
	while (off < len) {
		const uint64_t cur = iova + off;
		uint64_t *l1e = &s->root[(cur >> 30) & l1_mask];
		uint64_t *l2;
		if (s->last_l1_entry == l1e && s->last_l2_table != NULL) {
			l2 = s->last_l2_table;
		} else {
			l2 = space_next(s, l1e);
			s->last_l1_entry = l1e;
			s->last_l2_table = l2;
		}
		if (l2 == NULL) {
			s->last_l1_entry = NULL;
			return false;
		}
		uint64_t *l2e = &l2[(cur >> 21) & 0x1ffu];
		uint64_t *l3;
		if (s->last_l2_entry == l2e && s->last_l3_table != NULL) {
			l3 = s->last_l3_table;
		} else {
			l3 = space_next(s, l2e);
			s->last_l2_entry = l2e;
			s->last_l3_table = l3;
		}
		if (l3 == NULL) {
			s->last_l2_entry = NULL;
			return false;
		}
		const uint32_t start_idx = (uint32_t)((cur >> 12) & 0x1ffu);
		const uint64_t rem_pages = (len - off) >> 12;
		const uint32_t max_in_l3 = 512u - start_idx;
		const uint32_t cnt = (rem_pages < (uint64_t)max_in_l3) ? (uint32_t)rem_pages : max_in_l3;
		if (unmap) {
			for (uint32_t j = 0; j < cnt; j++) {
				l3[start_idx + j] = 0ULL;
			}
		} else {
			const uint64_t pbase = phys + off;
			const uint64_t flags = attr | PTE_PAGE;
			for (uint32_t j = 0; j < cnt; j++) {
				l3[start_idx + j] = (pbase + ((uint64_t)j << 12)) | flags;
			}
		}
		space_mark_changed(s, l3);
		off += (uint64_t)cnt << 12;
	}
	return true;
}

static bool
buf_alloc_map(struct smmu_space *s, struct gpu_buf *b, uint64_t iova, uint32_t size, uint64_t attr, bool want_wc)
{
	b->iova = iova;
	b->size = (size + 4095u) & ~4095u;
	b->kva = 0;
	b->wcva = 0;
	if (kmem_alloc(kernel_map, &b->kva, round_page(b->size), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	for (uint32_t off = 0; off < b->size; off += 4096u) {
		if (!space_map_page(s, iova + off, kvtophys(b->kva + off), attr)) {
			return false;
		}
	}
	to_memory(b->kva, b->size);
	if (want_wc) {
		uint64_t p0 = kvtophys(b->kva);
		bool contig = true;
		for (uint32_t off = 4096u; off < b->size; off += 4096u) {
			if (kvtophys(b->kva + off) != p0 + off) {
				contig = false;
				break;
			}
		}
		if (!contig) {
			return false;
		}
		b->wcva = ml_io_map_wcomb(p0, b->size);
		if (b->wcva == 0) {
			return false;
		}
	}
	return true;
}

static uint32_t
smmu_cb_off(uint32_t bank)
{
	return (smmu_pages + bank) * smmu_page;
}

static void
smmu_tlb_sync(uint32_t cb, uint32_t asid, bool all)
{
	settle();
	wr32(va_smmu + cb + (all ? SMMU_CB_TLBIALL : SMMU_CB_TLBIASID), all ? 0u : asid);
	wr32(va_smmu + cb + SMMU_CB_TLBSYNC, 0xffffffffu);
	settle();
	for (uint32_t i = 0; i < 2000; i++) {
		if ((rd32(va_smmu + cb + SMMU_CB_TLBSTATUS) & 1u) == 0) {
			break;
		}
		sleep_us(1);
	}
	settle();
}

extern void hakios_gpu_diag_iova(uint64_t far) __attribute__((weak));
extern void hakios_gpu_dump_iova(const char * tag, uint64_t iova, uint32_t beforeDw, uint32_t afterDw) __attribute__((weak));

static bool
smmu_check_fault(const struct smmu_space *s)
{
	uint32_t cb = smmu_cb_off(s->bank);
	uint32_t fsr = rd32(va_smmu + cb + SMMU_CB_FSR);

	if ((fsr & SMMU_FSR_ALL) == 0) {
		return false;
	}
	uint64_t far = ((uint64_t)rd32(va_smmu + cb + SMMU_CB_FAR + 4) << 32) | rd32(va_smmu + cb + SMMU_CB_FAR);
	uint32_t fsynr0 = rd32(va_smmu + cb + SMMU_CB_FSYNR0);
	uint32_t fsynr1 = rd32(va_smmu + cb + SMMU_CB_FSYNR1);
	fuxi_say("fuxi-adreno: SMMU fault on %s (bank %u): fsr=%#x far=%#llx fsynr0=%#x fsynr1=%#x(bid=%#x mid=%#x)\n",
	    s->name, s->bank, fsr, far, fsynr0, fsynr1, (fsynr1 >> 8) & 0xffu, fsynr1 & 0xffu);
	/* r818-120hz-lock: 仅故障发生瞬间溯源 far 归属 (活跃BO/宽限队列/近期unmap)，常态零开销 */
	if (s->bank == 0u && hakios_gpu_diag_iova != NULL) {
		hakios_gpu_diag_iova(far);
	}
	/* r816-gpu-decouple: 按 ARM SMMU v2 W1C 规范写清已记录的故障位，杜绝单次历史 fault 粘滞每分钟重复误报 */
	wr32(va_smmu + cb + SMMU_CB_FSR, fsr & SMMU_FSR_ALL);
	settle();
	return true;
}

static bool
smmu_attach_stream(uint32_t slot, uint32_t sid, uint32_t bank)
{
	uint32_t smr_val = (smmu_exids ? 0u : (1u << 31)) | sid;
	uint32_t s2cr_val = bank | (smmu_exids ? (1u << 10) : 0u);

	wr32(va_smmu + SMMU_S2CR(slot), bank);
	settle();
	wr32(va_smmu + SMMU_SMR(slot), smr_val);
	settle();
	if (smmu_exids) {
		wr32(va_smmu + SMMU_S2CR(slot), s2cr_val);
		settle();
	}
	uint32_t got_smr = rd32(va_smmu + SMMU_SMR(slot));
	uint32_t got_s2cr = rd32(va_smmu + SMMU_S2CR(slot));
	if (got_smr != smr_val || got_s2cr != s2cr_val) {
		fuxi_say("fuxi-adreno: SMMU stream attach mismatch slot=%u sid=%u bank=%u got smr=%#x s2cr=%#x\n",
		    slot, sid, bank, got_smr, got_s2cr);
		return false;
	}
	return true;
}

static void
smmu_fault_stream(uint32_t slot)
{
	wr32(va_smmu + SMMU_S2CR(slot), SMMU_S2CR_FAULT);
	settle();
	wr32(va_smmu + SMMU_SMR(slot), 0u);
	settle();
}

static bool
smmu_enable_space(struct smmu_space *s, bool set_actlr)
{
	uint32_t cb = smmu_cb_off(s->bank);
	uint64_t ttbr0 = s->tables[0].phys | ((uint64_t)s->asid << 48);
	uint64_t ttbr1 = (uint64_t)s->asid << 48;
	uint32_t tcr = (2u << 30) | (1u << 23) | 0x3500u | (64u - s->input_bits);
	uint32_t tcr2 = (7u << 15) | (1u << 4) | smmu_oas_code;
	uint32_t sctlr = 0x1167u; /* M | TRE | AFE | CFRE | CFIE | HUPCF | ASIDPNE */

	space_commit(s);
	wr32(va_smmu + cb + SMMU_CB_SCTLR, 0);
	settle();
	if (set_actlr) {
		uint32_t old_actlr = rd32(va_smmu + cb + SMMU_CB_ACTLR);
		wr32(va_smmu + cb + SMMU_CB_ACTLR, 0x301u); /* CMTLB | PREFETCH_DEEP, CPRE off (MMU-500 errata) */
		settle();
		smmu_tlb_sync(cb, s->asid, true);
		fuxi_say("fuxi-adreno: SMMU bank %u ACTLR %#x -> %#x\n", s->bank, old_actlr, rd32(va_smmu + cb + SMMU_CB_ACTLR));
	}
	wr32(va_smmu + smmu_page + SMMU_CBA2R(s->bank), 1u);
	wr32(va_smmu + smmu_page + SMMU_CBAR(s->bank), 0x1f300u);
	wr32(va_smmu + cb + SMMU_CB_TCR2, tcr2);
	wr32(va_smmu + cb + SMMU_CB_TCR, tcr);
	wr32(va_smmu + cb + SMMU_CB_TTBR0, (uint32_t)ttbr0);
	wr32(va_smmu + cb + SMMU_CB_TTBR0 + 4, (uint32_t)(ttbr0 >> 32));
	wr32(va_smmu + cb + SMMU_CB_TTBR1, (uint32_t)ttbr1);
	wr32(va_smmu + cb + SMMU_CB_TTBR1 + 4, (uint32_t)(ttbr1 >> 32));
	wr32(va_smmu + cb + SMMU_CB_MAIR0, 0x0000ff44u);
	wr32(va_smmu + cb + SMMU_CB_MAIR1, 0u);
	wr32(va_smmu + cb + SMMU_CB_FSR, SMMU_FSR_ALL);
	smmu_tlb_sync(cb, s->asid, false);
	wr32(va_smmu + cb + SMMU_CB_SCTLR, sctlr);
	settle();

	uint32_t got_sctlr = rd32(va_smmu + cb + SMMU_CB_SCTLR);
	uint32_t got_lo = rd32(va_smmu + cb + SMMU_CB_TTBR0);
	uint32_t got_hi = rd32(va_smmu + cb + SMMU_CB_TTBR0 + 4);
	if ((got_sctlr & 1u) == 0 || got_lo != (uint32_t)ttbr0 || got_hi != (uint32_t)(ttbr0 >> 32)) {
		fuxi_say("fuxi-adreno: SMMU bank %u enable failed: sctlr=%#x ttbr0=%#x:%#x\n",
		    s->bank, got_sctlr, got_hi, got_lo);
		return false;
	}
	fuxi_say("fuxi-adreno: SMMU bank %u (%s) enabled: sctlr=%#x tcr=%#x tcr2=%#x ttbr0=%#llx\n",
	    s->bank, s->name, got_sctlr, rd32(va_smmu + cb + SMMU_CB_TCR),
	    rd32(va_smmu + cb + SMMU_CB_TCR2), ttbr0);
	return true;
}

static void
smmu_disable_space(const struct smmu_space *s)
{
	uint32_t cb = smmu_cb_off(s->bank);

	wr32(va_smmu + cb + SMMU_CB_SCTLR, 0u);
	settle();
	smmu_tlb_sync(cb, s->asid, true);
}

/* ---- GPUCC clocks & CX GDSC (GpuPowerBoard.h verified) ---------------------------------------------- */

static bool
pll_configure(uint32_t base, uint32_t l_val, uint32_t alpha)
{
	static const uint32_t off[] = { 0x10, 0x14, 0x20, 0x24, 0x28, 0x18, 0x1c, 0x2c, 0x30, 0x34, 0x38 };
	const uint32_t val[] = {
		l_val | (0x44u << 16) | (0x44u << 24), alpha,
		0x20485699u, 0x00182261u, 0x82aa299cu, 0u, 5u, 0u, 3u, 0x9000u, 0x34u
	};

	for (unsigned i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
		if (val[i] != 0) {
			wr32(va_gpucc + base + off[i], val[i]);
		}
	}
	settle();
	wr32(va_gpucc + base + PLL_MODE, rd32(va_gpucc + base + PLL_MODE) & ~PLL_OUTCTRL);
	wr32(va_gpucc + base + PLL_OPMODE, 0u);
	wr32(va_gpucc + base + PLL_MODE, rd32(va_gpucc + base + PLL_MODE) | PLL_RESET_N);
	settle();
	return true;
}

static bool
rcg_set(uint32_t rcgr, uint32_t sel, uint32_t div)
{
	uint32_t cmd = rd32(va_gpucc + rcgr);
	bool ok = false;

	wr32(va_gpucc + rcgr, cmd | RCG_ROOT_EN);
	settle();
	for (unsigned i = 0; i < 500; i++) {
		cmd = rd32(va_gpucc + rcgr);
		if ((cmd & RCG_ROOT_OFF) == 0) {
			ok = true;
			break;
		}
		sleep_us(1);
	}
	if (!ok) {
		return false;
	}
	uint32_t cfg = rd32(va_gpucc + rcgr + 4);
	wr32(va_gpucc + rcgr + 4, (cfg & ~RCG_CFG_CLEAR) | (sel << 8) | div);
	wr32(va_gpucc + rcgr, cmd | RCG_UPDATE);
	settle();
	ok = false;
	for (unsigned i = 0; i < 500; i++) {
		cmd = rd32(va_gpucc + rcgr);
		if ((cmd & RCG_UPDATE) == 0) {
			ok = true;
			break;
		}
		sleep_us(1);
	}
	wr32(va_gpucc + rcgr, cmd & ~RCG_ROOT_EN);
	settle();
	return ok;
}

static void
cbcr_enable(vm_offset_t base, uint32_t off)
{
	uint32_t v = rd32(base + off);

	if ((v & CBCR_ENABLE) == 0) {
		wr32(base + off, v | CBCR_ENABLE);
		settle();
	}
}

/* ---- AOP Command DB & HFI table builders (ShengGmuCommandDb + AdrenoHfiVotes) ----------------------- */

struct cmd_db_res {
	const uint8_t *aux;
	uint32_t aux_len;
	uint32_t addr;
};

struct hfi_tables {
	uint32_t perf[58];
	uint32_t bw[159];
};

static bool
cmd_db_find(const uint8_t *db, const char name8[8], uint32_t expected_slave, struct cmd_db_res *out)
{
	for (unsigned i = 0; i < 8; i++) {
		const uint8_t *hdr = db + 8 + 16 * i;
		uint16_t slv_id = le16(hdr);
		if (slv_id == 0) {
			break;
		}
		uint32_t head = 144u + le16(hdr + 2);
		uint32_t aux_base = 144u + le16(hdr + 4);
		uint16_t cnt = le16(hdr + 6);
		if (head + (uint32_t)cnt * 24u > SIZE_CMD_DB) {
			return false;
		}
		for (uint16_t k = 0; k < cnt; k++) {
			const uint8_t *e = db + head + (uint32_t)k * 24u;
			if (memcmp(e, name8, 8) == 0) {
				uint32_t addr = le32(e + 16);
				uint16_t len = le16(e + 20);
				uint32_t off = aux_base + le16(e + 22);
				if (slv_id != expected_slave || addr == 0 || (addr & 3u) || off + len > SIZE_CMD_DB) {
					return false;
				}
				out->addr = addr;
				out->aux = db + off;
				out->aux_len = len;
				return true;
			}
		}
	}
	return false;
}

static bool
build_arc_vote(uint32_t level, const struct cmd_db_res *pri, const struct cmd_db_res *sec, uint32_t *vote_out)
{
	uint32_t p = 0, s = 0;

	if (pri->aux_len < 2 || sec->aux_len < 2) {
		return false;
	}
	while (p < pri->aux_len / 2 && le16(pri->aux + 2 * p) < level) {
		p++;
	}
	if (p >= pri->aux_len / 2) {
		return false;
	}
	for (uint32_t j = 0; j < sec->aux_len / 2; j++) {
		uint16_t val = le16(sec->aux + 2 * j);
		if (val >= level) {
			s = j;
			break;
		}
		if (val != 0) {
			s = j;
		}
	}
	*vote_out = ((uint32_t)le16(pri->aux + 2 * p) << 16) | (s << 8) | p;
	return true;
}

static bool
build_hfi_tables(struct hfi_tables *t)
{
	uint8_t *db = NULL;
	vm_offset_t db_va = 0;
	bool ok = false;

	if (kmem_alloc(kernel_map, (vm_offset_t *)&db, SIZE_CMD_DB, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	db_va = ml_io_map(PHYS_CMD_DB, SIZE_CMD_DB);
	if (db_va == 0) {
		kmem_free(kernel_map, (vm_offset_t)db, SIZE_CMD_DB);
		return false;
	}
	for (uint32_t i = 0; i < SIZE_CMD_DB; i += 4) {
		uint32_t w = rd32(db_va + i);
		memcpy(db + i, &w, 4);
	}
	uint32_t version = le32(db), magic = le32(db + 4);
	if (magic != 0x0c0330dbu) {
		fuxi_say("fuxi-adreno: cmd-db bad magic=%#x ver=%#x\n", magic, version);
		goto out;
	}

	struct cmd_db_res gfx = { 0 }, mx = { 0 }, cx = { 0 }, gmxc = { 0 };
	struct cmd_db_res sh0 = { 0 }, mc0 = { 0 }, acv = { 0 }, cn0 = { 0 };
	bool has_gmxc = cmd_db_find(db, "gmxc.lvl", 3, &gmxc);
	if (!cmd_db_find(db, "gfx.lvl\0", 3, &gfx) || !cmd_db_find(db, "mx.lvl\0\0", 3, &mx) ||
	    !cmd_db_find(db, "cx.lvl\0\0", 3, &cx) || !cmd_db_find(db, "SH0\0\0\0\0\0", 5, &sh0) ||
	    !cmd_db_find(db, "MC0\0\0\0\0\0", 5, &mc0) || !cmd_db_find(db, "ACV\0\0\0\0\0", 5, &acv) ||
	    !cmd_db_find(db, "CN0\0\0\0\0\0", 5, &cn0)) {
		fuxi_say("fuxi-adreno: cmd-db missing required GPU/BCM entries\n");
		goto out;
	}
	fuxi_say("fuxi-adreno: cmd-db ver=%#x gmxc=%u SH0=%#x MC0=%#x ACV=%#x CN0=%#x\n",
	    version, has_gmxc ? 1u : 0u, sh0.addr, mc0.addr, acv.addr, cn0.addr);

	bzero(t, sizeof(*t));
	/* HFI_PERF_TABLE (58 payload words: AdrenoHfiStartup.c) */
	t->perf[0] = (uint32_t)FUXI_GPU_OPP_COUNT;
	t->perf[1] = (uint32_t)FUXI_GMU_OPP_COUNT;
	const struct cmd_db_res *gpu_sec = has_gmxc ? &gmxc : &mx;
	for (unsigned i = 0; i < FUXI_GPU_OPP_COUNT; i++) {
		uint32_t vote = 0;
		if (!build_arc_vote(fuxi_gpu_opps[i].level, &gfx, gpu_sec, &vote)) {
			fuxi_say("fuxi-adreno: ARC vote failed for GPU OPP %u (lvl=%u)\n", i, fuxi_gpu_opps[i].level);
			goto out;
		}
		t->perf[2 + 3 * i] = vote;
		t->perf[3 + 3 * i] = 0xffffffffu;
		t->perf[4 + 3 * i] = fuxi_gpu_opps[i].khz;
	}
	for (unsigned i = 0; i < FUXI_GMU_OPP_COUNT; i++) {
		uint32_t vote = 0;
		if (!build_arc_vote(fuxi_gmu_opps[i].level, &cx, &mx, &vote)) {
			fuxi_say("fuxi-adreno: ARC vote failed for GMU OPP %u\n", i);
			goto out;
		}
		t->perf[50 + 2 * i] = vote;
		t->perf[51 + 2 * i] = fuxi_gmu_opps[i].khz;
	}

	/* HFI_BW_TABLE (159 payload words: AdrenoHfiVotes.c + a6xx_catalog.c A740 BCMs) */
	struct {
		uint32_t addr, unit, buswidth, fixed, perfmode, perfmode_kbps;
		uint16_t width;
		uint8_t vcd;
	} bcms[3] = {
		{ sh0.addr, 0, 16, 0, 0, 0, 0, 0 },
		{ mc0.addr, 0, 4,  0, 0, 0, 0, 0 },
		{ acv.addr, 0, 0,  1, 1u << 3, 16500000u, 0, 0 },
	};
	const struct cmd_db_res *bres[3] = { &sh0, &mc0, &acv };
	for (unsigned j = 0; j < 3; j++) {
		if (bres[j]->aux_len != 8 || bres[j]->aux[7] != 0) {
			fuxi_say("fuxi-adreno: bad BCM aux len=%u for bcm %u\n", bres[j]->aux_len, j);
			goto out;
		}
		bcms[j].unit = le32(bres[j]->aux);
		bcms[j].width = le16(bres[j]->aux + 4);
		bcms[j].vcd = bres[j]->aux[6];
	}
	t->bw[0] = (uint32_t)FUXI_BW_COUNT;
	t->bw[1] = 1u; /* cnoc_count */
	t->bw[2] = 3u; /* ddr_count */
	t->bw[3] = 1u; /* cnoc_wait_mask */
	t->bw[4] = 0u; /* ddr_wait_mask */
	t->bw[5] = cn0.addr;
	t->bw[11] = 0x40000000u;
	t->bw[17] = 0x60000001u;
	for (unsigned j = 0; j < 3; j++) {
		t->bw[23 + j] = bcms[j].addr;
		bool commit = (j == 2) || (bcms[j].vcd != bcms[j + 1].vcd);
		if (commit) {
			t->bw[4] |= (1u << j);
		}
		for (unsigned i = 0; i < FUXI_BW_COUNT; i++) {
			uint32_t data = commit ? 0x40000000u : 0u;
			if (fuxi_bw_table[i] != 0) {
				data |= 0x20000000u;
				if (bcms[j].fixed) {
					if (fuxi_bw_table[i] >= bcms[j].perfmode_kbps) {
						data |= bcms[j].perfmode;
					}
				} else if (i == FUXI_BW_COUNT - 1) {
					/* 顶档带宽直接投出 14-bit 平均+峰值双满格 (0x3fff/0x3fff)，释放 LPDDR5X-8533 / LLCC 物理极限 */
					data |= (0x3fffu << 14) | 0x3fffu;
				} else {
					uint64_t peak = ((uint64_t)fuxi_bw_table[i] * bcms[j].width) / bcms[j].buswidth;
					peak = (peak * 1000ULL) / bcms[j].unit;
					uint32_t v = peak > 0x3fffu ? 0x3fffu : (peak != 0 ? (uint32_t)peak : 1u);
					data |= (v << 14) | v;
				}
			}
			t->bw[31 + i * 8 + j] = data;
		}
	}
	ok = true;
out:
	kmem_free(kernel_map, (vm_offset_t)db, SIZE_CMD_DB);
	return ok;
}

/* ---- HFI transport (AdrenoHfi.c verified) ----------------------------------------------------------- */

static void
hfi_init_queues(void)
{
	for (unsigned i = 0; i < 1024; i++) {
		hfi_hdr[i] = 0;
		hfi_q[0][i] = 0;
		hfi_q[1][i] = 0;
		hfi_q[2][i] = 0;
	}
	hfi_hdr[1] = 168u;
	hfi_hdr[2] = 6u;
	hfi_hdr[3] = 12u;
	hfi_hdr[4] = 3u;
	hfi_hdr[5] = 3u;
	for (unsigned q = 0; q < 3; q++) {
		volatile uint32_t *v = hfi_hdr + 6 + 12 * q;
		v[0] = 1u;
		v[1] = GMU_HFI_IOVA + (q + 1u) * 4096u;
		v[2] = 0xa00u | q;
		v[3] = 1024u;
		v[6] = 1u;
		v[7] = 1u;
		v[8] = 1u;
	}
	__asm__ volatile ("dsb oshst" ::: "memory");
	hfi_seq = 0;
}

static bool
hfi_exchange(const char *label, uint32_t id, const uint32_t *payload, uint32_t words, uint32_t timeout_ms)
{
	volatile uint32_t *tx = hfi_hdr + 6;
	volatile uint32_t *rx = hfi_hdr + 6 + 12;
	uint32_t wr_idx = tx[11] & 1023u;
	uint32_t count = words + 1u;
	uint32_t padded = (count + 3u) & ~3u;

	hfi_seq = (hfi_seq + 1u) % 4095u;
	uint32_t hdr = (hfi_seq << 20) | (count << 8) | (id & 0xffu);
	hfi_q[0][wr_idx] = hdr;
	for (uint32_t i = 0; i < words; i++) {
		hfi_q[0][(wr_idx + 1u + i) & 1023u] = payload[i];
	}
	for (uint32_t i = count; i < padded; i++) {
		hfi_q[0][(wr_idx + i) & 1023u] = 0xfafafafau;
	}
	__asm__ volatile ("dsb oshst" ::: "memory");
	tx[11] = (wr_idx + padded) & 1023u;
	__asm__ volatile ("dsb oshst" ::: "memory");
	wr32(va_gmu + GMU_OFF(REG_GMU_H2G_INTR_SET), 1u);
	settle();

	for (uint32_t tries = 0; tries < timeout_ms * 10u; tries++) {
		__asm__ volatile ("dmb oshld" ::: "memory");
		uint32_t rd_idx = rx[10] & 1023u;
		uint32_t rx_wr = rx[11] & 1023u;
		while (rd_idx != rx_wr) {
			uint32_t pkt[20] = { 0 };
			uint32_t phdr = hfi_q[1][rd_idx];
			uint32_t pcnt = (phdr >> 8) & 0xffu;
			uint32_t ppad = (pcnt + 3u) & ~3u;
			if (pcnt == 0 || pcnt > 19u) {
				fuxi_say("fuxi-adreno: HFI corrupt rx pkt hdr=%#x for %s\n", phdr, label);
				return false;
			}
			for (uint32_t i = 0; i < pcnt; i++) {
				pkt[i] = hfi_q[1][(rd_idx + i) & 1023u];
			}
			__asm__ volatile ("dmb osh" ::: "memory");
			rd_idx = (rd_idx + ppad) & 1023u;
			rx[10] = rd_idx;
			__asm__ volatile ("dsb oshst" ::: "memory");
			if ((phdr & 0xffu) == 100u) {
				fuxi_say("fuxi-adreno: GMU HFI error %#x while waiting for %s\n", pkt[1], label);
				return false;
			}
			if (pcnt >= 3 && (pkt[1] >> 20) == (hdr >> 20)) {
				if (pkt[2] != 0) {
					fuxi_say("fuxi-adreno: HFI %s rejected err=%#x\n", label, pkt[2]);
					return false;
				}
				return true;
			}
		}
		rx[8] = 1u;
		__asm__ volatile ("dsb oshst" ::: "memory");
		uint32_t ao = rd32(va_gmu + GMU_OFF(REG_GMU_AO_IRQ_STATUS));
		uint32_t g2h = rd32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_INFO));
		if ((ao & GMU_AO_FATAL_MASK) || (g2h & GMU_CM3_FATAL_MASK)) {
			fuxi_say("fuxi-adreno: GMU fatal during HFI %s: ao=%#x g2h=%#x\n", label, ao, g2h);
			return false;
		}
		sleep_us(100);
	}
	fuxi_say("fuxi-adreno: HFI %s timed out (ao=%#x g2h=%#x hfi_st=%#x)\n",
	    label, rd32(va_gmu + GMU_OFF(REG_GMU_AO_IRQ_STATUS)),
	    rd32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_INFO)),
	    rd32(va_gmu + GMU_OFF(REG_GMU_HFI_CTRL_STATUS)));
	return false;
}

/* ---- A740 PM4 ring helpers (AdrenoPM4.c + NativeAdrenoRing.cpp verified) ---------------------------- */

static uint32_t
odd_bit(uint32_t v)
{
	uint32_t p = 1u;

	while (v != 0) {
		p ^= 1u;
		v &= v - 1u;
	}
	return p;
}

static uint32_t
pm4_type4(uint32_t reg, uint32_t cnt)
{
	return 0x40000000u | cnt | (odd_bit(cnt) << 7) | (reg << 8) | (odd_bit(reg) << 27);
}

static uint32_t
pm4_type7(uint32_t op, uint32_t cnt)
{
	return 0x70000000u | cnt | (odd_bit(cnt) << 15) | (op << 16) | (odd_bit(op) << 23);
}

static void
gpu_wr(uint32_t dword, uint32_t val)
{
	wr32(va_gpu + dword * 4u, val);
}

static uint32_t
gpu_rd(uint32_t dword)
{
	return rd32(va_gpu + dword * 4u);
}

static void
gpu_wr64(uint32_t dword, uint64_t val)
{
	gpu_wr(dword, (uint32_t)val);
	gpu_wr(dword + 1u, (uint32_t)(val >> 32));
}

static void
ring_put(uint32_t w)
{
	((uint32_t *)core_ring.kva)[ring_wptr] = w;
	ring_wptr = (ring_wptr + 1u) & (GPU_RING_WORDS - 1u);
}

static void
ring_pkt7(uint32_t op, uint32_t cnt)
{
	ring_put(pm4_type7(op, cnt));
}

static void
ring_pkt4(uint32_t reg, uint32_t val)
{
	ring_put(pm4_type4(reg, 1u));
	ring_put(val);
}

static bool
gmu_oob_gpu_set(void)
{
	if (oob_gpu_set) {
		return true;
	}
	if (!gmu_hfi_up || va_gmu == 0) {
		return false;
	}
	/* A740 non-legacy OOB GPU_SET (a6xx_gmu.c:L380-383): set bit 30, poll ack bit 31 */
	wr32(va_gmu + GMU_OFF(REG_GMU_H2G_INTR_SET), 1u << 30);
	settle();
	bool acked = false;
	for (unsigned i = 0; i < 500; i++) {
		if (rd32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_INFO)) & (1u << 31)) {
			acked = true;
			break;
		}
		sleep_us(100);
	}
	wr32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_CLR), 1u << 31);
	settle();
	if (acked) {
		oob_gpu_set = true;
	}
	return acked;
}

static void
gmu_oob_gpu_clear(void)
{
	if (!oob_gpu_set || va_gmu == 0) {
		return;
	}
	/* A740 non-legacy OOB GPU_SET clear (a6xx_gmu.c:L383, L497): bit 31 */
	wr32(va_gmu + GMU_OFF(REG_GMU_H2G_INTR_SET), 1u << 31);
	settle();
	oob_gpu_set = false;
}

static uint32_t
ring_rptr_read(void)
{
	volatile uint32_t *m = (volatile uint32_t *)core_memptrs.wcva;

	__asm__ volatile ("dmb oshld" ::: "memory");
	return m[0] & (GPU_RING_WORDS - 1u);
}

static void
ring_write_wptr(uint32_t val)
{
	to_memory(core_ring.kva, GPU_RING_SIZE);
	gpu_wr(A740_CP_RB_WPTR, val);
	/*
	 * 对齐主线 Linux a6xx_gpu.c:fenced_write()：当 GX 处于 GMU IFPC 断电态时，
	 * 写 CP_RB_WPTR 会触发 AHB Fence 自动唤醒 GX，每 10us 重试直至 fence 状态清零 (最多 2ms)。
	 */
	for (unsigned tries = 0; tries < 200; tries++) {
		settle();
		uint32_t st = rd32(va_gmu + GMU_OFF(REG_GMU_AHB_FENCE_STAT));
		if ((st & 1u) == 0) {
			return;
		}
		wr32(va_gmu + GMU_OFF(REG_GMU_AHB_FENCE_CLR), 0x7u);
		sleep_us(10);
		gpu_wr(A740_CP_RB_WPTR, val);
	}
}

static uint32_t
ring_fence_read(void)
{
	volatile uint32_t *m = (volatile uint32_t *)core_memptrs.wcva;

	__asm__ volatile ("dmb oshld" ::: "memory");
	return m[1];
}

static bool
ring_wait_fence(uint32_t target, uint32_t timeout_ms)
{
	for (uint32_t i = 0; i < timeout_ms * 10u; i++) {
		if ((int32_t)(ring_fence_read() - target) >= 0) {
			return true;
		}
		sleep_us(100);
	}
	return (int32_t)(ring_fence_read() - target) >= 0;
}

static uint32_t
ring_submit_simple(const uint32_t *words, uint32_t count)
{
	if (++gpu_fence == 0) {
		gpu_fence = 1;
	}
	for (uint32_t i = 0; i < count; i++) {
		ring_put(words[i]);
	}
	uint64_t fence_va = GPU_MEMPTRS_IOVA + 4ULL;
	ring_pkt4(A740_CP_SCRATCH_REG2, gpu_fence);
	ring_pkt7(PM4_EVENT_WRITE7, 4u);
	ring_put(0x31u | (1u << 27)); /* CACHE_CLEAN | WRITE_ENABLED（轮询内存 fence，不置 BIT(31) IRQ 防未清 RBBM_INT=0x100000 死锁 GMU IFPC） */
	ring_put((uint32_t)fence_va);
	ring_put((uint32_t)(fence_va >> 32));
	ring_put(gpu_fence);
	ring_write_wptr(ring_wptr);
	return gpu_fence;
}

/* ---- SIP SMC for Qualcomm TrustZone PAS 13 (Zap shader) --------------------------------------------- */

struct scm_res {
	int64_t a0;
	uint64_t a1;
	uint64_t a2;
};

static struct scm_res
scm_call4(uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3)
{
	uint64_t first = fn, a6 = 0;

	for (unsigned resume = 0, busy = 0; resume < 5000;) {
		register uint64_t x0 __asm__("x0") = first;
		register uint64_t x1 __asm__("x1") = arginfo;
		register uint64_t x2 __asm__("x2") = p0;
		register uint64_t x3 __asm__("x3") = p1;
		register uint64_t x4 __asm__("x4") = p2;
		register uint64_t x5 __asm__("x5") = p3;
		register uint64_t x6 __asm__("x6") = a6;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0"
		    : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6), "+r" (x7)
		    : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		if (x0 == 1ULL) {
			first = 1ULL;
			a6 = x6;
			resume++;
			continue;
		}
		if ((int64_t)x0 == -12 && busy++ < 20) {
			first = fn;
			a6 = 0;
			sleep_ms(30);
			continue;
		}
		return (struct scm_res){ .a0 = (int64_t)x0, .a1 = x1, .a2 = x2 };
	}
	return (struct scm_res){ .a0 = -1000, .a1 = 0, .a2 = 0 };
}

static struct scm_res
scm_call(uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2)
{
	return scm_call4(fn, arginfo, p0, p1, p2, 0);
}

#define SCM_FAST_SIP(svc, cmd)  (0xc2000000ULL | ((uint64_t)(svc) << 8) | (uint64_t)(cmd))
#define SCM_STD_SIP(svc, cmd)   (0x42000000ULL | ((uint64_t)(svc) << 8) | (uint64_t)(cmd))
#define SCM_PIL(cmd)            SCM_STD_SIP(0x02u, (cmd))
#define SCM_INFO_AVAIL          SCM_FAST_SIP(0x06u, 0x01u)
#define SCM_SHM_BRIDGE_ENABLE   SCM_STD_SIP(0x0cu, 0x1cu)
#define SCM_SHM_BRIDGE_DELETE   SCM_STD_SIP(0x0cu, 0x1du)
#define SCM_SHM_BRIDGE_CREATE   SCM_STD_SIP(0x0cu, 0x1eu)
#define QCOM_SCM_PERM_RW        0x6ULL
#define QCOM_SCM_VMID_HLOS      0x3ULL
#define QCOM_SHM_NUM_VM_SHIFT   9u
#define GPU_PAS_ID              13ULL
#define PHYS_TZ_LOG_PAGE        0x146aa000UL
#define TZ_LOG_OFF              0x720u
#define SIZE_TZ_LOG_MAP         0x4000UL

/* ---- Clean shutdown & quiesce ----------------------------------------------------------------------- */

static void
gbif_bus_halt(bool gx_side)
{
	if (gx_side) {
		gpu_wr(A740_RBBM_GBIF_HALT, 1u);
		settle();
		for (uint32_t i = 0; i < 100000; i++) {
			if (gpu_rd(A740_RBBM_GBIF_HALT_ACK) & 1u) {
				break;
			}
		}
	}
	gpu_wr(A740_GBIF_HALT, 1u);
	settle();
	for (uint32_t i = 0; i < 100000; i++) {
		if (gpu_rd(A740_GBIF_HALT_ACK) & 1u) {
			break;
		}
	}
	gpu_wr(A740_GBIF_HALT, 3u);
	settle();
	for (uint32_t i = 0; i < 100000; i++) {
		if (gpu_rd(A740_GBIF_HALT_ACK) & 2u) {
			break;
		}
	}
	if (!gx_side) {
		gpu_wr(A740_GBIF_HALT, 0u);
		settle();
	}
}

static void
gpu_block_stop(void)
{
	if (cx_stopped || va_gpucc == 0) {
		return;
	}
	bool had_core = core_running;
	if (core_running) {
		uint32_t gx_gdscr = rd32(va_gpucc + CC_GX_GDSCR);
		uint32_t hw_ifpc = va_gmu ? rd32(va_gmu + GMU_OFF(REG_GMU_PWR_CNTR_XO4_L)) : 0u;
		if (gpu_ifpc_active && (gx_gdscr & GDSC_PWR_ON) == 0u) {
			fuxi_say("fuxi-adreno: stop: GX already in IFPC (gdscr=%#x fence=%u ifpc_hits=%u hw_ifpc=%u)\n",
			    gx_gdscr, ring_fence_read(), gpu_ifpc_hits, hw_ifpc);
		} else {
			if (!oob_gpu_set && gmu_hfi_up && va_gmu != 0) {
				(void)gmu_oob_gpu_set();
			}
			if (oob_gpu_set) {
				fuxi_say("fuxi-adreno: stop: core status=%#x int=%#x rptr=%u/%u fence=%u (ifpc=%u hits=%u hw_ifpc=%u)\n",
				    gpu_rd(A740_RBBM_STATUS), gpu_rd(A740_RBBM_INT_0_STATUS),
				    gpu_rd(A740_CP_RB_RPTR), ring_wptr, ring_fence_read(),
				    gpu_ifpc_active ? 1u : 0u, gpu_ifpc_hits, hw_ifpc);
				/* 清零任何残余 RBBM 中断，且严禁在 prepare_slumber 前强写 CP_SQE_CNTL=3 阻塞 GMU IFPC/slumber 状态机 */
				gpu_wr(A740_RBBM_INT_CLEAR_CMD, 0xffffffffu);
				settle();
			}
		}
		core_running = false;
	}
	bool was_ifpc = gpu_ifpc_active;
	gpu_ifpc_active = false;
	gmu_oob_gpu_clear();
	if (gmu_hfi_up && va_gmu != 0) {
		/* 对齐小米 SM8550 原厂 adreno_gen7_gmu.c:L2599：释放 OOB 后等待 GMU 落入最低空闲态再发 prepare_slumber */
		if (was_ifpc) {
			for (uint32_t i = 0; i < 100u; i++) {
				if ((rd32(va_gpucc + CC_GX_GDSCR) & GDSC_PWR_ON) == 0u) {
					break;
				}
				sleep_us(100);
			}
		}
		uint32_t slumber[2] = { 1u, 1u }; /* 对齐原厂 hfi_prep_slumber_cmd { freq=1, bw=1 }，避免 {0,0} 触发 err=0x3ea */
		wr32(va_gmu + GMU_OFF(REG_GMU_PWR_CNTR_EN), 0u);
		(void)hfi_exchange("prepare_slumber", 33u, slumber, 2u, 200u);
		for (uint32_t i = 0; i < 1000; i++) {
			if ((rd32(va_gmu + GMU_OFF(REG_GMU_AO_CX_BUSY)) & (1u << 23)) == 0) {
				break;
			}
			sleep_us(100);
		}
		wr32(va_gmu + GMU_OFF(REG_GMU_AHB_FENCE_CLR), 0x7u);
		wr32(va_gmu + GMU_OFF(REG_GMU_AO_FENCE_CTRL), 0u);
		settle();
		gmu_hfi_up = false;
	}
	if (gmu_running && va_gmu != 0) {
		wr32(va_gmu + GMU_OFF(REG_GMU_CM3_SYSRESET), 1u);
		settle();
		gmu_running = false;
	}
	/* GMU 停止后若 GX 仍处于上电态，再安全停 SQE 与 halt GBIF；若已塌陷则跳过防 SError */
	if (had_core && va_gpu != 0 && (rd32(va_gpucc + CC_GX_GDSCR) & GDSC_PWR_ON) != 0u) {
		gpu_wr(A740_CP_SQE_CNTL, 3u);
		gbif_bus_halt(core_stuck);
	}
	if (va_cx_misc != 0 && cx_powered) {
		wr32(va_cx_misc + CX_MISC_TCM_RET_CNTL, 0u);
		settle();
	}
	if (cx_powered) {
		uint32_t gx = rd32(va_gpucc + CC_GX_GDSCR);
		if (gx & GDSC_PWR_ON) {
			wr32(va_gpucc + CC_GX_GDSCR, gx | GDSC_SW_COLLAPSE);
			settle();
			for (uint32_t i = 0; i < 1000; i++) {
				if ((rd32(va_gpucc + CC_GX_GDSCR) & GDSC_PWR_ON) == 0) {
					break;
				}
				sleep_us(100);
			}
		}
	}
	/* r796: 先在 PAS 13 shutdown 复位 GMU/GPU 之前检测运行期 SMMU 故障并关闭 GPU 流，
	 * 严防 PAS 13 复位瞬间硬件残余访问触发误报 SMMU fault，同时忠实记录任何真实运行期 fault */
	if (core_smmu_on && va_smmu != 0) {
		(void)smmu_check_fault(&core_space);
		smmu_fault_stream(0);
		smmu_fault_stream(1);
		smmu_disable_space(&core_space);
		core_smmu_on = false;
	}
	if (zap_loaded) {
		struct scm_res sr = scm_call(SCM_PIL(0x06), 1ULL, GPU_PAS_ID, 0, 0);
		fuxi_say("fuxi-adreno: stop: PAS 13 shutdown a0=%lld a1=%#llx\n", sr.a0, sr.a1);
		zap_loaded = false;
	}
	if (rsc_awake && va_gmu != 0 && va_rscc != 0) {
		wr32(va_gmu + GMU_OFF(REG_GMU_RSCC_CTRL_REQ), 1u);
		settle();
		for (uint32_t i = 0; i < 1000; i++) {
			if (rd32(va_rscc + RSCC_STATUS0_DRV0) & RSCC_ASLEEP_BIT) {
				break;
			}
			sleep_us(100);
		}
		wr32(va_gmu + GMU_OFF(REG_GMU_RSCC_CTRL_REQ), 0u);
		settle();
		rsc_awake = false;
	}
	if (gmu_smmu_on && va_smmu != 0) {
		(void)smmu_check_fault(&gmu_space);
		smmu_fault_stream(GMU_SMR_SLOT);
		smmu_disable_space(&gmu_space);
		gmu_smmu_on = false;
	}
	if (cx_powered) {
		uint32_t cx = rd32(va_gpucc + CC_CX_GDSCR);
		wr32(va_gpucc + CC_CX_GDSCR, cx | GDSC_SW_COLLAPSE);
		settle();
		for (uint32_t i = 0; i < 1000; i++) {
			if ((rd32(va_gpucc + CC_CX_GDS_HW_CTRL) & GDSC_PWR_ON) == 0) {
				break;
			}
			sleep_us(100);
		}
		fuxi_say("fuxi-adreno: stop: CX collapsed gdscr=%#x hwctrl=%#x gx=%#x\n",
		    rd32(va_gpucc + CC_CX_GDSCR), rd32(va_gpucc + CC_CX_GDS_HW_CTRL),
		    rd32(va_gpucc + CC_GX_GDSCR));
		cx_powered = false;
	}
	cx_stopped = true;
}

void
hakios_adreno_quiesce(void)
{
	if (cx_stopped) {
		return;
	}
	if (gmu_running && va_gmu != 0) {
		wr32(va_gmu + GMU_OFF(REG_GMU_CM3_SYSRESET), 1u);
		settle();
		gmu_running = false;
	}
	if (core_running && va_gpu != 0) {
		/* 若 GX 已处于 GMU IFPC 断电态 (PWR_ON=0)，跳过 GX 寄存器写入以防 ARM64 SError */
		bool gx_on = (va_gpucc == 0) || ((rd32(va_gpucc + CC_GX_GDSCR) & GDSC_PWR_ON) != 0u);
		if (gx_on) {
			gpu_wr(A740_CP_SQE_CNTL, 3u);
			gbif_bus_halt(true);
		}
		core_running = false;
	}
	if (va_smmu != 0) {
		if (core_smmu_on) {
			wr32(va_smmu + SMMU_S2CR(0), SMMU_S2CR_FAULT);
			wr32(va_smmu + SMMU_S2CR(1), SMMU_S2CR_FAULT);
			wr32(va_smmu + smmu_cb_off(CORE_BANK) + SMMU_CB_SCTLR, 0u);
			core_smmu_on = false;
		}
		if (gmu_smmu_on) {
			wr32(va_smmu + SMMU_S2CR(GMU_SMR_SLOT), SMMU_S2CR_FAULT);
			wr32(va_smmu + smmu_cb_off(GMU_BANK) + SMMU_CB_SCTLR, 0u);
			gmu_smmu_on = false;
		}
		settle();
	}
}

void
hakios_gpu_stop(void)
{
	if (!gpu_kept) {
		return;
	}
	os_atomic_store(&gpu_dvfs_stop, true, release);
	if (ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&gpu_dvfs_wake);
	}
	for (uint32_t i = 0; i < 250 && os_atomic_load(&gpu_dvfs_running, acquire); i++) {
		sleep_ms(1);
	}
	uint32_t waited = 0;
	gpu_kept = false;
	while (!hakios_gpu_done(gpu_fence) && waited < 5000) {
		sleep_us(100);
		waited++;
	}
	if (ml_get_interrupts_enabled()) {
		lck_mtx_lock(&gpu_cx_lock);
	}
	if (os_atomic_load(&gpu_cx_sleeping, acquire) != 0u) {
		/* GPU CX + GMU + SMMU + PAS 13 + PLL1 already cleanly collapsed */
		core_stuck = false;
		cx_stopped = true;
		os_atomic_store(&gpu_cx_sleeping, 0u, release);
		fuxi_say("fuxi-adreno: gpu_stop: already in CX_SLEEP (fence %u/%u, cx_sleeps=%u, cx_wakes=%u, cx_errs=%u)\n",
		    ring_fence_read(), gpu_fence, os_atomic_load(&gpu_cx_sleeps, relaxed),
		    os_atomic_load(&gpu_cx_wakes, relaxed), os_atomic_load(&gpu_cx_errs, relaxed));
		if (ml_get_interrupts_enabled()) {
			lck_mtx_unlock(&gpu_cx_lock);
		}
		return;
	}
	core_stuck = !hakios_gpu_done(gpu_fence);
	fuxi_say("fuxi-adreno: gpu_stop: %s after %u us (fence %u/%u, dvfs_scales=%d)\n",
	    core_stuck ? "STILL BUSY" : "idle", waited * 100u, ring_fence_read(), gpu_fence, gpu_dvfs_scales_sysctl);
	gpu_block_stop();
	if (ml_get_interrupts_enabled()) {
		lck_mtx_unlock(&gpu_cx_lock);
	}
}

void
hakios_adreno_stop(void)
{
	if (gpu_kept) {
		HakiosGPUStop();
	} else if (cx_powered || gmu_running || core_running || gmu_smmu_on || core_smmu_on) {
		gpu_block_stop();
	}
}

static volatile uint32_t rt_smmu_faults = 0u;

/* r819-smmu5s + r851: 零常态开销实时抓拍 SMMU fault 瞬间硬件上下文（FSYNR1/IB1/IB2/归属进程/核心BASE/PM4原文） */
bool hakios_gpu_poll_smmu_fault(void);
bool
hakios_gpu_poll_smmu_fault(void)
{
	if (!gpu_kept || !core_smmu_on || va_smmu == 0) {
		return false;
	}
	uint32_t cb = smmu_cb_off(core_space.bank);
	if ((rd32(va_smmu + cb + SMMU_CB_FSR) & SMMU_FSR_ALL) == 0u) {
		return false;
	}
	static uint64_t last_snap_abs = 0ULL;
	static uint32_t dump_budget = 6u;
	uint64_t now_abs = mach_absolute_time();
	uint64_t min_gap = 0ULL;
	nanoseconds_to_absolutetime(250ULL * NSEC_PER_MSEC, &min_gap);
	if (last_snap_abs != 0ULL && (now_abs - last_snap_abs) < min_gap) {
		wr32(va_smmu + cb + SMMU_CB_FSR, rd32(va_smmu + cb + SMMU_CB_FSR) & SMMU_FSR_ALL);
		settle();
		os_atomic_inc(&rt_smmu_faults, relaxed);
		return true;
	}
	last_snap_abs = now_abs;
	if (smmu_check_fault(&core_space)) {
		uint32_t fcnt = os_atomic_inc(&rt_smmu_faults, relaxed);
		/* 仅在 GX 已上电时读取 GPU 实时寄存器，绝不惊醒 IFPC 休眠态 */
		if (va_gpu != 0 && va_gpucc != 0 && (rd32(va_gpucc + CC_GX_GDSCR) & GDSC_PWR_ON) != 0u) {
			uint64_t ib1 = ((uint64_t)gpu_rd(A740_CP_IB1_BASE + 1u) << 32) | gpu_rd(A740_CP_IB1_BASE);
			uint64_t ib2 = ((uint64_t)gpu_rd(A740_CP_IB2_BASE + 1u) << 32) | gpu_rd(A740_CP_IB2_BASE);
			uint64_t mrt0 = ((uint64_t)gpu_rd(A740_RB_MRT0_BASE + 1u) << 32) | gpu_rd(A740_RB_MRT0_BASE);
			uint64_t depth = ((uint64_t)gpu_rd(A740_RB_DEPTH_BUF_BASE + 1u) << 32) | gpu_rd(A740_RB_DEPTH_BUF_BASE);
			uint64_t pstex = ((uint64_t)gpu_rd(A740_SP_PS_TEX_BASE + 1u) << 32) | gpu_rd(A740_SP_PS_TEX_BASE);
			uint64_t vstex = ((uint64_t)gpu_rd(A740_SP_VS_TEX_BASE + 1u) << 32) | gpu_rd(A740_SP_VS_TEX_BASE);
			uint64_t uav = ((uint64_t)gpu_rd(A740_SP_GFX_UAV_BASE + 1u) << 32) | gpu_rd(A740_SP_GFX_UAV_BASE);
			uint64_t vfd0 = ((uint64_t)gpu_rd(A740_VFD_FETCH0_BASE + 1u) << 32) | gpu_rd(A740_VFD_FETCH0_BASE);
			fuxi_say("fuxi-adreno: fault-ctx #%u fence=%u/%u rbbm=%#x ib1=%#llx(rem=%u) ib2=%#llx(rem=%u) mrt0=%#llx depth=%#llx pstex=%#llx vstex=%#llx uav=%#llx vfd0=%#llx\n",
			    fcnt, ring_fence_read(), gpu_fence, gpu_rd(A740_RBBM_STATUS),
			    ib1, gpu_rd(A740_CP_IB1_REM_SIZE), ib2, gpu_rd(A740_CP_IB2_REM_SIZE),
			    mrt0, depth, pstex, vstex, uav, vfd0);
			if (hakios_gpu_diag_iova != NULL && ib1 != 0ULL) {
				hakios_gpu_diag_iova(ib1);
			}
			if (dump_budget > 0u && hakios_gpu_dump_iova != NULL && ib1 != 0ULL) {
				dump_budget--;
				hakios_gpu_dump_iova("fault-ib1", ib1, 16u, 16u);
			}
		}
		return true;
	}
	return false;
}

void
hakios_adreno_minute(void)
{
	if (!gpu_kept) {
		return;
	}
	if (os_atomic_load(&gpu_cx_sleeping, acquire) != 0u) {
		fuxi_say("fuxi-adreno: minute: freq=0 MHz opp=0 busy=0%% coh=%u dvfs_scales=%d fence=%u/%u status=CX_SLEEP gx_gdscr=0x0 cx_sleeps=%u cx_wakes=%u cx_errs=%u\n",
		    gpu_io_coherent ? 1u : 0u, gpu_dvfs_scales_sysctl, ring_fence_read(), gpu_fence,
		    os_atomic_load(&gpu_cx_sleeps, relaxed), os_atomic_load(&gpu_cx_wakes, relaxed),
		    os_atomic_load(&gpu_cx_errs, relaxed));
		return;
	}
	static uint32_t min_prev_sub = 0u;
	static uint64_t min_prev_ticks = 0u;
	uint32_t cur_sub = os_atomic_load(&gpu_submit_seq, relaxed);
	uint64_t cur_ticks = os_atomic_load(&gpu_dvfs_work_ticks, relaxed);
	uint32_t dsub = cur_sub - min_prev_sub;
	uint64_t dticks = cur_ticks - min_prev_ticks;
	min_prev_sub = cur_sub;
	min_prev_ticks = cur_ticks;
	uint64_t avg_work_us = (dsub != 0u) ? ((dticks * 10ULL / 192ULL) / (uint64_t)dsub) : 0ULL;

	/* r796 + r819-smmu5s: 周期巡检 GPU SMMU 故障寄存器（与 5s 高频巡检共享原子计数，零重复零漏报） */
	if (core_smmu_on && va_smmu != 0 && smmu_check_fault(&core_space)) {
		os_atomic_inc(&rt_smmu_faults, relaxed);
	}
	uint32_t smmu_f_cur = os_atomic_load(&rt_smmu_faults, relaxed);
	/* 先于 RBBM_STATUS 读取 GPUCC GX_GDSCR 与 GMU CX 硬件 IFPC 计数器 (XOCLK4)，断电态零惊醒 GX */
	uint32_t gx_gdscr = va_gpucc ? rd32(va_gpucc + CC_GX_GDSCR) : 0u;
	uint32_t hw_ifpc = va_gmu ? rd32(va_gmu + GMU_OFF(REG_GMU_PWR_CNTR_XO4_L)) : 0u;
	if (gpu_ifpc_active && (gx_gdscr & GDSC_PWR_ON) == 0u) {
		gpu_ifpc_hits++;
		fuxi_say("fuxi-adreno: minute: freq=%u MHz opp=%u busy=%u%% avg_work_us=%llu dsub=%u coh=%u dvfs_scales=%d fence=%u/%u status=IFPC gx_gdscr=%#x ifpc_hits=%u hw_ifpc=%u smmu_f=%u\n",
		    core_khz / 1000u, gpu_cur_opp, os_atomic_load(&gpu_dvfs_busy_pct, relaxed), avg_work_us, dsub, gpu_io_coherent ? 1u : 0u,
		    gpu_dvfs_scales_sysctl, ring_fence_read(), gpu_fence, gx_gdscr, gpu_ifpc_hits, hw_ifpc, smmu_f_cur);
		return;
	}
	uint32_t rbbm = 0u;
	bool locked = false;
	if (ml_get_interrupts_enabled()) {
		lck_mtx_lock(&gmu_oob_lock);
		locked = true;
	}
	bool had_oob = oob_gpu_set;
	if (had_oob || gmu_oob_gpu_set()) {
		rbbm = gpu_rd(A740_RBBM_STATUS);
		if (!had_oob && gpu_ifpc_active) {
			gmu_oob_gpu_clear();
		}
	}
	if (locked) {
		lck_mtx_unlock(&gmu_oob_lock);
	}
	fuxi_say("fuxi-adreno: minute: freq=%u MHz opp=%u busy=%u%% avg_work_us=%llu dsub=%u coh=%u dvfs_scales=%d fence=%u/%u status=%#x gx_gdscr=%#x ifpc_hits=%u hw_ifpc=%u ka=%u/%u smmu_f=%u\n",
	    core_khz / 1000u, gpu_cur_opp, os_atomic_load(&gpu_dvfs_busy_pct, relaxed), avg_work_us, dsub, gpu_io_coherent ? 1u : 0u,
	    gpu_dvfs_scales_sysctl, ring_fence_read(), gpu_fence, rbbm, gx_gdscr, gpu_ifpc_hits, hw_ifpc,
	    gpu_ifpc_ka_held ? 1u : 0u, gpu_ifpc_ka_cycles, smmu_f_cur);
}

/* ---- HakiosGPU C backend (14 callbacks for drivers/gpu/hakios.gpu.cpp) ------------------------------ */

bool
hakios_gpu_ready(void)
{
	return gpu_kept;
}

bool
hakios_gpu_parameter(uint32_t which, uint64_t *value)
{
	switch (which) {
	case 0x01: /* GPU_ID */
	case 0x08: /* PP_PGTABLE */
	case 0x09: /* FAULTS */
	case 0x0a: /* SUSPENDS */
	case 0x11: /* RAYTRACING */
		*value = 0;
		return true;
	case 0x02: /* GMEM_SIZE */
		*value = A740_GMEM_SIZE;
		return true;
	case 0x03: /* CHIP_ID */
		*value = A740_CHIP_ID;
		return true;
	case 0x04: /* MAX_FREQ */
		*value = (uint64_t)fuxi_gpu_opps[gpu_max_opp < FUXI_GPU_OPP_COUNT ? gpu_max_opp : (FUXI_GPU_OPP_COUNT - 1u)].khz * 1000ULL;
		return true;
	case 0x05: /* TIMESTAMP */
		*value = mach_absolute_time();
		return true;
	case 0x06: /* GMEM_BASE (16 MiB on A740!) */
		*value = A740_GMEM_BASE;
		return true;
	case 0x07: /* PRIORITIES */
		*value = 1;
		return true;
	case 0x10: /* HIGHEST_BANK_BIT */
		*value = 16;
		return true;
	case 0x12: /* UBWC_SWIZZLE */
		*value = 6;
		return true;
	case 0x13: /* MACROTILE_MODE */
		*value = 1;
		return true;
	case 0x90: /* r864 M3: AZ_MSM_PARAM_IS_DISPLAY_SID (入参 *value=sid，出参 0/1) */
	{
		uint32_t sid = (uint32_t)(*value & 0xffffffffULL);
		*value = (hakios_fuxi_fb_is_display_sid != NULL && hakios_fuxi_fb_is_display_sid(sid)) ? 1ULL : 0ULL;
		return true;
	}
	default:
		return false;
	}
}

uint64_t
hakios_gpu_address(uint64_t size)
{
	if (size == 0) {
		return 0;
	}
	size = (size + 0xffffULL) & ~0xffffULL;
	if (size == 0) {
		return 0;
	}
	if (gpu_k34_iova != 0u && size >= GPU_IOVA_LARGE_THRESHOLD && size < GPU_IOVA_HUGE_THRESHOLD) {
		/* r896 K34A Band 2 (1..16 MiB): prefer top-down inside <4 GiB so huge >=16 MiB stay unfragmented in [4G..8G) */
		for (uint32_t i = gpu_free_count; i-- > 0;) {
			const uint64_t bstart = gpu_free[i].start;
			const uint64_t bend = bstart + gpu_free[i].size;
			if (bstart >= GPU_CLIENT_VA_LOW4G_END) {
				continue;
			}
			const uint64_t hi = (bend > GPU_CLIENT_VA_LOW4G_END) ? GPU_CLIENT_VA_LOW4G_END : bend;
			if (hi - bstart < size) {
				continue;
			}
			const uint64_t addr = hi - size;
			if (bend > hi) {
				/* Block straddles 4 GiB boundary: carve [4G-size, 4G) and keep [4G, bend) intact */
				if (addr == bstart) {
					gpu_free[i].start = hi;
					gpu_free[i].size = bend - hi;
					return addr;
				}
				if (gpu_free_count < GPU_FREE_MAX) {
					memmove(&gpu_free[i + 2], &gpu_free[i + 1], (gpu_free_count - i - 1u) * sizeof(gpu_free[0]));
					gpu_free[i].size = addr - bstart;
					gpu_free[i + 1].start = hi;
					gpu_free[i + 1].size = bend - hi;
					gpu_free_count++;
					return addr;
				}
				continue;
			}
			gpu_free[i].size -= size;
			if (gpu_free[i].size == 0) {
				memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
			}
			return addr;
		}
	}
	if (size >= GPU_IOVA_LARGE_THRESHOLD) {
		/* r896 K34A Band 3 (>=16 MiB primary, or 1..16 MiB overflow): top-down from 8 GiB */
		for (uint32_t i = gpu_free_count; i-- > 0;) {
			if (gpu_free[i].size >= size) {
				uint64_t addr = gpu_free[i].start + gpu_free[i].size - size;
				gpu_free[i].size -= size;
				if (gpu_free[i].size == 0) {
					memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
				}
				return addr;
			}
		}
		return 0;
	}
	for (uint32_t i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size >= size) {
			uint64_t addr = gpu_free[i].start;
			gpu_free[i].start += size;
			gpu_free[i].size -= size;
			if (gpu_free[i].size == 0) {
				memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
			}
			return addr;
		}
	}
	return 0;
}

void
hakios_gpu_address_free(uint64_t address, uint64_t size)
{
	uint32_t at;

	if (size == 0) {
		return;
	}
	size = (size + 0xffffULL) & ~0xffffULL;
	if (size == 0 || address + size < address ||
	    address < GPU_CLIENT_VA_START ||
	    address + size > gpu_va_end) {
		return;
	}
	for (at = 0; at < gpu_free_count && gpu_free[at].start < address; at++) {
	}
	if ((at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size > address) ||
	    (at < gpu_free_count && address + size > gpu_free[at].start)) {
		return;
	}
	if (at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size == address) {
		gpu_free[at - 1].size += size;
		if (at < gpu_free_count && address + size == gpu_free[at].start) {
			gpu_free[at - 1].size += gpu_free[at].size;
			memmove(&gpu_free[at], &gpu_free[at + 1], (--gpu_free_count - at) * sizeof(gpu_free[0]));
		}
	} else if (at < gpu_free_count && address + size == gpu_free[at].start) {
		gpu_free[at].start = address;
		gpu_free[at].size += size;
	} else if (gpu_free_count < GPU_FREE_MAX) {
		memmove(&gpu_free[at + 1], &gpu_free[at], (gpu_free_count++ - at) * sizeof(gpu_free[0]));
		gpu_free[at].start = address;
		gpu_free[at].size = size;
	} else {
		uint32_t min_idx = 0;
		for (uint32_t j = 1; j < gpu_free_count; j++) {
			if (gpu_free[j].size < gpu_free[min_idx].size) {
				min_idx = j;
			}
		}
		if (size <= gpu_free[min_idx].size) {
			return;
		}
		uint64_t evicted_size = gpu_free[min_idx].size;
		memmove(&gpu_free[min_idx], &gpu_free[min_idx + 1], (--gpu_free_count - min_idx) * sizeof(gpu_free[0]));
		if (min_idx < at) {
			at--;
		}
		memmove(&gpu_free[at + 1], &gpu_free[at], (gpu_free_count++ - at) * sizeof(gpu_free[0]));
		gpu_free[at].start = address;
		gpu_free[at].size = size;
		static uint32_t evict_said;
		if (evict_said++ < 8) {
			printf("fuxi-adreno: iova-pool=8192 evicted %lluB frag to keep %lluB\n",
			    (unsigned long long)evicted_size, (unsigned long long)size);
		}
	}
}

bool hakios_gpu_is_coherent(void);
bool
hakios_gpu_is_coherent(void)
{
	return gpu_io_coherent;
}

bool
hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only)
{
	/* 严格保持 NC 属性供 WCOMB gemNew 与 directSlot 物理显存使用，杜绝 ARM64 缓存属性不匹配 */
	return space_map_page(&core_space, address, phys, read_only ? PTE_CORE_RO : PTE_CORE_RW);
}

bool hakios_gpu_map_coherent(uint64_t address, uint64_t phys, bool read_only);
bool
hakios_gpu_map_coherent(uint64_t address, uint64_t phys, bool read_only)
{
	/* 仅在开机双向脏缓存硬件自证明 PASS (coh=1) 后为 CPU Cached WBWA 缓冲启用 WBWA+SH_INNER，否则自动回退 NC */
	uint64_t attr = gpu_io_coherent ? (read_only ? PTE_CORE_COH_RO : PTE_CORE_COH_RW) :
	    (read_only ? PTE_CORE_RO : PTE_CORE_RW);
	return space_map_page(&core_space, address, phys, attr);
}

static uint64_t gpu_zero_guard_pa = 0;
static uint64_t gpu_surf_sink_pa = 0;

void hakios_gpu_map_tail_guard(uint64_t address, uint64_t size, bool writable_sink);
void
hakios_gpu_map_tail_guard(uint64_t address, uint64_t size, bool writable_sink)
{
	/* r844: hakios_gpu_address() 已为每个 BO 按 64KiB 对齐独占保留 [size, aligned) 尾间隙；
	 * - 普通 BO (writable_sink=false): 只读映射到共享 4KiB 全零物理页 gpu_zero_guard_pa（0 额外内存、0 脏显存、0 荧光绿）；
	 * - IOSurface (writable_sink=true): 读写映射到独立 4KiB 丢弃页 gpu_surf_sink_pa，无损承接 Adreno RB 16 行对齐 Resolve
	 *   对 1412x652 等非 16 倍数高度表面尾部不可见 padding 行的写回，物理级清零 PF(fsr=0x80000408) 与 TF SMMU fault！ */
	uint64_t aligned = (size + 0xffffULL) & ~0xffffULL;
	if (size == 0 || aligned <= size || (size & 4095ULL) != 0) {
		return;
	}
	uint64_t * target_pa = writable_sink ? &gpu_surf_sink_pa : &gpu_zero_guard_pa;
	if (*target_pa == 0) {
		vm_offset_t va = 0;
		if (kmem_alloc(kernel_map, &va, 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
			to_memory(va, 4096);
			*target_pa = kvtophys(va);
		}
	}
	if (*target_pa == 0) {
		return;
	}
	uint64_t pte_attr = writable_sink ? PTE_CORE_RW : PTE_CORE_RO;
	for (uint64_t off = size; off < aligned; off += 4096ULL) {
		(void)space_map_page(&core_space, address + off, *target_pa, pte_attr);
	}
}

void
hakios_gpu_mapped(void)
{
	space_commit(&core_space);
}

bool hakios_gpu_map_range(uint64_t address, uint64_t phys, uint64_t len, bool read_only, bool coherent);
bool
hakios_gpu_map_range(uint64_t address, uint64_t phys, uint64_t len, bool read_only, bool coherent)
{
	const uint64_t attr = (coherent && gpu_io_coherent)
	    ? (read_only ? PTE_CORE_COH_RO : PTE_CORE_COH_RW)
	    : (read_only ? PTE_CORE_RO : PTE_CORE_RW);
	return space_map_range(&core_space, address, phys, len, attr, false);
}

void hakios_gpu_unmap_notlb(uint64_t address, uint64_t size);
void
hakios_gpu_unmap_notlb(uint64_t address, uint64_t size)
{
	/* r896 K34A: 仅批量清零 64KiB 槽内全部 PTE（含尾保护页），由调用方在还 IOVA 前统一做 1 次 hakios_gpu_tlb_flush() */
	uint64_t end = (size + 0xffffULL) & ~0xffffULL;
	if (end == 0ULL) {
		return;
	}
	(void)space_map_range(&core_space, address, 0ULL, end, 0ULL, true);
}

void hakios_gpu_tlb_flush(void);
void
hakios_gpu_tlb_flush(void)
{
	space_commit(&core_space);
	/* #3018-3 Dekker lock-free guard: NEVER touch va_smmu (0x03da0000) while CX_GDSC is collapsed;
	 * wake path runs full smmu_enable_space(&core_space, true) + TLBIALL before any GPU DMA. */
	os_atomic_inc(&gpu_tlb_inflight, acq_rel);
	__asm__ volatile ("dmb ish" ::: "memory");
	if (__builtin_expect(os_atomic_load(&gpu_cx_sleeping, acquire) == 0u && cx_powered, 1)) {
		smmu_tlb_sync(smmu_cb_off(CORE_BANK), CORE_ASID, false);
	}
	os_atomic_dec(&gpu_tlb_inflight, release);
}

void
hakios_gpu_unmap(uint64_t address, uint64_t size)
{
	/* r843 + r896 K34A: 与 64KiB 槽边界严格对齐，连同尾间隙保护页一并清零解绑并同步 TLB */
	hakios_gpu_unmap_notlb(address, size);
	hakios_gpu_tlb_flush();
}

void
hakios_gpu_to_memory(void *start, uint64_t size)
{
	to_memory((vm_offset_t)start, (vm_size_t)size);
}

bool
hakios_gpu_done(uint32_t fence)
{
	return (int32_t)(ring_fence_read() - fence) >= 0;
}

uint32_t
hakios_gpu_last(void)
{
	return gpu_fence;
}

static void
ring_emit_stamp(uint32_t fence, bool end)
{
	uint64_t to = GPU_MEMPTRS_IOVA + GPU_TIMES_OFF + (uint64_t)(fence % GPU_TIMES_COUNT) * 16ULL + (end ? 8ULL : 0ULL);

	ring_pkt7(PM4_REG_TO_MEM, 3u);
	ring_put(A740_CP_ALWAYS_ON_CNTR | (2u << 18) | (1u << 30));
	ring_put((uint32_t)to);
	ring_put((uint32_t)(to >> 32));
}

static void
collect_gpu_times(void)
{
	volatile uint64_t *times = (volatile uint64_t *)(core_memptrs.wcva + GPU_TIMES_OFF);
	uint32_t done = ring_fence_read();

	if (done - gpu_timed > GPU_TIMES_COUNT) {
		gpu_timed = done - GPU_TIMES_COUNT;
	}
	while (gpu_timed != done) {
		uint32_t slot = ++gpu_timed % GPU_TIMES_COUNT;
		uint64_t t0 = times[2 * slot], t1 = times[2 * slot + 1];
		if (gpu_timed != 0 && t1 > t0) {
			static const uint32_t under[6] = { 1920, 4800, 9600, 19200, 38400, 76800 };
			uint64_t ticks = t1 - t0;
			unsigned by = 0;
			if (gpu_log) {
				hakios_tl("tl: q %u took %llu\n", gpu_timed, ticks * 10ULL / 192ULL);
			}
			while (by < 6 && ticks >= under[by]) {
				by++;
			}
			gpu_timed_by[by]++;
			gpu_ticks += ticks;
			os_atomic_add(&gpu_dvfs_work_ticks, ticks, relaxed);
			uint64_t work_us_cur = (ticks * 10ULL) / 192ULL;
			if (work_us_cur > 100000ULL) work_us_cur = 100000ULL;
			os_atomic_store(&gpu_k53_last_work_us, (uint32_t)work_us_cur, relaxed);
			uint32_t prev_ew = os_atomic_load(&gpu_k54_ewma_work_us, relaxed);
			os_atomic_store(&gpu_k54_ewma_work_us, hakios_k54_gpu_ewma_update(prev_ew, (uint32_t)work_us_cur), relaxed);
			gpu_timed_count++;
		}
	}
}

void
hakios_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	collect_gpu_times();
	*microseconds = gpu_ticks * 10ULL / 192ULL;
	*submissions = gpu_timed_count;
	memcpy(by, gpu_timed_by, sizeof(gpu_timed_by));
	bzero(gpu_timed_by, sizeof(gpu_timed_by));
	gpu_ticks = 0;
	gpu_timed_count = 0;
}

/* A740 BR/BV framed user submission (NativeAdrenoRing::emitPrologue + emitFramedFence). */
uint32_t
hakios_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t wanted = 96u + 4u * count, room = 0;
	for (uint32_t try_cx = 0u; try_cx < 2u; try_cx++) {
		os_atomic_inc(&gpu_submit_inflight, acq_rel);
		__asm__ volatile ("dmb ish" ::: "memory");
		if (__builtin_expect(os_atomic_load(&gpu_cx_sleeping, acquire) == 0u, 1)) {
			break;
		}
		os_atomic_dec(&gpu_submit_inflight, release);
		if (!gpu_cx_ensure_awake("submit")) {
			return 0;
		}
		if (try_cx == 1u) {
			return 0;
		}
	}

	uint64_t now = mach_absolute_time();
	os_atomic_inc(&gpu_submit_seq, relaxed);
	os_atomic_store(&gpu_last_submit_at, now, relaxed);
	uint64_t submit_words = 0;
	if (words != NULL) {
		for (uint32_t i = 0; i < count; i++) {
			submit_words += words[i];
		}
	}
	uint64_t win_ns = 0;
	if (gpu_burst_win_start != 0 && now > gpu_burst_win_start) {
		absolutetime_to_nanoseconds(now - gpu_burst_win_start, &win_ns);
	}
	if (gpu_burst_win_start == 0 || now <= gpu_burst_win_start || win_ns > 25ULL * NSEC_PER_MSEC) {
		gpu_burst_win_start = now;
		gpu_burst_win_cnt = 1u;
		gpu_burst_win_words = submit_words;
	} else {
		gpu_burst_win_cnt++;
		gpu_burst_win_words += submit_words;
	}
	bool heavy_now = false;
	bool burst_now = false;
	if (gpu_k61_en != 0u) {
		k61b_gpu_classify_submit_nofp(submit_words, gpu_burst_win_cnt, gpu_burst_win_words,
		    os_atomic_load(&gpu_k54_ewma_work_us, relaxed),
		    os_atomic_load(&gpu_dvfs_busy_pct, relaxed), &heavy_now, &burst_now);
	} else if (gpu_k54_en != 0u) {
		k54b_gpu_classify_submit_nofp(submit_words, gpu_burst_win_cnt, gpu_burst_win_words,
		    os_atomic_load(&gpu_k54_ewma_work_us, relaxed),
		    os_atomic_load(&gpu_dvfs_busy_pct, relaxed), &heavy_now, &burst_now);
	} else if (gpu_k53_en != 0u) {
		k53b_gpu_classify_submit_nofp(submit_words, gpu_burst_win_cnt, gpu_burst_win_words,
		    os_atomic_load(&gpu_k53_last_work_us, relaxed),
		    os_atomic_load(&gpu_dvfs_busy_pct, relaxed), &heavy_now, &burst_now);
	} else {
		heavy_now = (submit_words >= 4096ULL || gpu_burst_win_words >= 12288ULL);
		burst_now = (gpu_burst_win_cnt >= 8u || gpu_burst_win_words >= 4096ULL);
	}
	if (heavy_now) {
		uint64_t heavy_add = 0;
		nanoseconds_to_absolutetime(140ULL * NSEC_PER_MSEC, &heavy_add);
		os_atomic_store(&gpu_heavy_boost_until, now + heavy_add, relaxed);
	}
	if (burst_now) {
		uint64_t burst_add = 0;
		nanoseconds_to_absolutetime(120ULL * NSEC_PER_MSEC, &burst_add);
		os_atomic_store(&gpu_burst_boost_until, now + burst_add, relaxed);
	}
	/* 若 GPU 在 220MHz 待机态收到提交，或 25ms 短窗积压/大命令流且 <OPP6/OPP8，0ms 瞬醒 DVFS 消除升频盲区 */
	uint32_t cur_opp = os_atomic_load(&gpu_cur_opp, relaxed);
	if ((cur_opp <= 1u || (heavy_now && cur_opp < gpu_max_opp) || (burst_now && cur_opp < 6u)) &&
	    os_atomic_load(&gpu_dvfs_running, acquire) &&
	    ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&gpu_dvfs_wake);
	}

	for (int i = 0; i < 20000; i++) {
		/* IFPC 激活态下读取硬件 shadow rptr (core_memptrs[0])，零 GX 寄存器访问杜绝 SError */
		uint32_t rptr = gpu_ifpc_active ? ring_rptr_read() : gpu_rd(A740_CP_RB_RPTR);
		room = (rptr + GPU_RING_WORDS - ring_wptr - 1u) & (GPU_RING_WORDS - 1u);
		if (room >= wanted) {
			break;
		}
		sleep_us(100);
	}
	if (room < wanted) {
		os_atomic_dec(&gpu_submit_inflight, release);
		return 0;
	}
	collect_gpu_times();
	uint32_t prev_fence = gpu_fence;
	if (++gpu_fence == 0) {
		gpu_fence = 1;
	}

	uint64_t fence_va = GPU_MEMPTRS_IOVA + 4ULL;
	uint64_t bv_va = GPU_MEMPTRS_IOVA + 12ULL;

	/* Prologue: BR sync + optional first-submit context reset + UCHE flush/invalidate + timestamp + BOTH + IFPC off */
	ring_pkt7(PM4_THREAD_CONTROL, 1u);
	ring_put((1u << 31) | 1u); /* SYNC_THREADS | BR */
	if (ring_reset_pending) {
		ring_pkt7(PM4_WAIT_TIMESTAMP, 4u);
		ring_put(0u);
		ring_put((uint32_t)fence_va);
		ring_put((uint32_t)(fence_va >> 32));
		ring_put(prev_fence);
		ring_pkt7(PM4_THREAD_CONTROL, 1u);
		ring_put((1u << 31) | 3u); /* SYNC_THREADS | BOTH */
		ring_pkt7(PM4_RESET_CTX_STATE, 1u);
		ring_put(0xfu);
		ring_pkt7(PM4_THREAD_CONTROL, 1u);
		ring_put((1u << 31) | 3u);
		ring_pkt7(PM4_EVENT_WRITE7, 1u);
		ring_put(0x26u); /* LRZ_FLUSH_INVALIDATE */
		ring_pkt7(PM4_THREAD_CONTROL, 1u);
		ring_put((1u << 31) | 1u);
		ring_pkt4(A740_RBBM_SRAM_INIT_CMD, 1u);
		ring_pkt7(PM4_EVENT_WRITE7, 1u);
		ring_put(0x31u); /* CACHE_INVALIDATE */
		ring_pkt7(PM4_WAIT_REG_MEM, 6u);
		ring_put(3u); /* WRITE_EQ */
		ring_put(A740_RBBM_SRAM_INIT_ST);
		ring_put(0u);
		ring_put(1u);
		ring_put(1u);
		ring_put(0u);
		ring_reset_pending = false;
	}
	ring_pkt7(PM4_EVENT_WRITE7, 1u);
	ring_put(0x32u); /* CACHE_FLUSH7 */
	/* r853: 严守 Adreno 740 UCHE 硬件铁律——0x32u 刷回后必须 WAIT_FOR_IDLE 再 0x33u 失效，
	 * 物理杜绝内核每次提交头部提前丢弃前一笔在飞脏缓存行导致 UI/字体纯荧光绿或动态发闪 */
	ring_pkt7(PM4_WAIT_FOR_IDLE, 0u);
	ring_pkt7(PM4_EVENT_WRITE7, 1u);
	ring_put(0x33u); /* CACHE_INVALIDATE7 */
	ring_pkt7(PM4_WAIT_FOR_IDLE, 0u);
	ring_emit_stamp(gpu_fence, false);
	ring_pkt7(PM4_THREAD_CONTROL, 1u);
	ring_put(3u); /* BOTH */
	ring_pkt7(PM4_SET_MARKER, 1u);
	ring_put(0x101u); /* IFPC disable */

	/* User indirect command buffers */
	for (uint32_t i = 0; i < count; i++) {
		ring_pkt7(PM4_INDIRECT_BUFFER, 3u);
		ring_put((uint32_t)addresses[i]);
		ring_put((uint32_t)(addresses[i] >> 32));
		ring_put(words[i]);
	}

	/* Framed epilogue: CP_SCRATCH(2), BR stamp & CCU invalidates, BV fence, BR wait BV, BR fence + IRQ, BOTH + IFPC on */
	ring_pkt4(A740_CP_SCRATCH_REG2, gpu_fence);
	ring_pkt7(PM4_THREAD_CONTROL, 1u);
	ring_put(1u); /* BR */
	if (gpu_exact) {
		ring_pkt7(PM4_WAIT_FOR_IDLE, 0u);
	}
	ring_emit_stamp(gpu_fence, true);
	/* r853: epilogue 先刷清 CCU 脏行并 WAIT_MEM_WRITES 再 CCU_INVALIDATE，保护跨进程/未清 IB1 零丢写 */
	ring_pkt7(PM4_EVENT_WRITE7, 1u);
	ring_put(0x21u); /* CCU_CLEAN_COLOR */
	ring_pkt7(PM4_EVENT_WRITE7, 1u);
	ring_put(0x20u); /* CCU_CLEAN_DEPTH */
	ring_pkt7(PM4_WAIT_MEM_WRITES, 0u);
	ring_pkt7(PM4_WAIT_FOR_IDLE, 0u);
	ring_pkt7(PM4_EVENT_WRITE7, 1u);
	ring_put(0x18u); /* CCU_INVALIDATE_DEPTH */
	ring_pkt7(PM4_EVENT_WRITE7, 1u);
	ring_put(0x19u); /* CCU_INVALIDATE_COLOR */
	ring_pkt7(PM4_THREAD_CONTROL, 1u);
	ring_put(2u); /* BV */
	ring_pkt7(PM4_EVENT_WRITE7, 4u);
	ring_put(0x31u | (1u << 27)); /* CACHE_CLEAN | WRITE_ENABLED */
	ring_put((uint32_t)bv_va);
	ring_put((uint32_t)(bv_va >> 32));
	ring_put(gpu_fence);
	ring_pkt7(PM4_THREAD_CONTROL, 1u);
	ring_put(1u); /* BR */
	ring_pkt7(PM4_WAIT_TIMESTAMP, 4u);
	ring_put(0u);
	ring_put((uint32_t)bv_va);
	ring_put((uint32_t)(bv_va >> 32));
	ring_put(gpu_fence);
	ring_pkt7(PM4_EVENT_WRITE7, 4u);
	ring_put(0x31u | (1u << 27)); /* CACHE_CLEAN | WRITE_ENABLED（轮询内存 fence，不触发未清 RBBM_INT=0x100000 阻塞 GMU IFPC） */
	ring_put((uint32_t)fence_va);
	ring_put((uint32_t)(fence_va >> 32));
	ring_put(gpu_fence);
	ring_pkt7(PM4_THREAD_CONTROL, 1u);
	ring_put(3u); /* BOTH */
	ring_pkt7(PM4_SET_MARKER, 1u);
	ring_put(0x100u); /* IFPC enable */

	ring_write_wptr(ring_wptr);
	os_atomic_dec(&gpu_submit_inflight, release);
	return gpu_fence;
}

void
hakios_gpu_report(const char *why)
{
	if (os_atomic_load(&gpu_cx_sleeping, acquire) != 0u) {
		fuxi_say("fuxi-adreno: report (%s): GPU in CX_SLEEP fence=%u/%u\n", why, ring_fence_read(), gpu_fence);
		return;
	}
	bool locked = false;
	if (ml_get_interrupts_enabled()) {
		lck_mtx_lock(&gmu_oob_lock);
		locked = true;
	}
	bool had_oob = oob_gpu_set;
	bool gx_ok = had_oob || gmu_oob_gpu_set();
	if (!gx_ok) {
		fuxi_say("fuxi-adreno: report (%s): GX collapsed/no-OOB gdscr=%#x fence=%u/%u rptr=%u/%u\n",
		    why, va_gpucc ? rd32(va_gpucc + CC_GX_GDSCR) : 0u,
		    ring_fence_read(), gpu_fence, ring_rptr_read(), ring_wptr);
		if (locked) {
			lck_mtx_unlock(&gmu_oob_lock);
		}
		return;
	}
	uint64_t ib1 = ((uint64_t)gpu_rd(A740_CP_IB1_BASE + 1) << 32) | gpu_rd(A740_CP_IB1_BASE);
	uint64_t ib2 = ((uint64_t)gpu_rd(A740_CP_IB2_BASE + 1) << 32) | gpu_rd(A740_CP_IB2_BASE);

	fuxi_say("fuxi-adreno: report (%s): fence=%u/%u rptr=%u/%u rbbm=%#x st3=%#x int=%#x hwf=%#x cpint=%#x prot=%#x\n",
	    why, ring_fence_read(), gpu_fence, gpu_rd(A740_CP_RB_RPTR), ring_wptr,
	    gpu_rd(A740_RBBM_STATUS), gpu_rd(A740_RBBM_STATUS3), gpu_rd(A740_RBBM_INT_0_STATUS),
	    gpu_rd(A740_CP_HW_FAULT), gpu_rd(A740_CP_INT_STATUS), gpu_rd(A740_CP_PROTECT_STATUS));
	fuxi_say("fuxi-adreno:   ib1=%#llx rem=%u ib2=%#llx rem=%u\n",
	    ib1, gpu_rd(A740_CP_IB1_REM_SIZE), ib2, gpu_rd(A740_CP_IB2_REM_SIZE));
	if (!had_oob && gpu_ifpc_active) {
		gmu_oob_gpu_clear();
	}
	if (locked) {
		lck_mtx_unlock(&gmu_oob_lock);
	}
	if (hakios_gpu_dump_iova != NULL) {
		hakios_gpu_dump_iova("ib1", ib1, 24u, 24u);
		hakios_gpu_dump_iova("ib2", ib2, 8u, 16u);
	}
	if (smmu_check_fault(&core_space)) {
		wr32(va_smmu + smmu_cb_off(CORE_BANK) + SMMU_CB_FSR, SMMU_FSR_ALL);
	}
}

/* ---- Staged bring-up steps -------------------------------------------------------------------------- */

static bool
step_power_and_smmu_gr0(void)
{
	uint32_t cfg = rd32(va_gcc_gpu + GCC_GPU_CFG_AHB);
	uint32_t memnoc = rd32(va_gcc_gpu + GCC_GPU_MEMNOC_GFX);
	uint32_t dvm = rd32(va_gcc_gpu + GCC_GPU_SNOC_DVM_GFX);
	uint32_t pll_vote = rd32(va_gcc_vote);

	if ((cfg & CBCR_ENABLE) == 0) {
		wr32(va_gcc_gpu + GCC_GPU_CFG_AHB, cfg | CBCR_ENABLE);
		settle();
		cfg = rd32(va_gcc_gpu + GCC_GPU_CFG_AHB);
	}
	fuxi_say("fuxi-adreno: step 1: GCC cfg=%#x memnoc=%#x dvm=%#x pll_vote=%#x\n", cfg, memnoc, dvm, pll_vote);
	if ((cfg & CBCR_ENABLE) == 0) {
		return false;
	}

	uint32_t cx = rd32(va_gpucc + CC_CX_GDSCR);
	uint32_t gx = rd32(va_gpucc + CC_GX_GDSCR);
	if ((cx & GDSC_PWR_ON) == 0) {
		wr32(va_gpucc + CC_CX_GDSCR, cx & ~GDSC_SW_COLLAPSE);
		settle();
		sleep_us(1);
		uint32_t hw = 0;
		for (unsigned i = 0; i < 200; i++) {
			hw = rd32(va_gpucc + CC_CX_GDS_HW_CTRL);
			if (hw & GDSC_PWR_ON) {
				break;
			}
			sleep_us(10);
		}
		if ((hw & GDSC_PWR_ON) == 0) {
			fuxi_say("fuxi-adreno: step 1: CX GDSC timeout gdscr=%#x hwctrl=%#x\n",
			    rd32(va_gpucc + CC_CX_GDSCR), hw);
			return false;
		}
		cx = rd32(va_gpucc + CC_CX_GDSCR);
		wr32(va_gpucc + CC_CX_GDSCR, cx | GDSC_RETAIN_MEM | GDSC_RETAIN_PERIPH);
		settle();
		sleep_us(1);
		wr32(va_gpucc + CC_CX_GDSCR, cx | GDSC_RETAIN_MEM | GDSC_RETAIN_PERIPH | GDSC_RETAIN_FF);
		settle();
		sleep_us(1);
		cx = rd32(va_gpucc + CC_CX_GDSCR);
	}
	cx_powered = true;
	cbcr_enable(va_gpucc, CC_AHB_CLK);
	cbcr_enable(va_gpucc, CC_SMMU_VOTE_CLK);
	uint32_t smmu_clk = 0;
	for (unsigned i = 0; i < 100; i++) {
		smmu_clk = rd32(va_gpucc + CC_SMMU_VOTE_CLK);
		if ((smmu_clk & CBCR_CLK_OFF) == 0) {
			break;
		}
		sleep_us(10);
	}
	fuxi_say("fuxi-adreno: step 1: CX on gdscr=%#x hwctrl=%#x gx=%#x ahb=%#x smmu_clk=%#x\n",
	    cx, rd32(va_gpucc + CC_CX_GDS_HW_CTRL), gx, rd32(va_gpucc + CC_AHB_CLK), smmu_clk);
	if (smmu_clk & CBCR_CLK_OFF) {
		return false;
	}

	/* Read GPU SMMU GR0 */
	uint32_t scr0 = rd32(va_smmu + SMMU_SCR0);
	uint32_t idr0 = rd32(va_smmu + SMMU_IDR0);
	uint32_t idr1 = rd32(va_smmu + SMMU_IDR1);
	uint32_t idr2 = rd32(va_smmu + SMMU_IDR2);
	uint32_t gfsr = rd32(va_smmu + SMMU_SGFSR);
	smmu_page = (idr1 >> 31) ? 0x10000u : 0x1000u;
	smmu_pages = 2u << ((idr1 >> 28) & 7u);
	smmu_banks = idr1 & 0xffu;
	smmu_smrs = idr0 & 0xffu;
	smmu_exids = (idr0 >> 8) & 1u;
	smmu_oas_code = (idr2 >> 4) & 0xfu;
	if (smmu_oas_code > 2u) {
		smmu_oas_code = 2u; /* 40-bit PA */
	}
	fuxi_say("fuxi-adreno: step 2: SMMU scr0=%#x idr0=%#x idr1=%#x idr2=%#x gfsr=%#x page=%#x pages=%u banks=%u smrs=%u exids=%u\n",
	    scr0, idr0, idr1, idr2, gfsr, smmu_page, smmu_pages, smmu_banks, smmu_smrs, smmu_exids);
	if (2u * smmu_pages * smmu_page > SIZE_SMMU || smmu_banks < 2 || smmu_smrs < 3) {
		fuxi_say("fuxi-adreno: step 2: unexpected SMMU geometry\n");
		return false;
	}
	if (scr0 & 1u) {
		uint32_t want = (scr0 & ~1u) | 0x406u | (smmu_exids ? 8u : 0u);
		wr32(va_smmu + SMMU_SCR0, want);
		settle();
		fuxi_say("fuxi-adreno: step 2: SMMU CLIENTPD cleared scr0 %#x -> %#x\n", scr0, rd32(va_smmu + SMMU_SCR0));
	}
	return true;
}

static bool
step_gmu_clocks_and_coldstart(const uint8_t *gmu_fw, uint64_t gmu_fw_size, const struct hfi_tables *tables)
{
	/* Allocate & map GMU SMMU bank 1 (SID 5, slot 2) once; warm CX wake reuses existing allocations */
	struct gmu_fw_hdr {
		uint32_t addr, size, type, val;
	};
	if (!gpu_gmu_bufs_allocated) {
	for (uint64_t at = 0; at + sizeof(struct gmu_fw_hdr) <= gmu_fw_size;) {
		struct gmu_fw_hdr b;
		memcpy(&b, gmu_fw + at, sizeof(b));
		at += sizeof(b) + b.size;
		if (at > gmu_fw_size) {
			fuxi_say("fuxi-adreno: step 3: truncated GMU firmware\n");
			return false;
		}
		if (b.size != 0 || (b.type != 1u && b.type != 7u)) {
			continue;
		}
		if (b.addr < GMU_TCM_SIZE || (b.addr >= GMU_DTCM_BASE && b.addr < GMU_DTCM_BASE + GMU_TCM_SIZE)) {
			continue;
		}
		if (b.addr >= GMU_DUMMY_IOVA && b.addr < GMU_DUMMY_IOVA + GMU_DUMMY_SIZE) {
			continue; /* covered by fixed gmu_dummy */
		}
		if (gmu_fw_buf_count >= sizeof(gmu_fw_bufs) / sizeof(gmu_fw_bufs[0]) || (b.addr & 4095u) || b.val > 0x200000u) {
			fuxi_say("fuxi-adreno: step 3: bad GMU fw block addr=%#x val=%#x\n", b.addr, b.val);
			return false;
		}
		if (!buf_alloc_map(&gmu_space, &gmu_fw_bufs[gmu_fw_buf_count++], b.addr, b.val, PTE_GMU_EXEC, false)) {
			fuxi_say("fuxi-adreno: step 3: alloc GMU block %#x failed\n", b.addr);
			return false;
		}
	}
	if (!buf_alloc_map(&gmu_space, &gmu_dummy, GMU_DUMMY_IOVA, GMU_DUMMY_SIZE, PTE_GMU_DATA, false) ||
	    !buf_alloc_map(&gmu_space, &gmu_log, GMU_LOG_IOVA, GMU_LOG_SIZE, PTE_GMU_DATA, false) ||
	    !buf_alloc_map(&gmu_space, &gmu_debug, GMU_DEBUG_IOVA, GMU_DEBUG_SIZE, PTE_GMU_DATA, false)) {
		fuxi_say("fuxi-adreno: step 3: alloc GMU fixed buffers failed\n");
		return false;
	}
	for (unsigned p = 0; p < 4; p++) {
		if (!buf_alloc_map(&gmu_space, &gmu_hfi_pages[p], GMU_HFI_IOVA + p * 4096u, 4096u, PTE_GMU_DATA, true)) {
			fuxi_say("fuxi-adreno: step 3: alloc GMU HFI page %u failed\n", p);
			return false;
		}
	}
	hfi_hdr = (volatile uint32_t *)gmu_hfi_pages[0].wcva;
	hfi_q[0] = (volatile uint32_t *)gmu_hfi_pages[1].wcva;
	hfi_q[1] = (volatile uint32_t *)gmu_hfi_pages[2].wcva;
	hfi_q[2] = (volatile uint32_t *)gmu_hfi_pages[3].wcva;
	gpu_gmu_bufs_allocated = true;
	}

	if (!smmu_enable_space(&gmu_space, false) || !smmu_attach_stream(GMU_SMR_SLOT, GMU_SID, GMU_BANK)) {
		return false;
	}
	gmu_smmu_on = true;

	/* GMU clocks on (GpuPowerBoard.h gpb_gmu_clocks_on) */
	uint32_t v = rd32(va_gcc_vote);
	if ((v & GCC_GPLL0_VOTES) != GCC_GPLL0_VOTES) {
		wr32(va_gcc_vote, v | GCC_GPLL0_VOTES);
		settle();
		sleep_us(10);
	}
	uint32_t p1m = rd32(va_gpucc + CC_PLL1 + PLL_MODE);
	uint32_t p1op = rd32(va_gpucc + CC_PLL1 + PLL_OPMODE);
	if (!((p1op & 1u) && (p1m & PLL_OUTCTRL))) {
		uint32_t p0m = rd32(va_gpucc + CC_PLL0 + PLL_MODE);
		uint32_t p0op = rd32(va_gpucc + CC_PLL0 + PLL_OPMODE);
		if (!((p0op & 1u) && (p0m & PLL_OUTCTRL))) {
			pll_configure(CC_PLL0, 0x1eu, 0xbaaau);
		}
		pll_configure(CC_PLL1, 0x16u, 0xeaaau);
		wr32(va_gpucc + CC_PLL1 + PLL_MODE, rd32(va_gpucc + CC_PLL1 + PLL_MODE) | PLL_RESET_N);
		wr32(va_gpucc + CC_PLL1 + PLL_OPMODE, 1u);
		settle();
		bool locked = false;
		for (unsigned i = 0; i < 1500; i++) {
			if (rd32(va_gpucc + CC_PLL1 + PLL_MODE) & PLL_LOCK_DET) {
				locked = true;
				break;
			}
			sleep_us(1);
		}
		if (!locked) {
			fuxi_say("fuxi-adreno: step 3: PLL1 failed to lock mode=%#x\n", rd32(va_gpucc + CC_PLL1 + PLL_MODE));
			return false;
		}
		wr32(va_gpucc + CC_PLL1 + PLL_USER_CTL, rd32(va_gpucc + CC_PLL1 + PLL_USER_CTL) | 7u);
		wr32(va_gpucc + CC_PLL1 + PLL_MODE, rd32(va_gpucc + CC_PLL1 + PLL_MODE) | PLL_OUTCTRL);
		settle();
	}
	if (!rcg_set(CC_HUB_RCGR, 5u, 5u) || !rcg_set(CC_GMU_RCGR, 3u, 3u)) {
		fuxi_say("fuxi-adreno: step 3: RCG switch failed hub=%#x gmu=%#x\n",
		    rd32(va_gpucc + CC_HUB_RCGR + 4), rd32(va_gpucc + CC_GMU_RCGR + 4));
		return false;
	}
	cbcr_enable(va_gpucc, CC_CXO_AON_CLK);
	cbcr_enable(va_gpucc, CC_DEMET_CLK);
	cbcr_enable(va_gpucc, CC_AHB_CLK);
	cbcr_enable(va_gpucc, CC_CX_GMU_CLK);
	cbcr_enable(va_gpucc, CC_CXO_CLK);
	cbcr_enable(va_gcc_gpu, GCC_DDRSS_GPU_AXI);
	cbcr_enable(va_gcc_gpu, GCC_GPU_MEMNOC_GFX);
	cbcr_enable(va_gpucc, CC_HUB_CX_INT_CLK);
	uint32_t cx_gmu = 0;
	for (unsigned i = 0; i < 500; i++) {
		cx_gmu = rd32(va_gpucc + CC_CX_GMU_CLK);
		if ((cx_gmu & CBCR_CLK_OFF) == 0) {
			break;
		}
		sleep_us(1);
	}
	fuxi_say("fuxi-adreno: step 3: GMU clocks on pll1=%#x hub=%#x gmu=%#x cx_gmu=%#x\n",
	    rd32(va_gpucc + CC_PLL1 + PLL_MODE), rd32(va_gpucc + CC_HUB_RCGR + 4),
	    rd32(va_gpucc + CC_GMU_RCGR + 4), cx_gmu);
	if (cx_gmu & CBCR_CLK_OFF) {
		return false;
	}

	/* Verify GMU reset state */
	uint32_t sysrst = rd32(va_gmu + GMU_OFF(REG_GMU_CM3_SYSRESET));
	uint32_t tcmret = rd32(va_cx_misc + CX_MISC_TCM_RET_CNTL);
	uint32_t rscbusy = rd32(va_rscc + RSCC_SEQ_BUSY_DRV0);
	uint32_t hfist = rd32(va_gmu + GMU_OFF(REG_GMU_HFI_CTRL_STATUS));
	fuxi_say("fuxi-adreno: step 4: GMU pre-start sysrst=%#x tcmret=%#x rscbusy=%#x hfist=%#x\n",
	    sysrst, tcmret, rscbusy, hfist);
	if (sysrst != 1u || rscbusy != 0u) {
		return false;
	}

	/* Clear & mask AO interrupts; program RSCC & PDC */
	wr32(va_gmu + GMU_OFF(REG_GMU_AO_IRQ_CLR), 0xffffffffu);
	wr32(va_gmu + GMU_OFF(REG_GMU_AO_IRQ_MASK), ~GMU_AO_FATAL_MASK);
	settle();
	for (unsigned i = 0; i < sizeof(sm8550_rsc_setup) / sizeof(sm8550_rsc_setup[0]); i++) {
		vm_offset_t dst = sm8550_rsc_setup[i].is_pdc ? va_pdc : va_rscc;
		wr32(dst + sm8550_rsc_setup[i].off, sm8550_rsc_setup[i].val);
	}
	settle();
	rsc_awake = true;
	wr32(va_gmu + GMU_OFF(REG_GMU_CX_FALNEXT_INTF), 1u);
	wr32(va_gmu + GMU_OFF(REG_GMU_CX_FAL_INTF), 1u);
	wr32(va_cx_misc + CX_MISC_TCM_RET_CNTL, 1u);
	settle();
	if (rd32(va_cx_misc + CX_MISC_TCM_RET_CNTL) != 1u) {
		fuxi_say("fuxi-adreno: step 4: TCM_RET_CNTL failed\n");
		return false;
	}

	hfi_init_queues();

	/* Load GMU firmware payload blocks (ITCM, DTCM, and memory blocks) */
	uint32_t tcm_wrong = 0;
	for (uint64_t at = 0; at + sizeof(struct gmu_fw_hdr) <= gmu_fw_size;) {
		struct gmu_fw_hdr b;
		const uint8_t *data = gmu_fw + at + sizeof(b);
		memcpy(&b, gmu_fw + at, sizeof(b));
		at += sizeof(b) + b.size;
		if (b.size == 0) {
			continue;
		}
		if (b.addr < GMU_TCM_SIZE && b.addr + b.size <= GMU_TCM_SIZE) {
			uint32_t base = GMU_OFF(REG_GMU_CM3_ITCM_START) + b.addr;
			for (uint32_t off = 0; off + 4 <= b.size; off += 4) {
				uint32_t w = le32(data + off);
				wr32(va_gmu + base + off, w);
				if (rd32(va_gmu + base + off) != w) {
					tcm_wrong++;
				}
			}
		} else if (b.addr >= GMU_DTCM_BASE && b.addr + b.size <= GMU_DTCM_BASE + GMU_TCM_SIZE) {
			uint32_t base = GMU_OFF(REG_GMU_CM3_DTCM_START) + (b.addr - GMU_DTCM_BASE);
			for (uint32_t off = 0; off + 4 <= b.size; off += 4) {
				uint32_t w = le32(data + off);
				wr32(va_gmu + base + off, w);
				if (rd32(va_gmu + base + off) != w) {
					tcm_wrong++;
				}
			}
		} else {
			bool placed = false;
			for (unsigned k = 0; k < gmu_fw_buf_count; k++) {
				if (b.addr >= gmu_fw_bufs[k].iova &&
				    (uint64_t)b.addr + b.size <= gmu_fw_bufs[k].iova + gmu_fw_bufs[k].size) {
					memcpy((void *)(gmu_fw_bufs[k].kva + (b.addr - gmu_fw_bufs[k].iova)), data, b.size);
					to_memory(gmu_fw_bufs[k].kva, gmu_fw_bufs[k].size);
					placed = true;
					break;
				}
			}
			if (!placed) {
				fuxi_say("fuxi-adreno: step 4: unmapped GMU payload addr=%#x size=%#x\n", b.addr, b.size);
				return false;
			}
		}
	}
	if (tcm_wrong != 0) {
		fuxi_say("fuxi-adreno: step 4: GMU TCM readback errors=%u\n", tcm_wrong);
		return false;
	}
	uint32_t fw_ver = rd32(va_gmu + GMU_OFF(REG_GMU_CM3_DTCM_START + 0xff8u));
	uint32_t pwr_ver = rd32(va_gmu + GMU_OFF(REG_GMU_CM3_DTCM_START + 0xffau));
	uint32_t hfi_ver = rd32(va_gmu + GMU_OFF(REG_GMU_CM3_DTCM_START + 0xffcu));
	fuxi_say("fuxi-adreno: step 4: GMU fw loaded core=%#x pwr=%#x hfi=%#x\n", fw_ver, pwr_ver, hfi_ver);

	/* Configure GMU registers & release CM3 reset (ShengGmu.c:163-197) */
	wr32(va_gmu + GMU_OFF(REG_GMU_CM3_FW_INIT_RES), 0u);
	wr32(va_gmu + GMU_OFF(REG_GMU_CM3_BOOT_CONFIG), 2u);
	wr32(va_gmu + GMU_OFF(REG_GMU_HFI_QTBL_ADDR), GMU_HFI_IOVA);
	wr32(va_gmu + GMU_OFF(REG_GMU_HFI_QTBL_INFO), 1u);
	wr32(va_gmu + GMU_OFF(REG_GMU_AHB_FENCE_RNG0), 0x80000000u | (0x32u << 18) | 0x8a0u);
	wr32(va_gmu + GMU_OFF(REG_GMU_CM3_CFG), 0x4052u);
	wr32(va_gmu + GMU_OFF(REG_GMU_GENERAL_10), A740_GMU_FW_CHIP_ID);
	wr32(va_gmu + GMU_OFF(REG_GMU_GENERAL_8), GMU_LOG_IOVA | 3u);
	for (unsigned i = 0; i < 4; i++) {
		gpu_wr(A740_GBIF_QSB_SIDE0 + i, 0x71620u);
	}
	wr32(va_gmu + GMU_OFF(REG_GMU_SYS_BUS_CONFIG), 1u);
	wr32(va_gmu + GMU_OFF(REG_GMU_ICACHE_CONFIG), 1u);
	wr32(va_gmu + GMU_OFF(REG_GMU_DCACHE_CONFIG), 1u);
	wr32(va_gmu + GMU_OFF(REG_GMU_CM3_SYSRESET), 1u);
	wr32(va_gmu + GMU_OFF(REG_GMU_GENERAL_9), 0u);
	settle();

	gmu_running = true;
	wr32(va_gmu + GMU_OFF(REG_GMU_CM3_SYSRESET), 0u);
	settle();

	uint32_t init_mask = (fw_ver <= 0x20010004u) ? 0xffffffffu : 0x1ffu;
	uint32_t init_want = (init_mask == 0xffffffffu) ? 0xbabefaceu : 0x100u;
	uint32_t res = 0;
	bool fw_ready = false;
	for (unsigned i = 0; i < 2000; i++) {
		res = rd32(va_gmu + GMU_OFF(REG_GMU_CM3_FW_INIT_RES));
		if ((res & init_mask) == init_want) {
			fw_ready = true;
			break;
		}
		if ((rd32(va_gmu + GMU_OFF(REG_GMU_AO_IRQ_STATUS)) & GMU_AO_FATAL_MASK) ||
		    (rd32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_INFO)) & GMU_CM3_FATAL_MASK)) {
			break;
		}
		sleep_us(100);
	}
	if (!fw_ready || smmu_check_fault(&gmu_space)) {
		fuxi_say("fuxi-adreno: step 4: GMU boot failed res=%#x ao=%#x g2h=%#x\n",
		    res, rd32(va_gmu + GMU_OFF(REG_GMU_AO_IRQ_STATUS)),
		    rd32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_INFO)));
		return false;
	}

	wr32(va_gmu + GMU_OFF(REG_GMU_HFI_CTRL_INIT), 1u);
	settle();
	bool hfi_ready = false;
	for (unsigned i = 0; i < 2000; i++) {
		if (rd32(va_gmu + GMU_OFF(REG_GMU_HFI_CTRL_STATUS)) & 1u) {
			hfi_ready = true;
			break;
		}
		sleep_us(100);
	}
	if (!hfi_ready) {
		fuxi_say("fuxi-adreno: step 4: HFI ctrl init timeout st=%#x\n",
		    rd32(va_gmu + GMU_OFF(REG_GMU_HFI_CTRL_STATUS)));
		return false;
	}
	gmu_hfi_up = true;
	fuxi_say("fuxi-adreno: step 4: GMU RUNNING & HFI READY (res=%#x hfi=%#x)\n",
	    res, rd32(va_gmu + GMU_OFF(REG_GMU_HFI_CTRL_STATUS)));

	/* HFI startup handshake (AdrenoHfiStartupRun + mainline Linux 365075b7 HFI_FEATURE_IFPC) */
	uint32_t core_start = 0;
	if (!hfi_exchange("perf_table", 4u, tables->perf, 58u, 500u) ||
	    !hfi_exchange("bw_table", 3u, tables->bw, 159u, 500u)) {
		return false;
	}
	gpu_ifpc_hfi_ok = false;
	if (gpu_ifpc_want) {
		/* 1.5 ms 滞回 (28800 XO cycles @ 19.2MHz)：帧内多次提交零中途断电抖动，帧间空隙 (5~6ms) 与静默照旧 100% 塌陷 0 mW */
		uint32_t ifpc_msg[3] = { 9u /* HFI_FEATURE_IFPC */, 1u, 0x7080u };
		gpu_ifpc_hfi_ok = hfi_exchange("feature_ifpc", 11u /* HFI_H2F_FEATURE_CTRL */, ifpc_msg, 3u, 500u);
		fuxi_say("fuxi-adreno: step 4: HFI_FEATURE_IFPC %s\n", gpu_ifpc_hfi_ok ? "ACKed" : "rejected (fallback always-on)");
	}
	if (!hfi_exchange("core_fw_start", 14u, &core_start, 1u, 500u) ||
	    !hfi_exchange("start", 10u, NULL, 0u, 500u)) {
		return false;
	}
	fuxi_say("fuxi-adreno: step 4: HFI STARTUP COMPLETE (ifpc_hfi=%u)\n", gpu_ifpc_hfi_ok ? 1u : 0u);
	return true;
}

static bool
step_gx_power_on(uint32_t opp_idx)
{
	if (opp_idx < 1u) {
		opp_idx = 1u;
	}
	if (opp_idx >= FUXI_GPU_OPP_COUNT) {
		opp_idx = (uint32_t)FUXI_GPU_OPP_COUNT - 1u;
	}
	uint32_t bw_idx = 1u;
	for (uint32_t i = 1; i < FUXI_BW_COUNT; i++) {
		if (fuxi_bw_table[i] == fuxi_gpu_opps[opp_idx].kbps) {
			bw_idx = i;
			break;
		}
	}
	core_khz = fuxi_gpu_opps[opp_idx].khz;
	gpu_cur_opp = opp_idx;
	/*
	 * r764 SM8550 满血安全调优 (S1): 默认 Stage 3 开放原厂 OPP 8 (680 MHz / lvl 192 / 16.50 GB/s
	 * + RPMh 0x3fff/0x3fff LPDDR5X-8533/LLCC 满格带宽票)，仍严格尊重 fuxi_gpu_speed=<1..8> 覆写，
	 * 空载依旧秒落 OPP 1 (220 MHz) + GMU IFPC 0mW，OPP 6 保留 10.69 GB/s 消除带宽悬崖。
	 */
	gpu_max_opp = opp_idx;
	gpu_freq_mhz_sysctl = (int)(core_khz / 1000u);

	wr32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_CLR), 0xffffffffu);
	wr32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_MASK), ~(1u << 23));
	settle();
	uint32_t gx_before = rd32(va_gmu + GMU_OFF(REG_GMU_SPTPRAC_STATUS));

	uint32_t vote[3] = { 1u, opp_idx, bw_idx };
	if (!hfi_exchange("gx_bw_perf_vote", 30u, vote, 3u, 500u)) {
		return false;
	}

	/* OOB GPU_SET: set bit 30, poll ack bit 31 */
	wr32(va_gmu + GMU_OFF(REG_GMU_H2G_INTR_SET), 1u << 30);
	settle();
	bool acked = false;
	for (unsigned i = 0; i < 500; i++) {
		if (rd32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_INFO)) & (1u << 31)) {
			acked = true;
			break;
		}
		sleep_us(100);
	}
	oob_gpu_set = true;
	wr32(va_gmu + GMU_OFF(REG_GMU_G2H_INTR_CLR), 1u << 31);
	settle();

	uint32_t gx_after = rd32(va_gmu + GMU_OFF(REG_GMU_SPTPRAC_STATUS));
	uint32_t gx_gdscr = rd32(va_gpucc + CC_GX_GDSCR);
	if (!acked || (gx_after & 3u) != 0) {
		fuxi_say("fuxi-adreno: step 5: GX power-on failed ack=%u gx=%#x->%#x gdscr=%#x\n",
		    acked ? 1u : 0u, gx_before, gx_after, gx_gdscr);
		return false;
	}
	uint32_t rbbm = gpu_rd(A740_RBBM_STATUS);
	uint32_t gbif = gpu_rd(A740_GBIF_HALT);
	fuxi_say("fuxi-adreno: step 5: GX POWERED ON (%u MHz opp=%u bw=%u) gx=%#x->%#x gdscr=%#x RBBM_STATUS=%#x GBIF_HALT=%#x\n",
	    core_khz / 1000u, opp_idx, bw_idx, gx_before, gx_after, gx_gdscr, rbbm, gbif);
	return true;
}

static void
a740_hw_init(void)
{
	gpu_wr(A740_GBIF_HALT, 0u);
	(void)gpu_rd(A740_GBIF_HALT);
	gpu_wr(A740_RBBM_GBIF_HALT, 0u);
	(void)gpu_rd(A740_RBBM_GBIF_HALT);
	gpu_wr(A740_SECVID_TSB_CNTL, 0u);
	gpu_wr64(A740_SECVID_TSB_BASE, 0ULL);
	gpu_wr(A740_SECVID_TSB_SIZE, 0u);

	wr32(va_gmu + GMU_OFF(REG_GMU_CGC_MODE_CNTL), 0x00020202u);
	wr32(va_gmu + GMU_OFF(REG_GMU_CGC_DELAY_CNTL), 0x00010111u);
	wr32(va_gmu + GMU_OFF(REG_GMU_CGC_HYST_CNTL), 0x00005555u);
	if (gpu_rd(A740_RBBM_CLOCK_CNTL) != 0x8aa8aa82u) {
		for (unsigned i = 0; i < sizeof(a740_hwcg) / sizeof(a740_hwcg[0]); i++) {
			gpu_wr(a740_hwcg[i][0], a740_hwcg[i][1]);
		}
		gpu_wr(A740_RBBM_CLOCK_CNTL, 0x8aa8aa82u);
	}
	gpu_wr(A740_RBBM_GBIF_QOS, 0x02120212u);
	gpu_wr(A740_UCHE_GBIF_GX_CFG, 0x010240e0u);
	gpu_wr(A740_RBBM_GPU_BUSY_MASK, 0xffffffffu);
	gpu_wr64(A740_UCHE_TRAP_BASE, 0x1fffffffff000ULL);
	gpu_wr64(A740_UCHE_WT_BASE, 0x1fffffffff000ULL);
	gpu_wr64(A740_UCHE_GMEM_MIN, A740_GMEM_BASE);
	gpu_wr64(A740_UCHE_GMEM_MAX, A740_GMEM_BASE + A740_GMEM_SIZE - 1ULL);
	/* Mesa 26.2 freedreno_devices.py:923-962 A740 exact UCHE L2 way partitioning (NOT A6xx 1<<23) */
	gpu_wr(A740_UCHE_UNKNOWN_0E10, 0x00000000u);
	gpu_wr(A740_UCHE_UNKNOWN_0E11, 0x00000000u);
	gpu_wr(A740_UCHE_UNKNOWN_0E12, 0x00000000u);
	gpu_wr(A740_UCHE_CACHE_WAYS, 0x00040004u);
	gpu_wr(A740_CP_AHB_CNTL, 1u);
	gpu_wr(A740_RBBM_PERFCTR_CNTL, 1u);
	gpu_wr(A740_RBBM_HANG_INT_CNTL, (1u << 30) | 0xcfffffu);
	gpu_wr(A740_UCHE_CLIENT_PF, (1u << 7) | 1u);

	gpu_wr(A740_CP_PROTECT_CNTL, (1u << 0) | (1u << 1) | (1u << 3));
	for (unsigned i = 0; i < sizeof(a740_protect) / sizeof(a740_protect[0]); i++) {
		gpu_wr(A740_CP_PROTECT + a740_protect[i][0], a740_protect[i][1]);
	}
	gpu_wr(A740_UCHE_CMDQ_CONFIG, (6u << 16) | (6u << 12) | (9u << 8) | (1u << 3) | (1u << 2) | 2u);
	gpu_wr(A740_CP_APRIV_CNTL, 0x6fu);
	gpu_wr(A740_CP_BV_APRIV_CNTL, 0x0fu);
	gpu_wr(A740_CP_LPAC_APRIV_CNTL, 0x0fu);
	gpu_wr(A740_RB_CMP_DBG_ECO, gpu_rd(A740_RB_CMP_DBG_ECO) | (1u << 11));

	/* SM8550 UBWC 4.0 (hbb=16, swizzle 2+3, AMSBC, rgb565 predicator, macrotile) */
	gpu_wr(A740_RB_NC_MODE_CNTL, (1u << 11) | (1u << 4) | (3u << 1));
	gpu_wr(A740_TPL1_NC_MODE_CNTL, 3u << 1);
	gpu_wr(A740_SP_NC_MODE_CNTL, (2u << 4) | (3u << 1));
	for (uint32_t pipe = 1; pipe <= 2; pipe++) {
		gpu_wr(A740_CP_APERTURE_HOST, pipe << 12);
		gpu_wr(A740_GRAS_NC_MODE_CNTL, 3u << 5);
	}
	gpu_wr(A740_CP_APERTURE_HOST, 0u);
	gpu_wr(A740_UCHE_MODE_CNTL, 3u << 21);
	gpu_wr(A740_RBBM_NC_MODE_CNTL, 1u);

	/*
	 * Seed Mesa 26.2 a740_raw_magic_regs & TPL1_BICUBIC_WEIGHTS_TABLE(0..4) BEFORE
	 * core_pwrup snapshots them in step_core_smmu_cp_and_submit(), so GMU IFPC wakeups
	 * restore valid A740 TPL1/SP/RB_CCU/GRAS/VPC/PC/VFD state instead of 0x00000000.
	 */
	gpu_wr(A740_TPL1_DBG_ECO_CNTL, 0x11100000u);
	gpu_wr(A740_TPL1_DBG_ECO_CNTL1, 0x00040724u);
	gpu_wr(A740_TPL1_BICUBIC_TBL0 + 0u, 0x00000000u);
	gpu_wr(A740_TPL1_BICUBIC_TBL0 + 1u, 0x3fe05ff4u);
	gpu_wr(A740_TPL1_BICUBIC_TBL0 + 2u, 0x3fa0ebeeu);
	gpu_wr(A740_TPL1_BICUBIC_TBL0 + 3u, 0x3f5193edu);
	gpu_wr(A740_TPL1_BICUBIC_TBL0 + 4u, 0x3f0243f0u);
	gpu_wr(A740_SP_DBG_ECO_CNTL, 0x10000000u);
	gpu_wr(A740_SP_CHICKEN_BITS, 0x10001400u);
	gpu_wr(A740_SP_CHICKEN_BITS_1, 0x00400400u);
	gpu_wr(A740_SP_CHICKEN_BITS_2, 0x00430800u);
	gpu_wr(A740_SP_CHICKEN_BITS_3, 0x00000000u);
	gpu_wr(A740_SP_HLSQ_TIMEOUT_DP, 0x00000080u);
	gpu_wr(A740_PC_MODE_CNTL, 0x00001f1fu);
	gpu_wr(A740_PC_DBG_ECO_CNTL, 0x00100000u);
	gpu_wr(A740_PC_UNKNOWN_9E24, 0x21585600u);
	gpu_wr(A740_VFD_DBG_ECO_CNTL, 0x00008000u);
	gpu_wr(A740_GRAS_DBG_ECO_CNTL, 0x00004800u);
	gpu_wr(A740_RB_CCU_DBG_ECO, 0x02080000u);
	gpu_wr(A740_VPC_DBG_ECO_CNTL, 0x02000000u);
	gpu_wr(A740_RBBM_INT_CLEAR_CMD, 0xffffffffu);
	gpu_wr(A740_RBBM_INT_0_MASK, 0x33d283c2u);
	/* 启用 A740 硬件 IFPC 计数器 (XOCLK4 countable 4)，对齐小米 SM8550 原厂 adreno_gen7.c:L613 */
	wr32(va_gmu + GMU_OFF(REG_GMU_PWR_CNTR_SEL_1), 0x4u);
	wr32(va_gmu + GMU_OFF(REG_GMU_PWR_CNTR_EN), 1u);
	gpu_wr64(A740_CP_SQE_INSTR_BASE, GPU_SQE_IOVA);
	settle();
}

static bool
step_core_smmu_cp_and_submit(void)
{
	uint64_t sqe_size = 0;
	int disk = -1;
	const uint8_t *sqe_fw = hakios_image_file("fw", "a740_sqe.fw", &sqe_size, &disk);
	if (sqe_fw == NULL || sqe_size < 8 || sqe_size - 4 > GPU_SQE_SIZE) {
		fuxi_say("fuxi-adreno: step 6: missing/invalid fw/a740_sqe.fw (size=%llu)\n", sqe_size);
		return false;
	}
	fuxi_say("fuxi-adreno: step 6: fw/a740_sqe.fw %llu bytes on /dev/md%d\n", sqe_size, disk);

	/* Allocate GPU SMMU bank 0 kernel buffers below 16 MiB GMEM window */
	if (!buf_alloc_map(&core_space, &core_sqe, GPU_SQE_IOVA, GPU_SQE_SIZE, PTE_CORE_RO, false) ||
	    !buf_alloc_map(&core_space, &core_ring, GPU_RING_IOVA, GPU_RING_SIZE, PTE_CORE_RW, false) ||
	    !buf_alloc_map(&core_space, &core_memptrs, GPU_MEMPTRS_IOVA, 4096u, PTE_CORE_RW, true) ||
	    !buf_alloc_map(&core_space, &core_pwrup, GPU_PWRUP_IOVA, 4096u, PTE_CORE_RW, false) ||
	    !buf_alloc_map(&core_space, &core_scratch, GPU_SCRATCH_IOVA, 4096u, PTE_CORE_RW, true)) {
		fuxi_say("fuxi-adreno: step 6: alloc GPU kernel buffers failed\n");
		return false;
	}

	/* Copy SQE microcode without its first 4-byte dword */
	memcpy((void *)core_sqe.kva, sqe_fw + 4, (size_t)(sqe_size - 4));
	to_memory(core_sqe.kva, GPU_SQE_SIZE);

	if (!smmu_enable_space(&core_space, true) ||
	    !smmu_attach_stream(0, 0, CORE_BANK) ||
	    !smmu_attach_stream(1, 1, CORE_BANK)) {
		return false;
	}
	core_smmu_on = true;

	a740_hw_init();

	/* Program Ring 0 (32 KiB, block 32 bytes; hardware rptr shadow at memptrs+0) */
	uint32_t rb_cntl = 12u | (2u << 8);
	gpu_wr64(A740_CP_RB_BASE, GPU_RING_IOVA);
	gpu_wr(A740_CP_RB_CNTL, rb_cntl);
	gpu_wr64(A740_CP_RB_RPTR_ADDR, GPU_MEMPTRS_IOVA);
	gpu_wr(A740_CP_RB_WPTR, 0u);
	gpu_wr(A740_CP_SCRATCH_REG2, 0u);
	gpu_wr64(A740_CP_BV_RB_RPTR_ADDR, GPU_MEMPTRS_IOVA + 8ULL);
	settle();
	ring_wptr = gpu_rd(A740_CP_RB_RPTR);
	gpu_fence = 0;

	/* Start SQE */
	core_running = true;
	gpu_wr(A740_CP_SQE_CNTL, 1u);
	settle();

	/*
	 * Build A740 power-up register list (mainline Linux a6xx_gpu.h cpu_gpu_lock + a6xx_gpu.c:L809-879):
	 *   1. pwrup[12] = ifpc_list_len (58 pairs when HFI_FEATURE_IFPC ACKed)
	 *   2. pwrup[13] = preemption_list_len (16 pairs)
	 *   3. pwrup[14..15] = dynamic_list_len (2 triplets: GRAS_NC_MODE_CNTL for PIPE_BR & PIPE_BV)
	 */
	uint8_t *pwrup = (uint8_t *)core_pwrup.kva;
	bzero(pwrup, 4096);
	uint32_t *cur = (uint32_t *)(pwrup + 16);
	if (gpu_ifpc_hfi_ok) {
		pwrup[12] = (uint8_t)(sizeof(a740_ifpc_regs) / sizeof(a740_ifpc_regs[0]));
		for (unsigned i = 0; i < sizeof(a740_ifpc_regs) / sizeof(a740_ifpc_regs[0]); i++) {
			*cur++ = a740_ifpc_regs[i];
			*cur++ = gpu_rd(a740_ifpc_regs[i]);
		}
	}
	pwrup[13] = (uint8_t)(sizeof(a740_pwrup_regs) / sizeof(a740_pwrup_regs[0]));
	for (unsigned i = 0; i < sizeof(a740_pwrup_regs) / sizeof(a740_pwrup_regs[0]); i++) {
		*cur++ = a740_pwrup_regs[i];
		*cur++ = gpu_rd(a740_pwrup_regs[i]);
	}
	if (gpu_ifpc_hfi_ok) {
		uint16_t dyn_cnt = 0;
		for (uint32_t pipe = 1u; pipe <= 2u; pipe++) {
			gpu_wr(A740_CP_APERTURE_HOST, pipe << 12);
			*cur++ = pipe << 12;
			*cur++ = A740_GRAS_NC_MODE_CNTL;
			*cur++ = gpu_rd(A740_GRAS_NC_MODE_CNTL);
			dyn_cnt++;
		}
		gpu_wr(A740_CP_APERTURE_HOST, 0u);
		*(uint16_t *)(pwrup + 14) = dyn_cnt;
	}
	to_memory(core_pwrup.kva, 4096);

	/* CP_THREAD_CONTROL (CONCURRENT_BIN_DISABLE) + CP_ME_INIT + fence */
	uint32_t me_init[10] = {
		pm4_type7(PM4_THREAD_CONTROL, 1u),
		1u << 27,
		pm4_type7(PM4_ME_INIT, 7u),
		(1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8),
		0x00000003u,
		0x20000000u,
		0x00000002u,
		(uint32_t)GPU_PWRUP_IOVA,
		(uint32_t)(GPU_PWRUP_IOVA >> 32),
		1u << 31,
	};
	uint32_t f1 = ring_submit_simple(me_init, 10u);
	if (!ring_wait_fence(f1, 500u) || smmu_check_fault(&core_space)) {
		fuxi_say("fuxi-adreno: step 6: CP_ME_INIT failed (fence %u/%u)\n", ring_fence_read(), f1);
		hakios_gpu_report("CP_ME_INIT timeout");
		return false;
	}
	fuxi_say("fuxi-adreno: step 6: CP_ME_INIT FENCE PASSED (%u) RBBM_STATUS=%#x\n", f1, gpu_rd(A740_RBBM_STATUS));

	/* Real GPU submission #1: CP_MEM_WRITE 0x5e9a740 to scratch[0] */
	volatile uint32_t *scratch = (volatile uint32_t *)core_scratch.wcva;
	scratch[0] = 0;
	settle();
	uint32_t mw[4] = {
		pm4_type7(PM4_MEM_WRITE, 3u),
		(uint32_t)GPU_SCRATCH_IOVA,
		(uint32_t)(GPU_SCRATCH_IOVA >> 32),
		0x05e9a740u,
	};
	uint32_t f2 = ring_submit_simple(mw, 4u);
	if (!ring_wait_fence(f2, 500u) || smmu_check_fault(&core_space)) {
		fuxi_say("fuxi-adreno: step 6: CP_MEM_WRITE fence failed (%u/%u)\n", ring_fence_read(), f2);
		hakios_gpu_report("CP_MEM_WRITE timeout");
		return false;
	}
	__asm__ volatile ("dmb oshld" ::: "memory");
	uint32_t got_word = scratch[0];
	fuxi_say("fuxi-adreno: step 6: CP_MEM_WRITE fence=%u readback=%#x (%s)\n",
	    f2, got_word, got_word == 0x05e9a740u ? "PASS" : "MISMATCH");
	if (got_word != 0x05e9a740u) {
		return false;
	}

	/* Real GPU submission #2: CP_MEMCPY 1023 dwords from SQE to scratch+4 */
	for (unsigned i = 1; i < 1024; i++) {
		scratch[i] = 0;
	}
	settle();
	uint64_t dst_iova = GPU_SCRATCH_IOVA + 4ULL;
	uint32_t mc[7] = {
		pm4_type7(PM4_MEMCPY, 5u),
		1023u,
		(uint32_t)GPU_SQE_IOVA,
		(uint32_t)(GPU_SQE_IOVA >> 32),
		(uint32_t)dst_iova,
		(uint32_t)(dst_iova >> 32),
		pm4_type7(PM4_WAIT_MEM_WRITES, 0u),
	};
	uint32_t f3 = ring_submit_simple(mc, 7u);
	if (!ring_wait_fence(f3, 500u) || smmu_check_fault(&core_space)) {
		fuxi_say("fuxi-adreno: step 6: CP_MEMCPY fence failed (%u/%u)\n", ring_fence_read(), f3);
		hakios_gpu_report("CP_MEMCPY timeout");
		return false;
	}
	__asm__ volatile ("dmb oshld" ::: "memory");
	const uint32_t *sqe_ref = (const uint32_t *)core_sqe.kva;
	unsigned matched = 0;
	for (unsigned i = 0; i < 1023; i++) {
		if (scratch[1 + i] == sqe_ref[i]) {
			matched++;
		}
	}
	fuxi_say("fuxi-adreno: step 6: CP_MEMCPY fence=%u matched=%u/1023 (%s)\n",
	    f3, matched, matched == 1023 ? "PASS" : "MISMATCH");
	return matched == 1023;
}

static void
dump_tz_log_tail(void)
{
	vm_offset_t ptr_va = ml_io_map(PHYS_TZ_LOG_PAGE, SIZE_TZ_LOG_MAP);
	if (ptr_va == 0) {
		fuxi_say("fuxi-adreno: tz-log map failed\n");
		return;
	}
	uint32_t diag_pa = rd32(ptr_va + TZ_LOG_OFF);
	uint32_t hyp_addr = rd32(ptr_va + TZ_LOG_OFF + 0x410u);
	uint32_t hyp_size = rd32(ptr_va + TZ_LOG_OFF + 0x414u);
	fuxi_say("fuxi-adreno: tz-log ptr=%#x hyp=%#x/%#x\n", diag_pa, hyp_addr, hyp_size);
	if (diag_pa < 0x10000000u || (diag_pa & 0xfffu) != 0) {
		return;
	}
	vm_offset_t base = ml_io_map((vm_offset_t)diag_pa, 0x3000u);
	if (base == 0) {
		return;
	}
	uint32_t magic = rd32(base + 0x00), ver = rd32(base + 0x04), cpus = rd32(base + 0x08);
	uint32_t ring_off = rd32(base + 0x1c), ring_len = rd32(base + 0x20);
	fuxi_say("fuxi-adreno: tz-diag@%#x magic=%#x ver=%#x cpus=%u ring_off=%#x ring_len=%#x\n",
	    diag_pa, magic, ver, cpus, ring_off, ring_len);
	if (ring_off < 0x3000u && ring_len > 8u && ring_off + ring_len <= 0x3000u) {
		uint32_t wrap = rd32(base + ring_off);
		uint32_t pos = rd32(base + ring_off + 4u);
		uint32_t data_off = ring_off + 8u;
		uint32_t data_len = ring_len - 8u;
		fuxi_say("fuxi-adreno: tz-log ring wrap=%u pos=%u data_len=%u\n", wrap, pos, data_len);
		char buf[257];
		uint32_t n = 0;
		uint32_t cur = pos % data_len;
		uint32_t back = data_len < 256u ? data_len : 256u;
		uint32_t start = (cur + data_len - back) % data_len;
		for (uint32_t i = 0; i < back; i++) {
			uint32_t off = data_off + ((start + i) % data_len);
			uint32_t w = rd32(base + (off & ~3u));
			uint8_t ch = (uint8_t)((w >> ((off & 3u) * 8u)) & 0xffu);
			if (ch == '\r' || ch == '\n') {
				buf[n++] = '|';
			} else if (ch >= 0x20 && ch <= 0x7e) {
				buf[n++] = (char)ch;
			}
		}
		buf[n] = 0;
		if (n > 0) {
			fuxi_say("fuxi-adreno: tz-log tail: %s\n", buf);
		}
	}
}

static bool
step_zap_and_secure_exit(void)
{
	uint32_t nozap = 0;
	if (PE_parse_boot_argn("fuxi_gpu_nozap", &nozap, sizeof(nozap)) && nozap != 0) {
		fuxi_say("fuxi-adreno: step 7: skipped by fuxi_gpu_nozap=1\n");
		return true;
	}

	uint64_t mdt_size = 0, b01_size = 0;
	int d0 = -1, d1 = -1;
	const uint8_t *mdt = hakios_image_file("fw", "a740_zap.mdt", &mdt_size, &d0);
	const uint8_t *b01 = hakios_image_file("fw", "a740_zap.b01", &b01_size, &d1);
	if (mdt == NULL || b01 == NULL || mdt_size < 52 || mdt_size > 4096 || b01_size == 0 || b01_size > SIZE_ZAP_MEM) {
		fuxi_say("fuxi-adreno: step 7: missing/invalid zap fw mdt=%llu b01=%llu\n", mdt_size, b01_size);
		return false;
	}
	if (memcmp(mdt, "\x7f""ELF\x01", 5) != 0) {
		fuxi_say("fuxi-adreno: step 7: zap mdt not ELF32\n");
		return false;
	}
	uint32_t phoff = le32(mdt + 28);
	uint16_t phent = le16(mdt + 42), phnum = le16(mdt + 44);
	if (phent != 32 || phnum < 2 || phnum > 16 || phoff + (uint32_t)phnum * 32u > mdt_size) {
		fuxi_say("fuxi-adreno: step 7: invalid zap phdrs\n");
		return false;
	}

	/* Locate PT_LOAD segment (b01) and verify size fits gpu_micro_code_mem (0x9b09a000, 0x2000) */
	uint64_t lo = ~0ULL, hi = 0;
	bool relocate = false;
	uint32_t seg_filesz = 0, seg_memsz = 0;
	for (uint16_t i = 0; i < phnum; i++) {
		const uint8_t *ph = mdt + phoff + i * 32u;
		uint32_t type = le32(ph), pa = le32(ph + 12), filesz = le32(ph + 16), memsz = le32(ph + 20), flags = le32(ph + 24);
		if (type != 1u || ((flags >> 24) & 7u) == 2u || memsz == 0) {
			continue;
		}
		if (flags & (1u << 27)) {
			relocate = true;
		}
		if (pa < lo) {
			lo = pa;
		}
		uint64_t end = ((uint64_t)pa + memsz + 0xfffULL) & ~0xfffULL;
		if (end > hi) {
			hi = end;
		}
		seg_filesz = filesz;
		seg_memsz = memsz;
	}
	if (lo >= hi || hi - lo > SIZE_ZAP_MEM || seg_filesz > b01_size || seg_filesz > seg_memsz) {
		fuxi_say("fuxi-adreno: step 7: zap segment range invalid lo=%#llx hi=%#llx b01=%llu\n", lo, hi, b01_size);
		return false;
	}

	/*
	 * 1. PAS init_image: per Linux qcom_scm_pas_init_image, the hypervisor creates the
	 * SHM bridge automatically for PIL metadata; never pre-create an SHM bridge on meta_pa.
	 * Prefer the EFI < 4 GiB WC page (fuxi_low_pa), falling back to a 16K-aligned kernel page.
	 */
	uint64_t low_pa = 0;
	struct scm_res sr = { -1, 0, 0 };
	if (PE_parse_boot_argn("fuxi_low_pa", &low_pa, sizeof(low_pa)) && low_pa != 0 && (low_pa & 4095ULL) == 0 &&
	    low_pa < 0x100000000ULL) {
		if (gpu_va_zap_low4g == 0) {
			gpu_va_zap_low4g = ml_io_map_wcomb((vm_offset_t)low_pa, 4096);
		}
		vm_offset_t mva = gpu_va_zap_low4g;
		if (mva != 0) {
			volatile uint8_t *md = (volatile uint8_t *)mva;
			for (uint32_t i = 0; i < 4096; i++) {
				md[i] = i < mdt_size ? mdt[i] : 0;
			}
			settle();
			sr = scm_call(SCM_PIL(0x01), 2ULL | (2ULL << 6), GPU_PAS_ID, low_pa, 0);
			fuxi_say("fuxi-adreno: step 7: PAS init_image(low4G pa=%#llx) a0=%#llx a1=%#llx\n",
			    low_pa, (uint64_t)sr.a0, sr.a1);
		}
	}
	if (sr.a0 != 0 || sr.a1 != 0) {
		if (gpu_va_zap_hi16k == 0) {
			(void)kmem_alloc(kernel_map, &gpu_va_zap_hi16k, 16384, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT);
		}
		vm_offset_t meta_va = gpu_va_zap_hi16k;
		if (meta_va != 0) {
			memcpy((void *)meta_va, mdt, (size_t)mdt_size);
			to_memory(meta_va, 4096);
			uint64_t hi_pa = kvtophys(meta_va);
			sr = scm_call(SCM_PIL(0x01), 2ULL | (2ULL << 6), GPU_PAS_ID, hi_pa, 0);
			fuxi_say("fuxi-adreno: step 7: PAS init_image(hi16K pa=%#llx) a0=%#llx a1=%#llx\n",
			    hi_pa, (uint64_t)sr.a0, sr.a1);
		}
	}
	if (sr.a0 != 0 || sr.a1 != 0) {
		dump_tz_log_tail();
		return false;
	}

	/* 2. PAS mem_setup (when relocatable) */
	if (relocate) {
		sr = scm_call(SCM_PIL(0x02), 3ULL, GPU_PAS_ID, PHYS_ZAP_MEM, hi - lo);
		fuxi_say("fuxi-adreno: step 7: PAS mem_setup pa=%#llx len=%#llx a0=%#llx a1=%#llx\n",
		    PHYS_ZAP_MEM, hi - lo, (uint64_t)sr.a0, sr.a1);
		if (sr.a0 != 0 || sr.a1 != 0) {
			dump_tz_log_tail();
			return false;
		}
	}

	/* 3. Copy b01 into reserved gpu_micro_code_mem (WC non-cacheable, matching hakios.adreno.c) */
	if (gpu_va_zap_mem == 0) {
		gpu_va_zap_mem = ml_io_map_wcomb((vm_offset_t)PHYS_ZAP_MEM, (vm_size_t)SIZE_ZAP_MEM);
	}
	vm_offset_t zap_va = gpu_va_zap_mem;
	if (zap_va == 0) {
		fuxi_say("fuxi-adreno: step 7: map zap region failed\n");
		return false;
	}
	volatile uint8_t *dst = (volatile uint8_t *)zap_va;
	for (uint32_t i = 0; i < seg_filesz; i++) {
		dst[i] = b01[i];
	}
	for (uint32_t i = seg_filesz; i < seg_memsz; i++) {
		dst[i] = 0;
	}
	settle();

	/* 4. PAS auth_and_reset */
	sr = scm_call(SCM_PIL(0x05), 1ULL, GPU_PAS_ID, 0, 0);
	fuxi_say("fuxi-adreno: step 7: PAS auth_and_reset a0=%#llx a1=%#llx\n", (uint64_t)sr.a0, sr.a1);
	if (sr.a0 != 0 || sr.a1 != 0) {
		dump_tz_log_tail();
		return false;
	}
	zap_loaded = true;

	/* 5. CP_SET_SECURE_MODE 0 + fence */
	uint32_t sec[2] = { pm4_type7(PM4_SET_SECURE_MODE, 1u), 0u };
	uint32_t f = ring_submit_simple(sec, 2u);
	if (!ring_wait_fence(f, 500u) || smmu_check_fault(&core_space)) {
		fuxi_say("fuxi-adreno: step 7: CP_SET_SECURE_MODE 0 fence failed (%u/%u)\n", ring_fence_read(), f);
		hakios_gpu_report("CP_SET_SECURE_MODE timeout");
		return false;
	}
	/* 6. Post-Zap non-secure fenced CP_MEM_WRITE readback verification */
	volatile uint32_t *scratch = (volatile uint32_t *)core_scratch.wcva;
	scratch[0] = 0;
	settle();
	uint32_t mw_ns[4] = {
		pm4_type7(PM4_MEM_WRITE, 3u),
		(uint32_t)GPU_SCRATCH_IOVA,
		(uint32_t)(GPU_SCRATCH_IOVA >> 32),
		0x05e9a741u,
	};
	uint32_t f_ns = ring_submit_simple(mw_ns, 4u);
	if (!ring_wait_fence(f_ns, 500u) || smmu_check_fault(&core_space)) {
		fuxi_say("fuxi-adreno: step 7: post-zap CP_MEM_WRITE failed (%u/%u)\n", ring_fence_read(), f_ns);
		hakios_gpu_report("post-zap CP_MEM_WRITE timeout");
		return false;
	}
	__asm__ volatile ("dmb oshld" ::: "memory");
	uint32_t ns_word = scratch[0];
	fuxi_say("fuxi-adreno: step 7: ZAP AUTHENTICATED & CP NON-SECURE (fence=%u/%u readback=%#x %s)\n",
	    f, f_ns, ns_word, ns_word == 0x05e9a741u ? "PASS" : "MISMATCH");
	return ns_word == 0x05e9a741u;
}

/*
 * Adreno 740 开机双向 16KiB (4096 words x 2) 脏缓存哨兵硬件 IO-Coherent 自证明（严守 0 花屏底线）：
 * - 分配 2 块 16KiB CPU Cached WBWA 内存（绝不走 WCOMB），SMMU 映射 PTE_CORE_COH_RW (AttrIndx=1 WBWA | SH_INNER)；
 * - Pass 1 (CPU 脏缓存 -> GPU 读)：先刷旧值 0x11111111/0x33333333 入 DDR，CPU 写非平凡哨兵且故意不做 dc civac -> GPU CP_MEMCPY -> CPU 不做 dc ivac 直读校验 4096/4096；
 * - Pass 2 (GPU 写 -> CPU 热缓存直读)：CPU 覆写 dst=0x55aa55aa 热入 L1D 且不做 dc civac -> GPU CP_MEMCPY 改写 dst -> CPU 不做 dc ivac 直读校验 4096/4096；
 * - 仅双方向 100% 全中且 SMMU 0 fault 才置 gpu_io_coherent=true；任意 1 字节不中即安全回退 NC+dc civac，且测试完彻底 unmap+释放零残留。
 */
static void
step_io_coherent_selftest(void)
{
	gpu_io_coherent = false;

	uint32_t coh_enable = 1u;
	PE_parse_boot_argn("fuxi_gpu_coh", &coh_enable, sizeof(coh_enable));
	if (coh_enable == 0u) {
		fuxi_say("AdrenoZero-GPU: dma-coherent SELFTEST skipped by fuxi_gpu_coh=0 (coh=0, fallback NC+dc civac)\n");
		return;
	}

	vm_offset_t src_va = 0, dst_va = 0;
	if (kmem_alloc(kernel_map, &src_va, GPU_COH_TEST_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &dst_va, GPU_COH_TEST_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		if (src_va != 0) kmem_free(kernel_map, src_va, GPU_COH_TEST_SIZE);
		if (dst_va != 0) kmem_free(kernel_map, dst_va, GPU_COH_TEST_SIZE);
		fuxi_say("AdrenoZero-GPU: dma-coherent SELFTEST alloc failed (coh=0, fallback NC+dc civac)\n");
		return;
	}

	bool map_ok = true;
	for (uint32_t off = 0; off < GPU_COH_TEST_SIZE; off += 4096u) {
		if (!space_map_page(&core_space, GPU_COH_SRC_IOVA + off, kvtophys(src_va + off), PTE_CORE_COH_RW) ||
		    !space_map_page(&core_space, GPU_COH_DST_IOVA + off, kvtophys(dst_va + off), PTE_CORE_COH_RW)) {
			map_ok = false;
			break;
		}
	}
	space_commit(&core_space);
	smmu_tlb_sync(smmu_cb_off(CORE_BANK), CORE_ASID, false);

	const uint32_t nwords = GPU_COH_TEST_SIZE / 4u;
	uint32_t cpu2gpu_ok = 0u, gpu2cpu_ok = 0u;
	bool fault = false;

	if (map_ok) {
		volatile uint32_t *src = (volatile uint32_t *)src_va;
		volatile uint32_t *dst = (volatile uint32_t *)dst_va;

		/* 预置旧值并刷入物理 DDR，确保若无硬件 snoop 则 GPU 必然读到旧值 0x11111111 */
		for (uint32_t i = 0; i < nwords; i++) {
			src[i] = 0x11111111u;
			dst[i] = 0x33333333u;
		}
		to_memory(src_va, GPU_COH_TEST_SIZE);
		to_memory(dst_va, GPU_COH_TEST_SIZE);

		/* Pass 1: CPU 写入非平凡哨兵到 src（严禁 dc civac！数据仅停留在 CPU L1/L2 脏缓存中） */
		for (uint32_t i = 0; i < nwords; i++) {
			src[i] = 0xa740c000u ^ (i * 0x01010101u);
		}
		__asm__ volatile ("dsb ishst" ::: "memory");

		uint32_t cp1[10] = {
			pm4_type7(PM4_MEMCPY, 5u),
			nwords,
			(uint32_t)GPU_COH_SRC_IOVA,
			(uint32_t)(GPU_COH_SRC_IOVA >> 32),
			(uint32_t)GPU_COH_DST_IOVA,
			(uint32_t)(GPU_COH_DST_IOVA >> 32),
			pm4_type7(PM4_WAIT_MEM_WRITES, 0u),
			pm4_type7(PM4_EVENT_WRITE7, 1u),
			0x32u, /* CACHE_FLUSH7 */
			pm4_type7(PM4_WAIT_FOR_IDLE, 0u),
		};
		uint32_t f1 = ring_submit_simple(cp1, 10u);
		bool w1 = ring_wait_fence(f1, 500u);
		if (!w1 || smmu_check_fault(&core_space)) {
			fault = true;
		} else {
			__asm__ volatile ("dmb ishld" ::: "memory");
			for (uint32_t i = 0; i < nwords; i++) {
				if (dst[i] == (0xa740c000u ^ (i * 0x01010101u))) {
					cpu2gpu_ok++;
				}
			}
		}

		/* Pass 2: 独立反向热缓存压测（CPU 覆写 dst=0x55aa55aa 热入 L1D 且不刷缓存 -> GPU 搬新值覆盖 dst -> CPU 不做 dc ivac 直读） */
		if (!fault && cpu2gpu_ok == nwords) {
			uint32_t sink = 0;
			for (uint32_t i = 0; i < nwords; i++) {
				dst[i] = 0x55aa55aau;
				sink ^= dst[i];
				src[i] = 0xc04e7400u ^ (i * 0x9e3779b1u);
			}
			(void)sink;
			__asm__ volatile ("dsb ishst" ::: "memory");

			uint32_t f2 = ring_submit_simple(cp1, 10u);
			bool w2 = ring_wait_fence(f2, 500u);
			if (!w2 || smmu_check_fault(&core_space)) {
				fault = true;
			} else {
				__asm__ volatile ("dmb ishld" ::: "memory");
				for (uint32_t i = 0; i < nwords; i++) {
					if (dst[i] == (0xc04e7400u ^ (i * 0x9e3779b1u))) {
						gpu2cpu_ok++;
					}
				}
			}
		}
	}

	/* 彻底撤销测试页表映射并释放 32KiB 零残留 */
	for (uint32_t off = 0; off < GPU_COH_TEST_SIZE; off += 4096u) {
		(void)space_map_page(&core_space, GPU_COH_SRC_IOVA + off, 0, 0);
		(void)space_map_page(&core_space, GPU_COH_DST_IOVA + off, 0, 0);
	}
	space_commit(&core_space);
	smmu_tlb_sync(smmu_cb_off(CORE_BANK), CORE_ASID, false);
	kmem_free(kernel_map, src_va, GPU_COH_TEST_SIZE);
	kmem_free(kernel_map, dst_va, GPU_COH_TEST_SIZE);

	if (map_ok && !fault && cpu2gpu_ok == nwords && gpu2cpu_ok == nwords) {
		gpu_io_coherent = true;
		fuxi_say("AdrenoZero-GPU: dma-coherent SELFTEST PASS! (cpu2gpu=%u/%u gpu2cpu=%u/%u words, coh=1)\n",
		    cpu2gpu_ok, nwords, gpu2cpu_ok, nwords);
	} else {
		gpu_io_coherent = false;
		fuxi_say("AdrenoZero-GPU: dma-coherent SELFTEST FAIL (map=%u fault=%u cpu2gpu=%u/%u gpu2cpu=%u/%u, coh=0, fallback NC+dc civac)\n",
		    map_ok ? 1u : 0u, fault ? 1u : 0u, cpu2gpu_ok, nwords, gpu2cpu_ok, nwords);
	}
}

static void
cbcr_disable(vm_offset_t base, uint32_t off)
{
	uint32_t v = rd32(base + off);
	if ((v & CBCR_ENABLE) != 0u) {
		wr32(base + off, v & ~CBCR_ENABLE);
		settle();
	}
}

static bool __attribute__((noinline))
gpu_cx_sleep_enter(void)
{
	if (gpu_k57_cx_sleep_en == 0u || os_atomic_load(&gpu_cx_sleep_armed, acquire) == 0u ||
	    !gpu_cx_sleep_ready || cx_stopped || !gpu_kept || va_gpucc == 0 || va_gmu == 0 ||
	    !ml_get_interrupts_enabled()) {
		return false;
	}
	lck_mtx_lock(&gpu_cx_lock);
	if (os_atomic_load(&gpu_cx_sleeping, acquire) != 0u || cx_stopped || !gpu_kept ||
	    os_atomic_load(&gpu_cx_sleep_armed, acquire) == 0u) {
		lck_mtx_unlock(&gpu_cx_lock);
		return false;
	}
	/* Dekker barrier: publish gpu_cx_sleeping=1 BEFORE checking inflight submit/TLB counters */
	os_atomic_store(&gpu_cx_sleeping, 1u, seq_cst);
	__asm__ volatile ("dmb ish" ::: "memory");
	for (uint32_t i = 0u; i < 50u && os_atomic_load(&gpu_tlb_inflight, acquire) != 0u; i++) {
		sleep_us(100);
	}
	if (os_atomic_load(&gpu_tlb_inflight, acquire) != 0u ||
	    os_atomic_load(&gpu_submit_inflight, acquire) != 0u ||
	    ring_fence_read() != gpu_fence ||
	    hakios_fb_panel_is_dark == NULL || hakios_fb_panel_is_dark() == 0) {
		os_atomic_store(&gpu_cx_sleeping, 0u, seq_cst);
		lck_mtx_unlock(&gpu_cx_lock);
		return false;
	}
	/* Run HFI slumber / PAS 13 shutdown / CX collapse cleanly at NOM(256) without flapping MM0/MM1/IP0 */
	if (hakios_rpmh_k57_lift_cx_nom != NULL) {
		hakios_rpmh_k57_lift_cx_nom();
	}
	lck_mtx_lock(&gmu_oob_lock);
	gmu_oob_gpu_clear();
	lck_mtx_unlock(&gmu_oob_lock);
	bool was_ifpc = gpu_ifpc_active;
	gpu_ifpc_active = false;
	core_running = false;
	if (gmu_hfi_up) {
		if (was_ifpc) {
			for (uint32_t i = 0u; i < 100u; i++) {
				if ((rd32(va_gpucc + CC_GX_GDSCR) & GDSC_PWR_ON) == 0u) {
					break;
				}
				sleep_us(100);
			}
		}
		uint32_t slumber[2] = { 1u, 1u };
		wr32(va_gmu + GMU_OFF(REG_GMU_PWR_CNTR_EN), 0u);
		(void)hfi_exchange("cx_sleep_slumber", 33u, slumber, 2u, 200u);
		for (uint32_t i = 0u; i < 1000u; i++) {
			if ((rd32(va_gmu + GMU_OFF(REG_GMU_AO_CX_BUSY)) & (1u << 23)) == 0u) {
				break;
			}
			sleep_us(100);
		}
		wr32(va_gmu + GMU_OFF(REG_GMU_AHB_FENCE_CLR), 0x7u);
		wr32(va_gmu + GMU_OFF(REG_GMU_AO_FENCE_CTRL), 0u);
		settle();
		gmu_hfi_up = false;
	}
	if (gmu_running) {
		wr32(va_gmu + GMU_OFF(REG_GMU_CM3_SYSRESET), 1u);
		settle();
		gmu_running = false;
	}
	if (va_gpu != 0 && (rd32(va_gpucc + CC_GX_GDSCR) & GDSC_PWR_ON) != 0u) {
		gpu_wr(A740_CP_SQE_CNTL, 3u);
		gbif_bus_halt(false);
	}
	if (va_cx_misc != 0 && cx_powered) {
		wr32(va_cx_misc + CX_MISC_TCM_RET_CNTL, 0u);
		settle();
	}
	if (cx_powered) {
		uint32_t gx = rd32(va_gpucc + CC_GX_GDSCR);
		if (gx & GDSC_PWR_ON) {
			wr32(va_gpucc + CC_GX_GDSCR, gx | GDSC_SW_COLLAPSE);
			settle();
			for (uint32_t i = 0u; i < 1000u; i++) {
				if ((rd32(va_gpucc + CC_GX_GDSCR) & GDSC_PWR_ON) == 0u) {
					break;
				}
				sleep_us(100);
			}
		}
	}
	if (zap_loaded) {
		(void)scm_call(SCM_PIL(0x06), 1ULL, GPU_PAS_ID, 0, 0);
		zap_loaded = false;
	}
	if (rsc_awake && va_rscc != 0) {
		wr32(va_gmu + GMU_OFF(REG_GMU_RSCC_CTRL_REQ), 1u);
		settle();
		for (uint32_t i = 0u; i < 1000u; i++) {
			if (rd32(va_rscc + RSCC_STATUS0_DRV0) & RSCC_ASLEEP_BIT) {
				break;
			}
			sleep_us(100);
		}
		wr32(va_gmu + GMU_OFF(REG_GMU_RSCC_CTRL_REQ), 0u);
		settle();
		rsc_awake = false;
	}
	if (core_smmu_on && va_smmu != 0) {
		(void)smmu_check_fault(&core_space);
		smmu_fault_stream(0);
		smmu_fault_stream(1);
		smmu_disable_space(&core_space);
		core_smmu_on = false;
	}
	if (gmu_smmu_on && va_smmu != 0) {
		(void)smmu_check_fault(&gmu_space);
		smmu_fault_stream(GMU_SMR_SLOT);
		smmu_disable_space(&gmu_space);
		gmu_smmu_on = false;
	}
	uint32_t cx_gdscr_post = 0u, cx_hw_post = 0u;
	if (cx_powered) {
		uint32_t cx = rd32(va_gpucc + CC_CX_GDSCR);
		wr32(va_gpucc + CC_CX_GDSCR, cx | GDSC_SW_COLLAPSE);
		settle();
		for (uint32_t i = 0u; i < 1000u; i++) {
			if ((rd32(va_gpucc + CC_CX_GDS_HW_CTRL) & GDSC_PWR_ON) == 0u) {
				break;
			}
			sleep_us(100);
		}
		cx_gdscr_post = rd32(va_gpucc + CC_CX_GDSCR);
		cx_hw_post = rd32(va_gpucc + CC_CX_GDS_HW_CTRL);
		cx_powered = false;
	}
	/* Gate GPU-private functional clocks & stop GPUCC PLL1 (keep GCC_GPU_CFG_AHB & CC_CXO_AON_CLK on) */
	cbcr_disable(va_gpucc, CC_HUB_CX_INT_CLK);
	cbcr_disable(va_gpucc, CC_CX_GMU_CLK);
	cbcr_disable(va_gpucc, CC_CXO_CLK);
	cbcr_disable(va_gpucc, CC_DEMET_CLK);
	cbcr_disable(va_gpucc, CC_SMMU_VOTE_CLK);
	cbcr_disable(va_gpucc, CC_AHB_CLK);
	cbcr_disable(va_gcc_gpu, GCC_DDRSS_GPU_AXI);
	cbcr_disable(va_gcc_gpu, GCC_GPU_MEMNOC_GFX);
	wr32(va_gpucc + CC_PLL1 + PLL_MODE, rd32(va_gpucc + CC_PLL1 + PLL_MODE) & ~PLL_OUTCTRL);
	wr32(va_gpucc + CC_PLL1 + PLL_OPMODE, 0u);
	settle();
	os_atomic_store(&gpu_k57_bw0_active, 0u, release);
	os_atomic_inc(&gpu_cx_sleeps, relaxed);
	fuxi_say("fuxi-adreno: r954-k57 cx-sleep entered (gdscr=%#x hwctrl=%#x sleeps=%u)\n",
	    cx_gdscr_post, cx_hw_post, os_atomic_load(&gpu_cx_sleeps, relaxed));
	lck_mtx_unlock(&gpu_cx_lock);
	return true;
}

static bool __attribute__((noinline))
gpu_cx_ensure_awake(const char *why)
{
	if (os_atomic_load(&gpu_cx_sleeping, acquire) == 0u) {
		return true;
	}
	if (os_atomic_load(&gpu_cx_wake_dead, acquire) != 0u) {
		return false;
	}
	lck_mtx_lock(&gpu_cx_lock);
	if (os_atomic_load(&gpu_cx_sleeping, acquire) == 0u) {
		lck_mtx_unlock(&gpu_cx_lock);
		return true;
	}
	if (cx_stopped || !gpu_kept || os_atomic_load(&gpu_cx_wake_dead, acquire) != 0u) {
		lck_mtx_unlock(&gpu_cx_lock);
		return false;
	}
	uint64_t t0 = mach_absolute_time();
	if (hakios_rpmh_standby_ensure_awake != NULL) {
		hakios_rpmh_standby_ensure_awake();
	}
	/* v8 opt-in hardening: restore GCC GPU AXI/MEMNOC branches before CX GDSC uncollapse */
	cbcr_enable(va_gcc_gpu, GCC_GPU_MEMNOC_GFX);
	cbcr_enable(va_gcc_gpu, GCC_DDRSS_GPU_AXI);
	settle();
	const char *fail_step = NULL;
	uint32_t saved_max_opp = gpu_max_opp;
	if (!step_power_and_smmu_gr0()) {
		fail_step = "power_smmu";
		goto fail;
	}
	if (!step_gmu_clocks_and_coldstart(gpu_saved_gmu_fw, gpu_saved_gmu_fw_size, &gpu_saved_tables)) {
		fail_step = "gmu_coldstart";
		goto fail;
	}
	bool gx_ok = step_gx_power_on(1u);
	gpu_max_opp = saved_max_opp;
	gpu_cur_bw = 1u;
	os_atomic_store(&gpu_k57_bw0_active, 0u, release);
	if (!gx_ok) {
		fail_step = "gx_on";
		goto fail;
	}
	/* Re-enable existing core_space page tables (0 lost Metal buffers) + full TLBIALL */
	if (!smmu_enable_space(&core_space, true) ||
	    !smmu_attach_stream(0, 0, CORE_BANK) ||
	    !smmu_attach_stream(1, 1, CORE_BANK)) {
		fail_step = "core_smmu";
		goto fail;
	}
	core_smmu_on = true;
	a740_hw_init();
	volatile uint32_t *memptrs = (volatile uint32_t *)core_memptrs.wcva;
	memptrs[0] = 0u;
	memptrs[2] = 0u;
	memptrs[1] = gpu_fence;
	memptrs[3] = gpu_fence;
	settle();
	uint32_t rb_cntl = 12u | (2u << 8);
	gpu_wr64(A740_CP_RB_BASE, GPU_RING_IOVA);
	gpu_wr(A740_CP_RB_CNTL, rb_cntl);
	gpu_wr64(A740_CP_RB_RPTR_ADDR, GPU_MEMPTRS_IOVA);
	gpu_wr(A740_CP_RB_WPTR, 0u);
	gpu_wr(A740_CP_SCRATCH_REG2, gpu_fence);
	gpu_wr64(A740_CP_BV_RB_RPTR_ADDR, GPU_MEMPTRS_IOVA + 8ULL);
	settle();
	ring_wptr = gpu_rd(A740_CP_RB_RPTR);
	core_running = true;
	gpu_wr(A740_CP_SQE_CNTL, 1u);
	settle();
	uint32_t me_init[10] = {
		pm4_type7(PM4_THREAD_CONTROL, 1u),
		1u << 27,
		pm4_type7(PM4_ME_INIT, 7u),
		(1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8),
		0x00000003u,
		0x20000000u,
		0x00000002u,
		(uint32_t)GPU_PWRUP_IOVA,
		(uint32_t)(GPU_PWRUP_IOVA >> 32),
		1u << 31,
	};
	uint32_t f_me = ring_submit_simple(me_init, 10u);
	if (!ring_wait_fence(f_me, 500u) || smmu_check_fault(&core_space)) {
		fail_step = "me_init";
		goto fail;
	}
	if (!step_zap_and_secure_exit()) {
		fail_step = "zap";
		goto fail;
	}
	/* Re-arm GMU IFPC cleanly and require context reset on next Metal submission */
	gpu_wr(A740_RBBM_INT_CLEAR_CMD, 0xffffffffu);
	settle();
	if (gpu_ifpc_want && gpu_ifpc_hfi_ok) {
		uint64_t fence_va = GPU_MEMPTRS_IOVA + 4ULL;
		if (++gpu_fence == 0u) {
			gpu_fence = 1u;
		}
		uint32_t f_arm = gpu_fence;
		ring_pkt4(A740_CP_SCRATCH_REG2, f_arm);
		ring_pkt7(PM4_EVENT_WRITE7, 4u);
		ring_put(0x31u | (1u << 27));
		ring_put((uint32_t)fence_va);
		ring_put((uint32_t)(fence_va >> 32));
		ring_put(f_arm);
		ring_pkt7(PM4_THREAD_CONTROL, 1u);
		ring_put(3u);
		ring_pkt7(PM4_SET_MARKER, 1u);
		ring_put(0x100u);
		ring_write_wptr(ring_wptr);
		if (ring_wait_fence(f_arm, 500u)) {
			lck_mtx_lock(&gmu_oob_lock);
			gmu_oob_gpu_clear();
			lck_mtx_unlock(&gmu_oob_lock);
			gpu_ifpc_active = true;
		}
	}
	gpu_timed = gpu_fence;
	ring_reset_pending = true;
	if (smmu_check_fault(&core_space) || smmu_check_fault(&gmu_space)) {
		fail_step = "smmu_fault";
		goto fail;
	}
	os_atomic_store(&gpu_cx_sleeping, 0u, seq_cst);
	os_atomic_inc(&gpu_cx_wakes, relaxed);
	uint64_t dt_ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dt_ns);
	fuxi_say("fuxi-adreno: r954-k57 cx-wake done (by=%s ms=%u fence=%u ifpc=%u wakes=%u errs=%u)\n",
	    why ? why : "?", (unsigned)(dt_ns / NSEC_PER_MSEC), gpu_fence,
	    gpu_ifpc_active ? 1u : 0u, os_atomic_load(&gpu_cx_wakes, relaxed),
	    os_atomic_load(&gpu_cx_errs, relaxed));
	lck_mtx_unlock(&gpu_cx_lock);
	return true;
fail:
	os_atomic_inc(&gpu_cx_errs, relaxed);
	os_atomic_store(&gpu_cx_sleep_armed, 0u, release);
	os_atomic_store(&gpu_cx_wake_dead, 1u, release);
	fuxi_say("fuxi-adreno: r954-k57 cx-wake FAILED step=%s (by=%s, permanent disarm)\n",
	    fail_step ? fail_step : "?", why ? why : "?");
	lck_mtx_unlock(&gpu_cx_lock);
	return false;
}

/* 动态 GPU DVFS + GMU DDR 带宽实时缩放：打破 fuxi_gpu_speed=8 锁死 680MHz+16.5GB/s 满压耗电瓶颈 */
static bool
gpu_set_opp(uint32_t opp_idx)
{
	if (opp_idx < 1u) {
		opp_idx = 1u;
	}
	if (opp_idx > gpu_max_opp) {
		opp_idx = gpu_max_opp;
	}
	if (opp_idx >= FUXI_GPU_OPP_COUNT) {
		opp_idx = (uint32_t)FUXI_GPU_OPP_COUNT - 1u;
	}
	uint32_t bw_idx = 1u;
	for (uint32_t i = 1; i < FUXI_BW_COUNT; i++) {
		if (fuxi_bw_table[i] == fuxi_gpu_opps[opp_idx].kbps) {
			bw_idx = i;
			break;
		}
	}
	if (opp_idx == gpu_cur_opp && bw_idx == gpu_cur_bw) {
		return true;
	}
	uint32_t vote[3] = { 1u, opp_idx, bw_idx };
	if (!hfi_exchange("gx_dvfs_vote", 30u, vote, 3u, 80u)) {
		return false;
	}
	gpu_cur_opp = opp_idx;
	gpu_cur_bw = bw_idx;
	os_atomic_store(&gpu_k57_bw0_active, 0u, release);
	core_khz = fuxi_gpu_opps[opp_idx].khz;
	gpu_freq_mhz_sysctl = (int)(core_khz / 1000u);
	gpu_dvfs_scales_sysctl++;
	return true;
}

/* 导出当前 GPU 忙时百分比供 cpufreq 识别 3D 高载连续渲染窗口 */
uint32_t hakios_gpu_busy_pct(void);
uint32_t
hakios_gpu_busy_pct(void)
{
	return os_atomic_load(&gpu_dvfs_busy_pct, relaxed);
}

/*
 * r818-120hz-lock: 长局 120Hz GPU 独立温区稳锁（严守 thermal_stop=105°C 硬熔断与零待机增耗）：
 * - 实测 r817 第 5 分钟 gpuss-4 刚摸 78.1°C（其余 7 颗仅 73~75°C）+ cpu-1-9 90.7°C 即误砍 OPP 7 (10.69GB/s)，
 *   帧率瞬间从 120.4 FPS 跌至 100~109 FPS；
 * - gpuss < 83°C && SoC < 94°C: 稳守 OPP 8 (680 MHz / 16.50 GB/s)
 * - gpuss 83~87°C || SoC 94~96°C: 封顶 OPP 7 (615 MHz / 10.69 GB/s)
 * - gpuss 87~91°C || SoC 96~98°C: 封顶 OPP 6 (550 MHz / 10.69 GB/s)
 * - gpuss >= 91°C || SoC >= 98°C: 封顶 OPP 5 (475 MHz / 6.07 GB/s，安全硬墙)
 */
static uint32_t
gpu_thermal_cap_opp(void)
{
	int gpu_mc = hakios_thermal_gpu_mc();
	int soc_mc = hakios_thermal_max_mc();
	if (gpu_mc <= -200000) {
		gpu_mc = soc_mc;
	}
	uint32_t cap = gpu_max_opp;
	if (cap >= FUXI_GPU_OPP_COUNT) {
		cap = (uint32_t)FUXI_GPU_OPP_COUNT - 1u;
	}
	if (gpu_mc >= 91000 || soc_mc >= 98000) {
		return (cap > 5u) ? 5u : cap;
	}
	if (gpu_mc >= 87000 || soc_mc >= 96000) {
		return (cap > 6u) ? 6u : cap;
	}
	if (gpu_mc >= 83000 || soc_mc >= 94000) {
		return (cap > 7u) ? 7u : cap;
	}
	return cap;
}

void hakios_gpu_touch_boost(void);
void
hakios_gpu_touch_boost(void)
{
	if (!hakios_k63_allow_boost_in_state(gpu_k63_en != 0u,
	    (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0))) {
		os_atomic_inc(&gpu_k63_dark_boost_skip, relaxed);
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t add = 0;
	/*
	 * r791-phase1 持续触控/滑屏带宽维持：450ms 窗口对齐 CPU Touch Boost，
	 * 全程释放并维持 OPP 7 (615MHz, 10.69 GB/s)；高温态仍严格由 gpu_thermal_cap_opp() 封顶。
	 */
	uint64_t touch_ms = (gpu_k61_en != 0u) ? (uint64_t)HAKIOS_K61_GPU_TOUCH_MS :
	    ((gpu_k56_en != 0u) ? (uint64_t)HAKIOS_K56_GPU_TOUCH_MS : 450ULL);
	nanoseconds_to_absolutetime(touch_ms * NSEC_PER_MSEC, &add);
	uint64_t until = now + add;
	uint64_t touch_prev = os_atomic_load(&gpu_touch_boost_until, relaxed);
	if (until > touch_prev) {
		os_atomic_store(&gpu_touch_boost_until, until, relaxed);
	}
	uint32_t cap = gpu_thermal_cap_opp();
	uint32_t wake_opp;
	if (gpu_k56_en != 0u) {
		wake_opp = (cap < 5u) ? cap : 5u;
	} else {
		wake_opp = (cap < 7u) ? cap : 7u;
		if (cap >= 7u) {
			uint64_t anim_prev = os_atomic_load(&gpu_anim_boost_until, relaxed);
			if (until > anim_prev) {
				os_atomic_store(&gpu_anim_boost_until, until, relaxed);
			}
		}
	}
	if (os_atomic_load(&gpu_cur_opp, relaxed) < wake_opp &&
	    os_atomic_load(&gpu_dvfs_running, acquire) &&
	    ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&gpu_dvfs_wake);
	}
}

void hakios_gpu_fling_keep(void);
void
hakios_gpu_fling_keep(void)
{
	uint64_t now = mach_absolute_time();
	uint64_t add = 0;
	/* 单图层 120Hz 手甩 Fling 惯性期无缝续期 100ms：清凉态维持 OPP 7 (10.69 GB/s)，停滑 100ms 瞬灭进 IFPC 0mW */
	nanoseconds_to_absolutetime(100ULL * NSEC_PER_MSEC, &add);
	uint64_t until = now + add;
	uint64_t prev = os_atomic_load(&gpu_touch_boost_until, relaxed);
	if (until > prev) {
		os_atomic_store(&gpu_touch_boost_until, until, relaxed);
	}
	uint32_t cap = gpu_thermal_cap_opp();
	uint32_t max_fl = (gpu_k56_en != 0u) ? 5u : 7u;
	uint32_t wake_opp = (cap < max_fl) ? cap : max_fl;
	if (os_atomic_load(&gpu_cur_opp, relaxed) < wake_opp &&
	    os_atomic_load(&gpu_dvfs_running, acquire) &&
	    ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&gpu_dvfs_wake);
	}
}

void hakios_gpu_anim_boost(void);
void
hakios_gpu_anim_boost(void)
{
	if (!hakios_k63_allow_boost_in_state(gpu_k63_en != 0u,
	    (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0))) {
		os_atomic_inc(&gpu_k63_dark_boost_skip, relaxed);
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t add = 0;
	/* 随触控门控真实多图层过渡 anim_boost 续期 180ms：以 GPU 实温为主控温 (gpuss <70/74°C)，解除 CPU 单点限频连坐 */
	uint64_t anim_ms = (gpu_k61_en != 0u) ? (uint64_t)HAKIOS_K61_GPU_ANIM_MS :
	    ((gpu_k56_en != 0u) ? (uint64_t)HAKIOS_K56_GPU_ANIM_MS : 180ULL);
	nanoseconds_to_absolutetime(anim_ms * NSEC_PER_MSEC, &add);
	uint64_t until = now + add;
	uint64_t prev = os_atomic_load(&gpu_anim_boost_until, relaxed);
	if (until > prev) {
		os_atomic_store(&gpu_anim_boost_until, until, relaxed);
	}
	uint32_t raw_cap = gpu_thermal_cap_opp();
	uint32_t wake_opp = (gpu_k56_en != 0u && raw_cap > 6u) ? 6u : raw_cap;
	if (os_atomic_load(&gpu_cur_opp, relaxed) < wake_opp &&
	    os_atomic_load(&gpu_dvfs_running, acquire) &&
	    ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&gpu_dvfs_wake);
	}
}

/* r864 K2: 冷启首帧专用 GPU 500ms 满血 boost（<72°C 直顶 OPP 8 / 680MHz，杜绝 180ms 提前掉频） */
void hakios_gpu_launch_boost(uint32_t ms);
void
hakios_gpu_launch_boost(uint32_t ms)
{
	if (!os_atomic_load(&gpu_dvfs_running, acquire)) {
		return;
	}
	if (ms < 200u) ms = 200u;
	if (ms > 1000u) ms = 1000u;
	uint64_t now = mach_absolute_time();
	uint64_t add = 0;
	nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &add);
	uint64_t until = now + add;
	uint64_t prev = os_atomic_load(&gpu_heavy_boost_until, relaxed);
	if (until > prev) {
		os_atomic_store(&gpu_heavy_boost_until, until, relaxed);
	}
	uint32_t wake_opp = gpu_thermal_cap_opp();
	if (os_atomic_load(&gpu_cur_opp, relaxed) < wake_opp &&
	    ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&gpu_dvfs_wake);
	}
}

uint32_t hakios_gpu_cur_opp_get(void);
uint32_t
hakios_gpu_cur_opp_get(void)
{
	return os_atomic_load(&gpu_cur_opp, relaxed);
}

/*
 * r813-gpu-clpc: 真苹果 GPU 帧期限联合 CLPC 回调（由 hakios_cpufreq_frame_deadline 联动调用）
 * - gpu_wait_us >= 4200us（超过半个 8.33ms 120Hz 帧预算）：0ms 续期 heavy_boost (180ms, OPP 8 680MHz/16.5GBs，受热上限封顶)
 * - 常规迟到 / gpu_wait_us >= 3000us：0ms 续期 anim_boost (160ms, OPP 7 615MHz/10.69GBs)
 */
void hakios_gpu_deadline_boost(uint32_t gpu_wait_us);
void
hakios_gpu_deadline_boost(uint32_t gpu_wait_us)
{
	if (!os_atomic_load(&gpu_dvfs_running, acquire)) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint32_t cap = gpu_thermal_cap_opp();
	uint32_t wake_opp;
	if (gpu_k61_en != 0u) {
		bool k61_is_heavy = false;
		uint32_t k61_dur_ms = 0u;
		if (!hakios_k61_gpu_deadline_plan(gpu_wait_us, cap, &k61_is_heavy, &wake_opp, &k61_dur_ms)) {
			return;
		}
		uint64_t add = 0;
		nanoseconds_to_absolutetime((uint64_t)k61_dur_ms * NSEC_PER_MSEC, &add);
		uint64_t until = now + add;
		if (k61_is_heavy) {
			if (until > os_atomic_load(&gpu_heavy_boost_until, relaxed)) {
				os_atomic_store(&gpu_heavy_boost_until, until, relaxed);
			}
		} else {
			if (until > os_atomic_load(&gpu_anim_boost_until, relaxed)) {
				os_atomic_store(&gpu_anim_boost_until, until, relaxed);
			}
		}
	} else if (gpu_k56_en != 0u) {
		if (gpu_wait_us < HAKIOS_K56_GPU_DL_ANIM_US) {
			return;
		}
		if (gpu_wait_us >= HAKIOS_K56_GPU_DL_HEAVY_US) {
			uint64_t add = 0;
			nanoseconds_to_absolutetime(110ULL * NSEC_PER_MSEC, &add);
			uint64_t until = now + add;
			if (until > os_atomic_load(&gpu_heavy_boost_until, relaxed)) {
				os_atomic_store(&gpu_heavy_boost_until, until, relaxed);
			}
			wake_opp = (cap < 7u) ? cap : 7u;
		} else {
			uint64_t add = 0;
			nanoseconds_to_absolutetime(90ULL * NSEC_PER_MSEC, &add);
			uint64_t until = now + add;
			if (until > os_atomic_load(&gpu_anim_boost_until, relaxed)) {
				os_atomic_store(&gpu_anim_boost_until, until, relaxed);
			}
			wake_opp = (cap < 6u) ? cap : 6u;
		}
	} else if (gpu_k54_en != 0u) {
		if (gpu_wait_us < HAKIOS_K54_GPU_DL_ANIM_US) {
			return;
		}
		if (gpu_wait_us >= HAKIOS_K54_GPU_DL_HEAVY_US) {
			uint64_t add = 0;
			nanoseconds_to_absolutetime(140ULL * NSEC_PER_MSEC, &add);
			uint64_t until = now + add;
			if (until > os_atomic_load(&gpu_heavy_boost_until, relaxed)) {
				os_atomic_store(&gpu_heavy_boost_until, until, relaxed);
			}
			wake_opp = cap;
		} else {
			uint64_t add = 0;
			nanoseconds_to_absolutetime(120ULL * NSEC_PER_MSEC, &add);
			uint64_t until = now + add;
			if (until > os_atomic_load(&gpu_anim_boost_until, relaxed)) {
				os_atomic_store(&gpu_anim_boost_until, until, relaxed);
			}
			wake_opp = (cap < 7u) ? cap : 7u;
		}
	} else if (gpu_wait_us >= 4200u) {
		uint64_t add = 0;
		nanoseconds_to_absolutetime(180ULL * NSEC_PER_MSEC, &add);
		uint64_t until = now + add;
		if (until > os_atomic_load(&gpu_heavy_boost_until, relaxed)) {
			os_atomic_store(&gpu_heavy_boost_until, until, relaxed);
		}
		wake_opp = cap;
	} else {
		uint64_t add = 0;
		nanoseconds_to_absolutetime(160ULL * NSEC_PER_MSEC, &add);
		uint64_t until = now + add;
		if (until > os_atomic_load(&gpu_anim_boost_until, relaxed)) {
			os_atomic_store(&gpu_anim_boost_until, until, relaxed);
		}
		wake_opp = (cap < 7u) ? cap : 7u;
	}
	if (os_atomic_load(&gpu_cur_opp, relaxed) < wake_opp &&
	    ml_get_interrupts_enabled()) {
		thread_wakeup((event_t)&gpu_dvfs_wake);
	}
}

static void
gpu_dvfs_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t prev_sub = os_atomic_load(&gpu_submit_seq, relaxed);
	uint64_t prev_ticks = os_atomic_load(&gpu_dvfs_work_ticks, relaxed);
	uint64_t prev_time = mach_absolute_time();
	uint32_t idle_ms = 0, low_ms = 0, light_ka_ms = 0, fail_streak = 0;
	uint32_t wait_ms = 20u;

	os_atomic_store(&gpu_dvfs_running, true, release);
	/* 开机前 4 秒保持 OPP 7 完成早期渲染初始化后即移交动态 DVFS，杜绝 14s 空转预烤机身 */
	for (int i = 0; i < 40 && !os_atomic_load(&gpu_dvfs_stop, acquire); i++) {
		sleep_ms(100);
	}
	if (os_atomic_load(&gpu_dvfs_stop, acquire) || !gpu_kept || !gmu_hfi_up) {
		os_atomic_store(&gpu_dvfs_running, false, release);
		return;
	}
	prev_sub = os_atomic_load(&gpu_submit_seq, relaxed);
	prev_ticks = os_atomic_load(&gpu_dvfs_work_ticks, relaxed);
	prev_time = mach_absolute_time();
	uint32_t eff_max = gpu_max_opp;
	if (eff_max >= FUXI_GPU_OPP_COUNT) {
		eff_max = (uint32_t)FUXI_GPU_OPP_COUNT - 1u;
	}
	uint32_t last_cap = eff_max;
	fuxi_say("fuxi-adreno: dynamic GMU DVFS active (r821-l2ka-appfps r818-gpu-opp8-83c r816-gpu-decouple r813-gpu-clpc 20/500ms r791-phase1 lit_opp=3, OPP 1=220MHz/2.1GBs .. %u=%uMHz/%uMBs, OPP6=10.69GBs, S1 83/87/91C+SoC94/96/98C full-boost)\n",
	    eff_max, fuxi_gpu_opps[eff_max].khz / 1000u, fuxi_gpu_opps[eff_max].kbps / 1000u);

	uint64_t k57_cx_dark_idle_ms = 0ULL;
	while (!os_atomic_load(&gpu_dvfs_stop, acquire) && gpu_kept &&
	    (gmu_hfi_up || os_atomic_load(&gpu_cx_sleeping, acquire) != 0u) && !cx_stopped) {
		/* r813-gpu-clpc: 活跃渲染期 20ms (2.4 帧) 快响应，待机/静默仍为 500ms 零空唤醒 */
		uint32_t burst_wake_opp = (last_cap < 6u) ? last_cap : 6u;
		uint32_t high_wake_opp = (last_cap < 7u) ? last_cap : 7u;
		uint32_t heavy_wake_opp = last_cap;
		uint64_t deadline;
		clock_interval_to_deadline(wait_ms, NSEC_PER_MSEC, &deadline);
		assert_wait_deadline((event_t)&gpu_dvfs_wake, THREAD_UNINT, deadline);
		if (os_atomic_load(&gpu_dvfs_stop, acquire) ||
		    (gpu_cur_opp <= 1u && os_atomic_load(&gpu_submit_seq, relaxed) != prev_sub) ||
		    (gpu_cur_opp < burst_wake_opp &&
		     mach_absolute_time() < os_atomic_load(&gpu_burst_boost_until, relaxed)) ||
		    (gpu_cur_opp < heavy_wake_opp &&
		     mach_absolute_time() < os_atomic_load(&gpu_heavy_boost_until, relaxed)) ||
		    (os_atomic_load(&gpu_cx_sleeping, acquire) != 0u &&
		     os_atomic_load(&gpu_cx_wake_dead, acquire) == 0u &&
		     (hakios_fb_panel_is_dark == NULL || hakios_fb_panel_is_dark() == 0)) ||
		    (gpu_cur_opp < high_wake_opp &&
		     (mach_absolute_time() < os_atomic_load(&gpu_touch_boost_until, relaxed) ||
		      mach_absolute_time() < os_atomic_load(&gpu_anim_boost_until, relaxed)))) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			(void)thread_block(THREAD_CONTINUE_NULL);
		}
		if (os_atomic_load(&gpu_dvfs_stop, acquire) || !gpu_kept ||
		    (!gmu_hfi_up && os_atomic_load(&gpu_cx_sleeping, acquire) == 0u) || cx_stopped) {
			break;
		}
		if (os_atomic_load(&gpu_cx_sleeping, acquire) != 0u) {
			bool k57_still_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
			if (!k57_still_dark && os_atomic_load(&gpu_cx_wake_dead, acquire) == 0u) {
				(void)gpu_cx_ensure_awake("panel_wake");
				k57_cx_dark_idle_ms = 0ULL;
				prev_time = mach_absolute_time();
				prev_sub = os_atomic_load(&gpu_submit_seq, relaxed);
				prev_ticks = os_atomic_load(&gpu_dvfs_work_ticks, relaxed);
			}
			continue;
		}
		uint32_t cur_sub = os_atomic_load(&gpu_submit_seq, relaxed);
		uint32_t dsub = cur_sub - prev_sub;
		prev_sub = cur_sub;

		uint64_t now = mach_absolute_time();
		uint64_t cur_ticks = os_atomic_load(&gpu_dvfs_work_ticks, relaxed);
		uint64_t dticks = cur_ticks - prev_ticks;
		prev_ticks = cur_ticks;
		uint64_t elapsed_ns = 0;
		if (now > prev_time) {
			absolutetime_to_nanoseconds(now - prev_time, &elapsed_ns);
		}
		prev_time = now;
		uint64_t elapsed_us = (elapsed_ns >= 1000ULL) ? (elapsed_ns / 1000ULL) : 1000ULL;
		uint32_t dt_ms = (uint32_t)(elapsed_us / 1000ULL);
		if (dt_ms == 0u) dt_ms = 1u;
		if (dt_ms > 500u) dt_ms = 500u;
		uint64_t busy_us = dticks * 10ULL / 192ULL;
		uint32_t busy_pct = (uint32_t)((busy_us * 100ULL) / elapsed_us);
		if (busy_pct > 100u) {
			busy_pct = 100u;
		}
		os_atomic_store(&gpu_dvfs_busy_pct, busy_pct, relaxed);

		uint64_t last = os_atomic_load(&gpu_last_submit_at, relaxed);
		uint64_t silent_ns = 0;
		if (now > last) {
			absolutetime_to_nanoseconds(now - last, &silent_ns);
		}
		bool anim_boosted = now < os_atomic_load(&gpu_anim_boost_until, relaxed);
		bool touch_boosted = now < os_atomic_load(&gpu_touch_boost_until, relaxed);
		bool burst_boosted = now < os_atomic_load(&gpu_burst_boost_until, relaxed);
		bool heavy_boosted = now < os_atomic_load(&gpu_heavy_boost_until, relaxed);

		/* GPU 独立温区封顶（gpuss 70/76/80°C 为主，SoC >=80/82/84°C 硬件安全兜底） */
		uint32_t cap = gpu_thermal_cap_opp();
		if (gpu_k56_en != 0u) {
			cap = hakios_k56_gpu_thermal_cap(cap, hakios_thermal_gpu_mc(),
			    hakios_thermal_max_mc(), heavy_boosted || busy_pct >= 50u);
		}
		last_cap = cap;

		/*
		 * r791-phase1 + S1 GPU 满血策略：
		 * - 亮屏常规交互期 (!panel_dark && silent_ns < 5s) 保底 OPP 3 (348 MHz)，彻底消除 220 MHz 起步滞后（GMU IFPC 仍 0mW 自动门控）；
		 * - 仅息屏 (panel_dark) 或静息 >= 5s 回落 OPP 1 (220 MHz)；
		 * - 3D 重渲染即刻直冲 OPP 8 (680 MHz / 16.50 GB/s)，触控 450ms 保底 OPP 7 (615 MHz)。
		 */
		bool panel_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
		uint32_t dsub_80ms = (dt_ms < 80u) ? ((dsub * 80u) / dt_ms) : dsub;
		uint32_t win_avg_work_us = (dsub != 0u)
		    ? (uint32_t)(busy_us / (uint64_t)dsub)
		    : ((silent_ns < 100ULL * NSEC_PER_MSEC) ? os_atomic_load(&gpu_k53_last_work_us, relaxed) : 0u);
		uint32_t want = gpu_cur_opp;
		const uint64_t k54_sil_ms = silent_ns / NSEC_PER_MSEC;
		if (gpu_k54_en != 0u && dsub == 0u && k54_sil_ms >= HAKIOS_K54_GPU_SIL_DECAY_MS) {
			os_atomic_store(&gpu_k54_ewma_work_us, 0u, relaxed);
			os_atomic_store(&gpu_k53_last_work_us, 0u, relaxed);
		}
		const uint32_t k54_eff_work_us = (dsub != 0u)
		    ? ((win_avg_work_us > 0u) ? win_avg_work_us : os_atomic_load(&gpu_k54_ewma_work_us, relaxed))
		    : ((k54_sil_ms < HAKIOS_K54_GPU_SIL_DECAY_MS) ? os_atomic_load(&gpu_k54_ewma_work_us, relaxed) : 0u);
		if (gpu_k63_en != 0u) {
			want = hakios_k63_gpu_target_opp(gpu_cur_opp, cap, panel_dark,
			    dsub, dsub_80ms, busy_pct, k54_eff_work_us, k54_sil_ms,
			    anim_boosted, touch_boosted, burst_boosted, heavy_boosted,
			    dt_ms, &idle_ms, &low_ms);
		} else if (gpu_k61_en != 0u) {
			want = hakios_k61_gpu_target_opp(gpu_cur_opp, cap, panel_dark,
			    dsub, dsub_80ms, busy_pct, k54_eff_work_us, k54_sil_ms,
			    anim_boosted, touch_boosted, burst_boosted, heavy_boosted,
			    dt_ms, &idle_ms, &low_ms);
		} else if (gpu_k56_en != 0u) {
			want = hakios_k56_gpu_target_opp(gpu_cur_opp, cap, panel_dark,
			    dsub, dsub_80ms, busy_pct, k54_eff_work_us, k54_sil_ms,
			    anim_boosted, touch_boosted, burst_boosted, heavy_boosted,
			    dt_ms, &idle_ms, &low_ms);
		} else if (gpu_k55_en != 0u) {
			want = hakios_k55_gpu_target_opp(gpu_cur_opp, cap, panel_dark,
			    dsub, dsub_80ms, busy_pct, k54_eff_work_us, k54_sil_ms,
			    anim_boosted, touch_boosted, burst_boosted, heavy_boosted,
			    dt_ms, &idle_ms, &low_ms);
		} else if (gpu_k54_en != 0u) {
			want = hakios_k54_gpu_target_opp(gpu_cur_opp, cap, panel_dark,
			    dsub, dsub_80ms, busy_pct, k54_eff_work_us, k54_sil_ms,
			    anim_boosted, touch_boosted, burst_boosted, heavy_boosted,
			    dt_ms, &idle_ms, &low_ms);
		} else if (gpu_k53_en != 0u) {
			want = hakios_k53_gpu_target_opp(gpu_cur_opp, cap, panel_dark,
			    dsub, dsub_80ms, busy_pct, win_avg_work_us, k54_sil_ms,
			    anim_boosted, touch_boosted, burst_boosted, heavy_boosted,
			    gpu_k31_eco, dt_ms, &idle_ms, &low_ms);
		} else {
			uint32_t lit_idle_opp = (!panel_dark && cap >= 3u && silent_ns < 5000ULL * NSEC_PER_MSEC) ? 3u : 1u;
			uint32_t gpu_idle_hold_ms = (!panel_dark && gpu_k31_eco != 0u) ? 320u : 160u;
			if (dsub == 0u && !anim_boosted && !touch_boosted && !heavy_boosted && silent_ns >= 100ULL * NSEC_PER_MSEC) {
				low_ms = 0;
				if (idle_ms < gpu_idle_hold_ms) idle_ms += dt_ms;
				if (idle_ms >= gpu_idle_hold_ms) want = lit_idle_opp;
			} else if (cap >= 8u && (busy_pct >= 55u || heavy_boosted || dsub_80ms >= 45u)) {
				idle_ms = 0;
				if (gpu_cur_opp < cap) { want = cap; low_ms = 0; }
			} else if (anim_boosted || touch_boosted || heavy_boosted || busy_pct >= 35u || dsub_80ms >= 30u) {
				idle_ms = 0;
				uint32_t target = (cap < 7u) ? cap : 7u;
				if (gpu_cur_opp < target) { want = target; low_ms = 0; }
				else if (gpu_cur_opp > target) { low_ms += dt_ms; if (low_ms >= 240u) want = target; }
			} else if (burst_boosted) {
				idle_ms = 0;
				uint32_t target = (cap < 6u) ? cap : 6u;
				if (gpu_cur_opp < target) { want = target; low_ms = 0; }
				else if (gpu_cur_opp > target) { low_ms += dt_ms; if (low_ms >= 240u) want = target; }
			} else if (busy_pct >= 18u || dsub_80ms >= 10u || (gpu_cur_opp <= 1u && dsub > 0u)) {
				idle_ms = 0;
				uint32_t target = (cap < 5u) ? cap : 5u;
				if (gpu_cur_opp < target) { want = target; low_ms = 0; }
				else if (gpu_cur_opp > target) { low_ms += dt_ms; if (low_ms >= 240u) want = target; }
			} else {
				idle_ms = 0;
				uint32_t target = (cap < 3u) ? cap : 3u;
				if (gpu_cur_opp < target) { want = target; low_ms = 0; }
				else if (gpu_cur_opp > target) { low_ms += dt_ms; if (low_ms >= 240u) want = target; }
			}
		}
		if (want > cap) {
			want = cap;
		}
		bool k57_fence_done = (ring_fence_read() == gpu_fence);
		bool k57_want_bw0 = hakios_k57_gpu_want_bw0_ex(gpu_k57_standby_en != 0u, gpu_k57_lit_eco_en != 0u,
		    gpu_k57_bw0_supported, panel_dark, gpu_ifpc_active, gpu_ifpc_ka_held, want, dsub, k57_fence_done, k54_sil_ms);
		if (want != gpu_cur_opp || (!k57_want_bw0 && gpu_cur_bw == 0u)) {
			if (gpu_set_opp(want)) {
				fail_streak = 0;
			} else if (++fail_streak >= 3u) {
				fuxi_say("fuxi-adreno: dynamic GMU DVFS stopped after 3 HFI failures (staying at %u MHz)\n",
				    core_khz / 1000u);
				break;
			}
		}
		if (k57_want_bw0 && gpu_cur_bw != 0u) {
			uint32_t bw0_vote[3] = { 1u, 1u, 0u };
			if (hfi_exchange("gx_dvfs_bw0", 30u, bw0_vote, 3u, 80u)) {
				gpu_cur_bw = 0u;
				os_atomic_store(&gpu_k57_bw0_active, 1u, release);
				os_atomic_inc(&gpu_k57_bw0_hits, relaxed);
			} else {
				gpu_k57_bw0_supported = false;
				fuxi_say("fuxi-adreno: r954-k57 bw0 rejected by GMU, staying on bw=1\n");
			}
		}
		if (panel_dark && gpu_ifpc_active && !gpu_ifpc_ka_held && dsub == 0u && k57_fence_done) {
			if (k57_cx_dark_idle_ms < 600000ULL) {
				k57_cx_dark_idle_ms += (uint64_t)dt_ms;
			}
		} else {
			k57_cx_dark_idle_ms = 0ULL;
		}
		if (hakios_k57_gpu_want_cx_sleep(gpu_k57_cx_sleep_en != 0u,
		    os_atomic_load(&gpu_cx_sleep_armed, acquire) != 0u, gpu_cx_sleep_ready,
		    panel_dark, gpu_ifpc_active, gpu_ifpc_ka_held, dsub, k57_fence_done, k57_cx_dark_idle_ms)) {
			if (gpu_cx_sleep_enter()) {
				k57_cx_dark_idle_ms = 0ULL;
			}
		}
		/*
		 * r821: 高载 UCHE 1MB L2 动态保活 — 120Hz 游戏/活跃交互期暂持 GMU OOB，
		 * 消除 r819 5v5 王者期间每分钟 4,024 次 (67/s) GX 硬件断电清空 L2 与重灌 90 寄存器开销；
		 * 静息 >= 200ms 或息屏立即释放 OOB 恢复 0mW IFPC 省电。
		 */
		bool want_ka = false;
		bool drop_ka = false;
		if (gpu_k63_en != 0u) {
			hakios_k63_gpu_ifpc_ka_update(gpu_ifpc_active, panel_dark, gpu_ifpc_ka_held,
			    busy_pct, k54_eff_work_us, touch_boosted, heavy_boosted,
			    k54_sil_ms, dt_ms, &light_ka_ms, &want_ka, &drop_ka);
		} else if (gpu_k61_en != 0u) {
			hakios_k61_gpu_ifpc_ka_update(gpu_ifpc_active, panel_dark, gpu_ifpc_ka_held,
			    busy_pct, k54_eff_work_us, touch_boosted, heavy_boosted,
			    k54_sil_ms, dt_ms, &light_ka_ms, &want_ka, &drop_ka);
		} else if (gpu_k56_en != 0u) {
			hakios_k56_gpu_ifpc_ka_update(gpu_ifpc_active, panel_dark, gpu_ifpc_ka_held,
			    busy_pct, k54_eff_work_us, touch_boosted, heavy_boosted,
			    k54_sil_ms, dt_ms, &light_ka_ms, &want_ka, &drop_ka);
		} else if (gpu_k54_en != 0u) {
			hakios_k54_gpu_ifpc_ka_update(gpu_ifpc_active, panel_dark, gpu_ifpc_ka_held,
			    busy_pct, k54_eff_work_us, touch_boosted, heavy_boosted,
			    k54_sil_ms, dt_ms, &light_ka_ms, &want_ka, &drop_ka);
		} else if (gpu_k53_en != 0u) {
			hakios_k53_gpu_ifpc_ka_update(gpu_ifpc_active, panel_dark, gpu_ifpc_ka_held,
			    busy_pct, win_avg_work_us, touch_boosted, heavy_boosted,
			    k54_sil_ms, dt_ms, &light_ka_ms, &want_ka, &drop_ka);
		} else {
			want_ka = gpu_ifpc_active && !panel_dark &&
			    (busy_pct >= 20u || dsub_80ms >= 10u || touch_boosted || heavy_boosted || anim_boosted);
			drop_ka = !gpu_ifpc_active || panel_dark ||
			    (!want_ka && silent_ns >= 200ULL * NSEC_PER_MSEC);
		}
		if (want_ka && !gpu_ifpc_ka_held) {
			lck_mtx_lock(&gmu_oob_lock);
			if (gpu_ifpc_active && gmu_oob_gpu_set()) {
				gpu_ifpc_ka_held = true;
				gpu_ifpc_ka_cycles++;
			}
			lck_mtx_unlock(&gmu_oob_lock);
		} else if (drop_ka && gpu_ifpc_ka_held) {
			lck_mtx_lock(&gmu_oob_lock);
			gmu_oob_gpu_clear();
			gpu_ifpc_ka_held = false;
			lck_mtx_unlock(&gmu_oob_lock);
		}
		bool gpu_active_now = (dsub > 0u) || anim_boosted || touch_boosted || heavy_boosted || burst_boosted || (busy_pct >= 18u);
		if (gpu_cur_opp <= 1u || (!gpu_active_now && silent_ns >= 500ULL * NSEC_PER_MSEC && (gpu_k54_en == 0u || gpu_cur_opp <= 2u))) {
			wait_ms = hakios_k57_gpu_wait_ms(gpu_k57_wakeup_en != 0u, panel_dark, gpu_cur_opp, dsub);
		} else if (gpu_active_now || (gpu_k54_en != 0u && gpu_cur_opp > 2u && dsub == 0u)) {
			wait_ms = 20u;
		} else {
			wait_ms = 80u;
		}
	}
	if (gpu_ifpc_ka_held) {
		lck_mtx_lock(&gmu_oob_lock);
		gmu_oob_gpu_clear();
		gpu_ifpc_ka_held = false;
		lck_mtx_unlock(&gmu_oob_lock);
	}
	os_atomic_store(&gpu_dvfs_running, false, release);
}

void
hakios_adreno_init(void)
{
	uint32_t stage = 0;

	if (!PE_parse_boot_argn("fuxi_gpu", &stage, sizeof(stage)) || stage == 0) {
		return;
	}
	if (stage > 3u) {
		stage = 3u;
	}
	uint32_t speed = (stage >= 3u) ? 8u : 1u;
	uint32_t ifpc_arg = 1u;
	PE_parse_boot_argn("fuxi_gpu_speed", &speed, sizeof(speed));
	PE_parse_boot_argn("fuxi_gpu_ifpc", &ifpc_arg, sizeof(ifpc_arg));
	gpu_ifpc_want = (ifpc_arg != 0u);
	PE_parse_boot_argn("gpu_exact", &gpu_exact, sizeof(gpu_exact));
	PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));

	fuxi_say("fuxi-adreno: starting fuxi SM8550 Adreno 740 stage=%u speed=%u ifpc_want=%u\n",
	    stage, speed, gpu_ifpc_want ? 1u : 0u);

	uint64_t gmu_fw_size = 0;
	int disk = -1;
	const uint8_t *gmu_fw = hakios_image_file("fw", "gmu_gen70200.bin", &gmu_fw_size, &disk);
	if (gmu_fw == NULL || gmu_fw_size != 66844u) {
		fuxi_say("fuxi-adreno: missing/bad fw/gmu_gen70200.bin (size=%llu)\n", gmu_fw_size);
		return;
	}
	fuxi_say("fuxi-adreno: fw/gmu_gen70200.bin %llu bytes on /dev/md%d\n", gmu_fw_size, disk);

	/* Map hardware MMIO windows */
	va_gcc_gpu  = ml_io_map(PHYS_GCC_GPU,  SIZE_GCC_GPU);
	va_gcc_vote = ml_io_map(PHYS_GCC_VOTE, SIZE_GCC_VOTE);
	va_gpucc    = ml_io_map(PHYS_GPUCC,    SIZE_GPUCC);
	va_smmu     = ml_io_map(PHYS_SMMU,     SIZE_SMMU);
	va_gmu      = ml_io_map(PHYS_GMU,      SIZE_GMU);
	va_rscc     = ml_io_map(PHYS_RSCC,     SIZE_RSCC);
	va_pdc      = ml_io_map(PHYS_PDC,      SIZE_PDC);
	va_gpu      = ml_io_map(PHYS_GPU,      SIZE_GPU);
	va_cx_misc  = ml_io_map(PHYS_CX_MISC,  SIZE_CX_MISC);
	if (!va_gcc_gpu || !va_gcc_vote || !va_gpucc || !va_smmu || !va_gmu ||
	    !va_rscc || !va_pdc || !va_gpu || !va_cx_misc) {
		fuxi_say("fuxi-adreno: MMIO map failed\n");
		return;
	}

	gpu_saved_gmu_fw = gmu_fw;
	gpu_saved_gmu_fw_size = gmu_fw_size;
	if (!build_hfi_tables(&gpu_saved_tables)) {
		fuxi_say("fuxi-adreno: HFI table build failed\n");
		return;
	}

	if (!step_power_and_smmu_gr0()) {
		fuxi_say("fuxi-adreno: FAILED at step 1/2 (power/SMMU GR0)\n");
		gpu_block_stop();
		return;
	}
	if (!step_gmu_clocks_and_coldstart(gmu_fw, gmu_fw_size, &gpu_saved_tables)) {
		fuxi_say("fuxi-adreno: FAILED at step 3/4 (GMU clocks/coldstart/HFI)\n");
		gpu_block_stop();
		return;
	}
	if (!step_gx_power_on(speed)) {
		fuxi_say("fuxi-adreno: FAILED at step 5 (GX power-on)\n");
		gpu_block_stop();
		return;
	}
	if (stage == 1u) {
		fuxi_say("fuxi-adreno: STAGE 1 COMPLETE (power/clocks/SMMU/GMU/HFI/GX); shutting down cleanly\n");
		gpu_block_stop();
		return;
	}
	if (!step_core_smmu_cp_and_submit()) {
		fuxi_say("fuxi-adreno: FAILED at step 6 (GPU SMMU/SQE/CP/fenced submit)\n");
		gpu_block_stop();
		return;
	}
	if (!step_zap_and_secure_exit()) {
		fuxi_say("fuxi-adreno: FAILED at step 7 (Zap/secure-mode exit)\n");
		gpu_block_stop();
		return;
	}
	if (stage == 2u) {
		fuxi_say("fuxi-adreno: STAGE 2 COMPLETE (fenced GPU submit + Zap verified); shutting down cleanly\n");
		gpu_block_stop();
		return;
	}

	/* Stage 3 前置双向 16KiB 脏缓存硬件 IO-Coherent 自证明（0 花屏保险丝，不中自动安全回退 NC+dc civac） */
	step_io_coherent_selftest();

	/*
	 * Stage 3 前置航天级 GMU IFPC 真断电自检与自动回退保险丝：
	 * 1) 验真 shadow rptr == 硬件 CP_RB_RPTR，确保提交热路径零 GX 直读；
	 * 2) 发 PM4_SET_MARKER(0x100) 放行 CP IFPC，释放 OOB_GPU_SET 并观测 GX_GDSCR 塌陷 (PWR_ON=0)；
	 * 3) 在 GX 断电态提交带 0x101/0x100 围栏的 CP_MEM_WRITE，实证 AHB Fence 自动唤醒恢复寄存器并回读 PASS；
	 * 4) 任何一步未通过立即恢复 OOB_GPU_SET 退回常电模式，100% 物理防黑屏/防 SError。
	 */
	gpu_ifpc_active = false;
	gpu_ifpc_hits = 0u;
	if (gpu_ifpc_want && gpu_ifpc_hfi_ok) {
		uint32_t hw_rptr = gpu_rd(A740_CP_RB_RPTR) & (GPU_RING_WORDS - 1u);
		uint32_t sh_rptr = ring_rptr_read();
		if (hw_rptr != sh_rptr) {
			fuxi_say("fuxi-adreno: step 8: IFPC skipped (shadow rptr=%u != hw=%u), staying always-on\n",
			    sh_rptr, hw_rptr);
		} else {
			/* 清零 step 6/7 可能残留的任何 RBBM 中断，再把 CP_SET_MARKER(0x100) 严格置于 EVENT_WRITE7 之后 */
			gpu_wr(A740_RBBM_INT_CLEAR_CMD, 0xffffffffu);
			settle();
			uint64_t fence_va = GPU_MEMPTRS_IOVA + 4ULL;
			if (++gpu_fence == 0) {
				gpu_fence = 1;
			}
			uint32_t f_arm = gpu_fence;
			ring_pkt4(A740_CP_SCRATCH_REG2, f_arm);
			ring_pkt7(PM4_EVENT_WRITE7, 4u);
			ring_put(0x31u | (1u << 27)); /* CACHE_CLEAN | WRITE_ENABLED */
			ring_put((uint32_t)fence_va);
			ring_put((uint32_t)(fence_va >> 32));
			ring_put(f_arm);
			ring_pkt7(PM4_THREAD_CONTROL, 1u);
			ring_put(3u); /* BOTH */
			ring_pkt7(PM4_SET_MARKER, 1u);
			ring_put(0x100u); /* IFPC enable */
			ring_write_wptr(ring_wptr);

			bool arm_ok = ring_wait_fence(f_arm, 500u);
			if (arm_ok) {
				gmu_oob_gpu_clear();
				uint32_t col_gdscr = rd32(va_gpucc + CC_GX_GDSCR);
				bool collapsed = false;
				for (unsigned i = 0; i < 100u; i++) {
					col_gdscr = rd32(va_gpucc + CC_GX_GDSCR);
					if ((col_gdscr & GDSC_PWR_ON) == 0u) {
						collapsed = true;
						break;
					}
					sleep_us(200);
				}
				uint32_t pwr_st = rd32(va_gmu + GMU_OFF(REG_GMU_RPMH_PWR_STATE));
				uint32_t gfx_st = rd32(va_gmu + GMU_OFF(REG_GMU_SPTPRAC_STATUS));
				uint32_t unm_int = rd32(va_gmu + GMU_OFF(REG_GMU_RBBM_UNMASKED));
				uint32_t keepalive = rd32(va_gmu + GMU_OFF(REG_GMU_PWR_COL_KEEPALIVE));
				uint32_t hw_ifpc = rd32(va_gmu + GMU_OFF(REG_GMU_PWR_CNTR_XO4_L));

				volatile uint32_t *scratch = (volatile uint32_t *)core_scratch.wcva;
				scratch[0] = 0u;
				settle();
				if (++gpu_fence == 0) {
					gpu_fence = 1;
				}
				uint32_t f_wake = gpu_fence;
				ring_pkt7(PM4_THREAD_CONTROL, 1u);
				ring_put(3u);
				ring_pkt7(PM4_SET_MARKER, 1u);
				ring_put(0x101u); /* IFPC disable */
				ring_pkt7(PM4_MEM_WRITE, 3u);
				ring_put((uint32_t)GPU_SCRATCH_IOVA);
				ring_put((uint32_t)(GPU_SCRATCH_IOVA >> 32));
				ring_put(0x1f9c5afeu);
				ring_pkt4(A740_CP_SCRATCH_REG2, f_wake);
				ring_pkt7(PM4_EVENT_WRITE7, 4u);
				ring_put(0x31u | (1u << 27)); /* CACHE_CLEAN | WRITE_ENABLED */
				ring_put((uint32_t)fence_va);
				ring_put((uint32_t)(fence_va >> 32));
				ring_put(f_wake);
				ring_pkt7(PM4_THREAD_CONTROL, 1u);
				ring_put(3u);
				ring_pkt7(PM4_SET_MARKER, 1u);
				ring_put(0x100u); /* IFPC enable */
				ring_write_wptr(ring_wptr);

				bool wake_ok = ring_wait_fence(f_wake, 500u) && !smmu_check_fault(&core_space);
				__asm__ volatile ("dmb oshld" ::: "memory");
				uint32_t got_w = scratch[0];
				if (wake_ok && got_w == 0x1f9c5afeu) {
					gpu_ifpc_active = true;
					fuxi_say("fuxi-adreno: step 8: GMU IFPC VERIFIED (collapsed=%u gdscr=%#x pwr=%#x gfx=%#x int=%#x ka=%#x xo4=%u -> wake CP_MEM_WRITE PASS, rptr=%u)\n",
					    collapsed ? 1u : 0u, col_gdscr, pwr_st, gfx_st, unm_int, keepalive, hw_ifpc, ring_rptr_read());
				} else {
					(void)gmu_oob_gpu_set();
					fuxi_say("fuxi-adreno: step 8: GMU IFPC wake self-test failed (collapsed=%u gdscr=%#x pwr=%#x gfx=%#x int=%#x ka=%#x wake=%u got=%#x), fallback always-on\n",
					    collapsed ? 1u : 0u, col_gdscr, pwr_st, gfx_st, unm_int, keepalive, wake_ok ? 1u : 0u, got_w);
				}
			} else {
				fuxi_say("fuxi-adreno: step 8: IFPC arm fence timeout, staying always-on\n");
			}
		}
	}

	/* Stage 3: keep Adreno 740 online and start HakiosGPU for Mesa freedreno / CoreAnimation */
	PE_parse_boot_argn("gpu_k34_iova", &gpu_k34_iova, sizeof(gpu_k34_iova));
	const uint64_t init_va_size = (gpu_k34_iova != 0u) ? GPU_CLIENT_VA_SIZE_K34 : GPU_CLIENT_VA_SIZE;
	gpu_va_end = GPU_CLIENT_VA_START + init_va_size;
	gpu_free[0].start = GPU_CLIENT_VA_START;
	gpu_free[0].size = init_va_size;
	gpu_free_count = 1;
	fuxi_say("fuxi-adreno: r896 K34A-IOVA7.5G-3Band enabled=%u va=[%#llx..%#llx) tables=%u o1_commit=1 batch_unmap=1\n",
	    gpu_k34_iova, (unsigned long long)GPU_CLIENT_VA_START, (unsigned long long)gpu_va_end, (unsigned)MAX_SPACE_TABLES);
	gpu_timed = gpu_fence;
	ring_reset_pending = true;
	gpu_kept = true;
	fuxi_say("fuxi-adreno: ADRENO 740 ONLINE FOR RENDERING (%u MHz) -> starting HakiosGPU\n", core_khz / 1000u);
	HakiosGPUStart();
	uint32_t dvfs_on = 1u;
	PE_parse_boot_argn("fuxi_gpu_dvfs", &dvfs_on, sizeof(dvfs_on));
	PE_parse_boot_argn("cpufreq_k31_eco", &gpu_k31_eco, sizeof(gpu_k31_eco));
	PE_parse_boot_argn("fuxi_gpu_k31_eco", &gpu_k31_eco, sizeof(gpu_k31_eco));
	PE_parse_boot_argn("fuxi_gpu_k53", &gpu_k53_en, sizeof(gpu_k53_en));
	PE_parse_boot_argn("fuxi_gpu_k54", &gpu_k54_en, sizeof(gpu_k54_en));
	PE_parse_boot_argn("fuxi_gpu_k55", &gpu_k55_en, sizeof(gpu_k55_en));
	PE_parse_boot_argn("fuxi_gpu_k56", &gpu_k56_en, sizeof(gpu_k56_en));
	PE_parse_boot_argn("fuxi_gpu_k61", &gpu_k61_en, sizeof(gpu_k61_en));
	PE_parse_boot_argn("fuxi_gpu_k63", &gpu_k63_en, sizeof(gpu_k63_en));
	PE_parse_boot_argn("fuxi_gpu_standby", &gpu_k57_standby_en, sizeof(gpu_k57_standby_en));
	PE_parse_boot_argn("fuxi_lit_eco", &gpu_k57_lit_eco_en, sizeof(gpu_k57_lit_eco_en));
	PE_parse_boot_argn("fuxi_gpu_cx_sleep", &gpu_k57_cx_sleep_en, sizeof(gpu_k57_cx_sleep_en));
	PE_parse_boot_argn("fuxi_standby_wakeups", &gpu_k57_wakeup_en, sizeof(gpu_k57_wakeup_en));
	gpu_cx_sleep_ready = (gpu_ifpc_active && zap_loaded && gpu_saved_gmu_fw != NULL);
	if (dvfs_on != 0u) {
		fuxi_say("fuxi-adreno: r893 K31-GPU-Hold enabled=%u (lit_idle_hold=320ms, dark=160ms)\n", gpu_k31_eco);
		fuxi_say("fuxi-adreno: r945-k53b-gpu-dvfs-ifpc=%u(heavy_work=3.5ms,busy=40%%,sweet=OPP3..5,ifpc_ka_drop=40/160ms)\n", gpu_k53_en);
		fuxi_say("fuxi-adreno: r946-k54b-gpu-ewma=%u(heavy=4.5ms+35%%/50%%,step=120ms,idle=OPP2@160ms->OPP1@800ms,ka_drop=30/120ms)\n", gpu_k54_en);
		fuxi_say("fuxi-adreno: r947-k55b-gpu-buf=%u(buf=OPP4@80..320ms->OPP2@320ms->OPP1@800ms,step=180ms,ka_drop=30/120ms)\n", gpu_k55_en);
		fuxi_say("fuxi-adreno: r953-k56-gpu=%u(touch=OPP5/180ms,anim=OPP6/120ms,idle=OPP3->2@160ms->1@500ms,thermal=74/78/82C,ifpc_drop=40/120ms)\n", gpu_k56_en);
		fuxi_say("fuxi-adreno: r956-k61-gpu=%u(heavy_words_gated=42%%/4.2ms,touch=OPP5/140ms,anim=OPP5..6/100ms,idle=OPP2@40ms->1@250ms,ifpc_drop=16/60ms)\n", gpu_k61_en);
		fuxi_say("fuxi-adreno: r957-k63-gpu=%u(dark_boost_gate=1,opp8=72%%/56%%+3.6ms,ifpc_drop=12/48ms,sil_opp1=200ms)\n", gpu_k63_en);
		fuxi_say("fuxi-adreno: r954-k57-gpu-standby=%u(bw0_dark=%ums,bw0_lit=%ums,cx_sleep=%u/%ums,ready=%u,dark_wait_ms=%u)\n",
		    gpu_k57_standby_en, (unsigned)HAKIOS_K57_GPU_DARK_BW0_MS,
		    gpu_k57_lit_eco_en != 0u ? (unsigned)HAKIOS_K57_GPU_LIT_BW0_MS : 0u,
		    gpu_k57_cx_sleep_en, (unsigned)HAKIOS_K57_GPU_CX_SLEEP_MS, gpu_cx_sleep_ready ? 1u : 0u,
		    gpu_k57_wakeup_en != 0u ? (unsigned)HAKIOS_K57_GPU_DARK_WAIT_MS : 500u);
		os_atomic_store(&gpu_dvfs_stop, false, release);
		thread_t dthread;
		if (kernel_thread_start(gpu_dvfs_thread, NULL, &dthread) == KERN_SUCCESS) {
			thread_deallocate(dthread);
		}
	}
}
