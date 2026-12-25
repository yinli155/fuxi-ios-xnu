/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * AdrenoZero-VPU: 小米 13 (fuxi / SM8550 kalama) Iris v3 硬件视频解码内核驱动
 *
 * 洁净室自主架构设计（M1 里程碑）：
 *   1. 固件校验：从根文件系统 /fw/vpu30_4v.mbn（或 resident image fw/vpu30_4v.mbn）读入
 *      高通签名 ELF32 Xtensa 固件，提取 PH[0] ELF 头 + MBN 哈希签名段，并将全部可加载段
 *      装载至小米 13 原厂保留内存 video_region@9bb00000 (7 MiB)。
 *   2. 电源与时钟（严守共享电源轨红线）：
 *      - 持 hakios_rsc_lock 经 RPMh DRV2 只升不降确认 mmcx.lvl / mxc.lvl；
 *      - 严禁拉低共用 mmcx/mxc/cx/mx 供电轨，严禁触碰 SH0/MC0/CN0 总线投票；
 *      - 按序使能 GCC VIDEO AHB/XO/AXI0、锁定 VIDEO_CC Lucid Ole PLL0 (720 MHz)、
 *        配置 MVS0_CLK_SRC 并按 POLL_CFG_GDSCR 规范上电 MVS0C/MVS0 GDSC 与分支时钟。
 *   3. SMMU 与共享环队：
 *      - 持 hakios_smmu_lock 在 apps_smmu@15000000 为 non_secure_cb (SID 0x1940) 分配独立
 *        空闲 SMR 槽与 Stage-1 Context Bank，将 1 MiB 共享区域映射至 IOVA 0x25800000；
 *      - 构建 HFI Gen2 队列头表（456 B）+ 3 条 256 KiB 环队（CMDQ/MSGQ/DBGQ）+ 4 KiB SFR，
 *        全部共享读写均配合显式 dc civac + dsb sy 维持跨核一致性。
 *   4. TrustZone PAS 9 与 HFI Gen2 握手：
 *      - 执行 SCM_PAS_INIT_IMAGE(9) -> SCM_PAS_MEM_SETUP(9) -> SCM_PAS_AUTH_AND_RESET(9)
 *        -> SCM_MP_VIDEO_VAR(0x0c, 0x08) 开放非安全 SMMU 地址池 [0x25800000, 0xe0000000)；
 *      - 配置预设寄存器 0x0b0088、UC_REGION/QTBL/SFR 引导邮箱并等待 Xtensa 内核就绪；
 *      - 通过自研 HFI Gen2 封包器发送 HFI_CMD_INIT (ARCH_LX + SM8550 7 项 UBWC 参数) 与
 *        HFI_PROP_IMAGE_VERSION，校验 ACK 并打印/暴露真机 VPU 固件版本号。
 *   5. 安全关机保护：
 *      - hakios_fuxi_vdec_quiesce() 在关中断单核态无锁有界（<= 30 ms）执行 HFI 休眠、
 *        Iris v3 控制器/硬件安全断链复位、GDSC/时钟/PLL0 关闭、PAS 9 SHUTDOWN 与 SMMU 解绑，
 *        0 次触碰共用 RPMh 供电轨；未启用或未触碰硬件时 0 次 MMIO/SMC 直接返回。
 */

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/hakios.vdec.h>
#include "hakios_vdec_p010.h"
#include <sys/kauth.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern void loader_log_putc(char c);
extern lck_mtx_t hakios_smmu_lock;
extern lck_mtx_t hakios_rsc_lock;
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

/* ---- 驱动状态与可观测 sysctl ----------------------------------------------------------------------- */

enum az_vpu_stage {
	AZ_VPU_FAULT       = -1,
	AZ_VPU_OFF         = 0,
	AZ_VPU_PROBING     = 1,
	AZ_VPU_FW_LOADED   = 2,
	AZ_VPU_CLOCKS_ON   = 3,
	AZ_VPU_SMMU_READY  = 4,
	AZ_VPU_PAS_BOOTED  = 5,
	AZ_VPU_CTRL_READY  = 6,
	AZ_VPU_HFI_READY   = 7,
	AZ_VPU_M2_PASS     = 8,
};

static int az_vpu_state = AZ_VPU_OFF;
static char az_vpu_fw_ver[128] = "uninitialized";
static uint32_t az_vpu_enable_arg = 0;
static volatile bool az_vpu_leaving = false;
static volatile bool az_vpu_hw_touched = false;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, fuxi_vdec_state, CTLFLAG_RD | CTLFLAG_LOCKED,
    &az_vpu_state, 0, "AdrenoZero-VPU SM8550 Iris v3 state (0=off, 7=m1_hfi, 8=m2_pass, -1=fault)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, fuxi_vdec_fw_ver, CTLFLAG_RD | CTLFLAG_LOCKED,
    az_vpu_fw_ver, 0, "AdrenoZero-VPU SM8550 Iris v3 firmware version string");

/* ---- 日志与底层原语（16KB 页对齐映射 + 显式单指令 MMIO） ------------------------------------------- */

static int az_log(const char *fmt, ...) __printflike(1, 2);

static int
az_log(const char *fmt, ...)
{
	char line[320];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	for (const char *p = line; *p != '\0'; p++) {
		loader_log_putc(*p);
	}
	if (!az_vpu_leaving && ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return n;
}

/* 避免编译器生成 str wzr 触发 SM8550 EL2 hypervisor 异常 */
static uint32_t __attribute__((noinline))
az_rd32(vm_offset_t addr)
{
	uint32_t v;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (v) : "r" (addr) : "memory");
	return v;
}

static void __attribute__((noinline))
az_wr32(vm_offset_t addr, uint32_t val)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (val), "r" (addr) : "memory");
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
az_spin_us(uint32_t us)
{
	uint64_t deadline;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &deadline);
	deadline += mach_absolute_time();
	while (mach_absolute_time() < deadline) {
	}
}

static void
az_sleep_ms(uint32_t ms)
{
	if (az_vpu_leaving || !ml_get_interrupts_enabled()) {
		az_spin_us(ms * 1000u);
	} else {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

static void
az_cache_clean_range(vm_offset_t va, size_t len)
{
	vm_offset_t start = va & ~(vm_offset_t)63u;
	vm_offset_t end = (va + len + 63u) & ~(vm_offset_t)63u;

	__asm__ volatile ("dsb ish" ::: "memory");
	for (vm_offset_t p = start; p < end; p += 64u) {
		__asm__ volatile ("dc civac, %0" : : "r" (p) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* 严格 16KB (0x3fff) 页对齐 MMIO 映射，杜绝非对齐偏移导致内核异常 */
struct az_io_window {
	vm_offset_t raw_va;
	vm_size_t   raw_size;
	vm_offset_t va;
};

static bool
az_io_map_aligned(uint64_t phys, uint64_t size, struct az_io_window *win)
{
	uint64_t aligned_phys = phys & ~0x3fffULL;
	uint64_t offset = phys - aligned_phys;
	vm_size_t aligned_size = (vm_size_t)((offset + size + 0x3fffULL) & ~0x3fffULL);
	vm_offset_t mapped;

	if (win == NULL || size == 0) {
		return false;
	}
	mapped = ml_io_map((vm_offset_t)aligned_phys, aligned_size);
	if (mapped == 0) {
		return false;
	}
	win->raw_va = mapped;
	win->raw_size = aligned_size;
	win->va = mapped + (vm_offset_t)offset;
	return true;
}

static bool
az_poll_reg32(vm_offset_t addr, uint32_t mask, uint32_t expect, uint32_t step_us, uint32_t max_tries)
{
	for (uint32_t i = 0; i < max_tries; i++) {
		if ((az_rd32(addr) & mask) == expect) {
			return true;
		}
		az_spin_us(step_us);
	}
	return (az_rd32(addr) & mask) == expect;
}

/* ---- SM8550 物理基址与寄存器常量（核实自小米 13 原厂 DTB 与芯片硬件规格） ------------------------- */

#define AZ_GCC_VIDEO_WIN_PHYS           0x00130000ULL   /* GCC 0x00100000 + 0x30000 (16KB 对齐窗口) */
#define AZ_GCC_VIDEO_WIN_SIZE           0x00004000ULL
#define AZ_GCC_OFF_VIDEO_BCR            0x2000u         /* 对应 GCC+0x32000 */
#define AZ_GCC_OFF_VIDEO_AHB            0x2004u         /* 对应 GCC+0x32004 */
#define AZ_GCC_OFF_VIDEO_AXI0           0x2018u         /* 对应 GCC+0x32018 (bit0=en, bit2=ares) */
#define AZ_GCC_OFF_VIDEO_XO             0x2030u         /* 对应 GCC+0x32030 */

#define AZ_VIDEOCC_PHYS                 0x0aaf0000ULL
#define AZ_VIDEOCC_SIZE                 0x00010000ULL

/* Lucid Ole PLL0 (VIDEO_CC + 0x0000) */
#define AZ_PLL0_MODE                    0x0000u
#define AZ_PLL0_OPMODE                  0x0004u
#define AZ_PLL0_STATE                   0x0008u
#define AZ_PLL0_STATUS                  0x000cu
#define AZ_PLL0_L_VAL                   0x0010u
#define AZ_PLL0_ALPHA_VAL               0x0014u
#define AZ_PLL0_USER_CTL                0x0018u
#define AZ_PLL0_USER_CTL_U              0x001cu
#define AZ_PLL0_CONFIG_CTL              0x0020u
#define AZ_PLL0_CONFIG_CTL_U            0x0024u
#define AZ_PLL0_CONFIG_CTL_U1           0x0028u
#define AZ_PLL0_TEST_CTL                0x002cu
#define AZ_PLL0_TEST_CTL_U              0x0030u
#define AZ_PLL0_TEST_CTL_U1             0x0034u
#define AZ_PLL0_TEST_CTL_U2             0x0038u

/* VIDEO_CC RCG / GDSC / 分支时钟偏移 */
#define AZ_VCC_MVS0_CMD_RCGR            0x8000u
#define AZ_VCC_MVS0_CFG_RCGR            0x8004u
#define AZ_VCC_MVS0C_BCR                0x8048u
#define AZ_VCC_MVS0C_GDSCR              0x804cu
#define AZ_VCC_MVS0C_CFG_GDSCR          0x8050u
#define AZ_VCC_MVS0C_CBCR               0x8064u
#define AZ_VCC_MVS0C_DIV2               0x8070u
#define AZ_VCC_MVS0_BCR                 0x80a0u
#define AZ_VCC_MVS0_GDSCR               0x80a4u
#define AZ_VCC_MVS0_CFG_GDSCR           0x80a8u
#define AZ_VCC_MVS0_CBCR                0x80b8u
#define AZ_VCC_MVS0_DIV                 0x80c4u
#define AZ_VCC_AHB_CBCR                 0x80f4u
#define AZ_VCC_XO_CBCR                  0x8124u
#define AZ_VCC_SLEEP_CBCR               0x8140u

#define AZ_GDSC_SW_COLLAPSE             (1u << 0)
#define AZ_GDSC_HW_CONTROL              (1u << 1)
#define AZ_GDSC_RETAIN_FF_EN            (1u << 11)
#define AZ_GDSC_PWR_ON                  (1u << 31)
#define AZ_GDSC_CFG_PWR_DOWN            (1u << 15)      /* CFG_GDSCR (gdscr+0x4) 下电完成位 */
#define AZ_GDSC_CFG_PWR_UP              (1u << 16)      /* CFG_GDSCR (gdscr+0x4) 上电完成位 */
#define AZ_CBCR_ENABLE                  (1u << 0)
#define AZ_CBCR_HWCG                    (1u << 1)
#define AZ_CBCR_ARES                    (1u << 2)
#define AZ_CBCR_CLK_OFF                 (1u << 31)
#define AZ_RCGR_CMD_UPDATE              (1u << 0)

/* SM8550 Iris v3 (qcom,vidc@aa00000) */
#define AZ_IRIS_PHYS                    0x0aa00000ULL
#define AZ_IRIS_SIZE                    0x000f0000ULL

#define AZ_VCODEC_SS_IDLE_STATUSN       0x00070u
#define AZ_AON_MVP_NOC_RESET_REQ        0x1f000u
#define AZ_AON_MVP_NOC_RESET_ACK        0x1f004u
#define AZ_VIDEO_NOC_RESET_MASK         0x00003u

#define AZ_CPU_CS_A2HSOFTINTCLR         0xa001cu
#define AZ_CPU_CS_CTRL_INIT             0xa0048u
#define AZ_CPU_CS_CTRL_STATUS           0xa004cu
#define AZ_CPU_CS_QTBL_INFO             0xa0050u
#define AZ_CPU_CS_QTBL_ADDR             0xa0054u
#define AZ_CPU_CS_SCIACMDARG3           0xa0058u
#define AZ_CPU_CS_SFR_ADDR              0xa005cu
#define AZ_CPU_CS_UC_REGION_ADDR        0xa0064u
#define AZ_CPU_CS_UC_REGION_SIZE        0xa0068u
#define AZ_CPU_CS_H2XSOFTINTEN          0xa0148u
#define AZ_CPU_IC_SOFTINT               0xa0150u
#define AZ_CPU_CS_AHB_BRIDGE_RESET      0xa0160u
#define AZ_CPU_CS_X2RPMH                0xa0168u

#define AZ_WRAPPER_INTR_STATUS          0xb000cu
#define AZ_WRAPPER_INTR_MASK            0xb0010u
#define AZ_WRAPPER_DBG_BRIDGE_LPI_CTL   0xb0054u
#define AZ_WRAPPER_DBG_BRIDGE_LPI_STS   0xb0058u
#define AZ_WRAPPER_CPU_NOC_LPI_CTL      0xb005cu
#define AZ_WRAPPER_CPU_NOC_LPI_STS      0xb0060u
#define AZ_WRAPPER_CORE_PWR_STS         0xb0080u
#define AZ_WRAPPER_CORE_CLK_CFG         0xb0088u

#define AZ_WRAPPER_TZ_CPU_STATUS        0xc0010u
#define AZ_WRAPPER_TZ_CTL_AXI_CLK_CFG   0xc0014u
#define AZ_WRAPPER_TZ_QNS4PDXFIFO_RST   0xc0018u

#define AZ_AON_MVP_NOC_LPI_CTL          0xe0000u
#define AZ_AON_MVP_NOC_LPI_STS          0xe0004u

#define AZ_CTRL_ERR_MASK                0x000000feu
#define AZ_CTRL_PC_READY                0x00000100u
#define AZ_INTR_A2H_BIT                 (1u << 2)
#define AZ_INTR_A2HWD_BIT               (1u << 3)
#define AZ_VIDEO_ARCH_LX                1u

/* 固件保留内存与 TrustZone PAS 9 */
#define AZ_VIDEO_MEM_PHYS               0x9bb00000ULL
#define AZ_VIDEO_MEM_SIZE               0x00700000ULL   /* 7 MiB */
#define AZ_PAS_VIDEO_ID                 9u

/* TrustZone CP 非安全 SMMU 地址池 (DTB non_secure_cb: [0x25800000, 0xe0000000)) */
#define AZ_CP_START                     0x00000000u
#define AZ_CP_SIZE                      0x25800000u
#define AZ_CP_NONPIXEL_START            0x01000000u
#define AZ_CP_NONPIXEL_SIZE             0x24800000u
#define AZ_IOVA_BASE                    0x25800000ULL
#define AZ_UC_REGION_SIZE               0x00100000u     /* 1 MiB 对齐 */
#define AZ_SFR_SIZE                     0x00001000u     /* 4 KiB */

/* apps_smmu@15000000 双非安全 SID (0x1940 非像素 + 0x1947 像素共用 Stage-1 CB，2 GiB 动态 IOVA 池) */
#define AZ_SMMU_PHYS                    0x15000000ULL
#define AZ_VPU_NS_SID                   0x1940u
#define AZ_VPU_PIXEL_SID                0x1947u
#define AZ_VPU_NS_SID_MASK              0x0000u
#define AZ_SMMU_IOVA_POOL_BYTES         0x80000000ULL   /* 2 GiB: [0x25800000, 0xa5800000) < DTB 0xe0000000 */
#define AZ_SMMU_L3_COUNT                1024u           /* 1024 * 2 MiB = 2 GiB (1 L1 + 3 L2 + 1024 L3) */
#define AZ_SMMU_L3_BASE_PAGE            4u              /* pt_va 页偏移: [0]=L1, [1..3]=L2_0..2, [4..1027]=L3 */

/* RPMh cmd-db 与 DRV2 (仅只升不降投票 mmcx.lvl / mxc.lvl) */
#define AZ_CMD_DB_PHYS                  0x81c60000ULL
#define AZ_CMD_DB_SIZE                  0x00020000ULL
#define AZ_RSC_DRV2_PHYS                0x17a20000ULL
#define AZ_RSC_DRV2_SIZE                0x00010000ULL
#define AZ_RPMH_TCS_ID                  1u
#define AZ_RSC_TCS_BASE                 0x0d00u

/* ---- 全局硬件映射与生命周期状态 -------------------------------------------------------------------- */

static struct az_io_window win_gcc;
static struct az_io_window win_vcc;
static struct az_io_window win_iris;
static struct az_io_window win_smmu_gr0;
static struct az_io_window win_smmu_gr1;
static struct az_io_window win_smmu_cb;
static struct az_io_window win_rsc;
static const uint8_t *az_cmd_db_va = NULL;

static bool az_clk_mvs0_on = false;
static bool az_clk_mvs0c_on = false;
static bool az_clk_axi0_on = false;
static bool az_gdsc_mvs0_on = false;
static bool az_gdsc_mvs0c_on = false;
static bool az_pll0_started = false;
static bool az_pas_active = false;
static bool az_ctrl_booted = false;
static bool az_hfi_ready = false;
static bool az_vpu_power_collapsed = false;

int hakios_fuxi_vdec_is_idle(void);
int
hakios_fuxi_vdec_is_idle(void)
{
	return os_atomic_load(&az_vpu_power_collapsed, acquire) ? 1 : 0;
}
static bool az_vpu_dma_coherent = false;

static bool az_smmu_bound = false;
static uint32_t az_smmu_slot = ~0u;
static uint32_t az_smmu_slot_px = ~0u;
static uint32_t az_smmu_cb_idx = ~0u;
static uint32_t az_smmu_saved_smr = 0;
static uint32_t az_smmu_saved_s2cr = 0;
static uint32_t az_smmu_saved_smr_px = 0;
static uint32_t az_smmu_saved_s2cr_px = 0;
static vm_offset_t az_smmu_pt_va = 0;
static vm_size_t az_smmu_pt_bytes = 0;

/* SM8550 Iris v3 (qcom,vidc@aa00000) 原生 GIC SPI 硬中断: DTS <0x00 0xae 0x04> = SPI 174 (INTID 206, level-high) */
#define AZ_VPU_GIC_SPI                  174u
#define AZ_VPU_GIC_INTID                (32u + AZ_VPU_GIC_SPI)
#define AZ_VPU_RX_THREAD_PRI            45

static vm_offset_t az_uc_cached_va = 0;
static uint64_t az_uc_phys = 0;
static vm_offset_t az_uc_va = 0;
static vm_size_t az_uc_bytes = AZ_UC_REGION_SIZE;

static int az_vdec_rx_wake = 0;
static bool az_vpu_irq_attached = false;
static bool az_vpu_irq_enabled = false;
static volatile bool az_vpu_irq_fallback = false;
static volatile bool az_vpu_wd_fired = false;
static volatile uint32_t az_vpu_irq_seq = 0u;
static volatile uint32_t az_vpu_irq_count = 0u;
static volatile uint32_t az_vpu_irq_spurious = 0u;
static volatile uint32_t az_vpu_irq_spurious_streak = 0u;

static inline bool
az_vpu_irq_active(void)
{
	return az_vpu_irq_attached && az_vpu_irq_enabled &&
	    !__atomic_load_n(&az_vpu_irq_fallback, __ATOMIC_ACQUIRE);
}

static void
az_vpu_irq_isr(void *ctx __unused, uint32_t intid)
{
	if (az_vpu_leaving || az_vpu_power_collapsed || !az_hfi_ready || win_iris.va == 0) {
		gic_v3_spi_mask(intid);
		return;
	}
	uint32_t intr = az_rd32(win_iris.va + AZ_WRAPPER_INTR_STATUS);
	if ((intr & (AZ_INTR_A2H_BIT | AZ_INTR_A2HWD_BIT)) == 0u) {
		__atomic_fetch_add(&az_vpu_irq_spurious, 1u, __ATOMIC_RELAXED);
		if (__atomic_add_fetch(&az_vpu_irq_spurious_streak, 1u, __ATOMIC_RELAXED) >= 32u) {
			/* 防异常电平风暴保险丝：立即屏蔽并无感切换至自适应轮询兜底 */
			gic_v3_spi_mask(intid);
			__atomic_store_n(&az_vpu_irq_fallback, true, __ATOMIC_RELEASE);
			__atomic_fetch_add(&az_vpu_irq_seq, 1u, __ATOMIC_RELEASE);
			thread_wakeup((event_t)&az_vdec_rx_wake);
		}
		return;
	}
	az_wr32(win_iris.va + AZ_CPU_CS_A2HSOFTINTCLR, 1u);
	__atomic_store_n(&az_vpu_irq_spurious_streak, 0u, __ATOMIC_RELAXED);
	if ((intr & AZ_INTR_A2HWD_BIT) != 0u) {
		__atomic_store_n(&az_vpu_wd_fired, true, __ATOMIC_RELEASE);
		gic_v3_spi_mask(intid);
	}
	__atomic_fetch_add(&az_vpu_irq_count, 1u, __ATOMIC_RELAXED);
	__atomic_fetch_add(&az_vpu_irq_seq, 1u, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&az_vdec_rx_wake);
}

static void
az_vpu_irq_arm_once(void)
{
	uint32_t want_irq = 1u;

	if (az_vpu_irq_attached) {
		return;
	}
	(void)PE_parse_boot_argn("fuxi_vdec_irq", &want_irq, sizeof(want_irq));
	if (want_irq == 0u) {
		az_log("AdrenoZero-VPU: GIC IRQ disabled by boot-arg fuxi_vdec_irq=0 (poll fallback)\n");
		return;
	}
	__atomic_store_n(&az_vpu_irq_fallback, false, __ATOMIC_RELEASE);
	__atomic_store_n(&az_vpu_wd_fired, false, __ATOMIC_RELEASE);
	__atomic_store_n(&az_vpu_irq_spurious_streak, 0u, __ATOMIC_RELAXED);
	kern_return_t kr = gic_v3_spi_attach(AZ_VPU_GIC_INTID, false, az_vpu_irq_isr, NULL);
	if (kr != KERN_SUCCESS) {
		az_log("AdrenoZero-VPU: GIC IRQ attach failed (intid=%u kr=%d), keeping poll fallback\n",
		    AZ_VPU_GIC_INTID, kr);
		return;
	}
	/* 刚注册时设备处于 idle-suspend 断电态：先 mask，待 resume 握手就绪后再 unmask */
	gic_v3_spi_mask(AZ_VPU_GIC_INTID);
	az_vpu_irq_attached = true;
	az_vpu_irq_enabled = false;
}

static void
az_vpu_irq_enable(void)
{
	if (!az_vpu_irq_attached || az_vpu_irq_enabled ||
	    __atomic_load_n(&az_vpu_irq_fallback, __ATOMIC_ACQUIRE) ||
	    az_vpu_leaving || az_vpu_power_collapsed || !az_hfi_ready || win_iris.va == 0) {
		return;
	}
	az_wr32(win_iris.va + AZ_CPU_CS_A2HSOFTINTCLR, 1u);
	__atomic_store_n(&az_vpu_irq_spurious_streak, 0u, __ATOMIC_RELAXED);
	az_vpu_irq_enabled = true;
	gic_v3_spi_unmask(AZ_VPU_GIC_INTID);
}

static void
az_vpu_irq_disable(void)
{
	if (az_vpu_irq_attached && az_vpu_irq_enabled) {
		gic_v3_spi_mask(AZ_VPU_GIC_INTID);
		az_vpu_irq_enabled = false;
	}
}

static void
az_vpu_irq_detach_all(void)
{
	if (az_vpu_irq_attached) {
		gic_v3_spi_mask(AZ_VPU_GIC_INTID);
		gic_v3_spi_detach(AZ_VPU_GIC_INTID);
		az_vpu_irq_attached = false;
		az_vpu_irq_enabled = false;
	}
}

/* ---- ARM64 TrustZone SCM 调用（支持 1..4 参数，>=4 参数自动走低 4GB 扩展参数页） ------------------- */

#define AZ_SMC_64                       (1ULL << 30)
#define AZ_SMC_SIP                      (2ULL << 24)
#define AZ_SCM_FUNC(svc, cmd)           (AZ_SMC_64 | AZ_SMC_SIP | ((uint64_t)(svc) << 8) | (uint64_t)(cmd))
#define AZ_SCM_INTERRUPTED              1ULL

#define AZ_SCM_SET_REMOTE_STATE         AZ_SCM_FUNC(0x01, 0x0a)
#define AZ_SCM_PAS_INIT_IMAGE           AZ_SCM_FUNC(0x02, 0x01)
#define AZ_SCM_PAS_MEM_SETUP            AZ_SCM_FUNC(0x02, 0x02)
#define AZ_SCM_PAS_AUTH_AND_RESET       AZ_SCM_FUNC(0x02, 0x05)
#define AZ_SCM_PAS_SHUTDOWN             AZ_SCM_FUNC(0x02, 0x06)
#define AZ_SCM_MP_VIDEO_VAR             AZ_SCM_FUNC(0x0c, 0x08)

#define AZ_SCM_ARGINFO_1VAL             0x01ULL
#define AZ_SCM_ARGINFO_2VAL             0x02ULL
#define AZ_SCM_ARGINFO_3VAL             0x03ULL
#define AZ_SCM_ARGINFO_4VAL             0x04ULL
#define AZ_SCM_ARGINFO_VAL_RWBUF        (0x02ULL | (0x02ULL << 6))

static int32_t
az_scm_invoke(uint64_t func, uint64_t arginfo, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3_or_ext,
    uint64_t *res0_out)
{
	uint64_t session = 0;
	int max_loops = az_vpu_leaving ? 16 : 64;

	for (int i = 0; i < max_loops; i++) {
		register uint64_t x0 __asm__("x0") = (i == 0) ? func : AZ_SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = arginfo;
		register uint64_t x2 __asm__("x2") = a0;
		register uint64_t x3 __asm__("x3") = a1;
		register uint64_t x4 __asm__("x4") = a2;
		register uint64_t x5 __asm__("x5") = a3_or_ext;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0"
		    : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6), "+r" (x7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != AZ_SCM_INTERRUPTED) {
			if (res0_out != NULL) {
				*res0_out = x1;
			}
			return (int32_t)x0;
		}
	}
	if (res0_out != NULL) {
		*res0_out = ~0ULL;
	}
	return -1;
}

static bool
az_alloc_scm_page(vm_offset_t *va_out, uint64_t *pa_out, vm_size_t bytes)
{
	vm_size_t sz = (bytes + PAGE_MASK) & ~(vm_size_t)PAGE_MASK;
	vm_offset_t va = 0;
	uint64_t pa = 0;

	if (sz == 0) {
		sz = PAGE_SIZE;
	}
	/* r411 真机实证：SM8550 TrustZone 原生支持 64-bit 物理地址，直接 kmem_alloc 避免无谓 low4G zone_gc */
	if (kmem_alloc(kernel_map, &va, sz, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
		pa = kvtophys(va);
		if (pa != 0) {
			*va_out = va;
			*pa_out = pa;
			return true;
		}
		kmem_free(kernel_map, va, sz);
	}
	return false;
}

static bool
az_scm_protect_video_cp(void)
{
	uint64_t ans = ~0ULL;
	int32_t ret;

	/*
	 * ARM64 QCOM SCM 硬件调用规范 (SCM_SMC_N_REG_ARGS == 4)：
	 * 当 arglen <= 4 时，4 个参数直接经 x2..x5 寄存器传入（仅 arglen > 4 才将 x5 用作扩展参数物理页指针）。
	 */
	ret = az_scm_invoke(AZ_SCM_MP_VIDEO_VAR, AZ_SCM_ARGINFO_4VAL,
	    AZ_CP_START, AZ_CP_SIZE, AZ_CP_NONPIXEL_START, AZ_CP_NONPIXEL_SIZE, &ans);
	az_log("AdrenoZero-VPU: SCM_MP_VIDEO_VAR(cp=0..%#x, nonpx=%#x+%#x): ret=%d ans=%#llx\n",
	    AZ_CP_SIZE, AZ_CP_NONPIXEL_START, AZ_CP_NONPIXEL_SIZE, ret, (unsigned long long)ans);
	return (ret == 0 && ans == 0);
}

/* ---- RPMh cmd-db 只升不降供电确认（绝不拉低 mmcx/mxc/cx/mx，绝不碰 SH0/MC0/CN0） ------------------- */

static uint16_t
az_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
az_le32(const uint8_t *p)
{
	return (uint32_t)az_le16(p) | ((uint32_t)az_le16(p + 2) << 16);
}

static uint32_t
az_cmddb_find_arc_top(const char *res_name, uint32_t *top_idx_out)
{
	char key[8] = { 0 };

	if (az_cmd_db_va == NULL) {
		az_cmd_db_va = (const uint8_t *)ml_io_map_unmappable(AZ_CMD_DB_PHYS, AZ_CMD_DB_SIZE, VM_WIMG_WCOMB);
	}
	if (az_cmd_db_va == NULL || az_le32(az_cmd_db_va + 4) != 0x0c0330dbu) {
		return 0;
	}
	for (unsigned i = 0; i < 8 && res_name[i] != '\0'; i++) {
		key[i] = res_name[i];
	}
	for (unsigned s = 0; s < 8; s++) {
		const uint8_t *hdr = az_cmd_db_va + 8u + 16u * s;
		uint16_t sid = az_le16(hdr);
		size_t ent_off = 144u + az_le16(hdr + 2);
		size_t dat_off = 144u + az_le16(hdr + 4);
		size_t cnt = az_le16(hdr + 6);

		if (sid == 0 || ent_off + cnt * 24u > AZ_CMD_DB_SIZE) {
			continue;
		}
		for (size_t e = 0; e < cnt; e++) {
			const uint8_t *ent = az_cmd_db_va + ent_off + 24u * e;
			bool eq = true;

			for (unsigned k = 0; k < 8; k++) {
				if (ent[k] != (uint8_t)key[k]) {
					eq = false;
					break;
				}
			}
			if (!eq) {
				continue;
			}
			uint32_t addr = az_le32(ent + 16);
			size_t len = az_le16(ent + 20);
			size_t at = dat_off + az_le16(ent + 22);
			uint32_t nlevels = 0;

			if (at + len <= AZ_CMD_DB_SIZE) {
				for (size_t l = 0; l + 1 < len && nlevels < 16; l += 2) {
					uint16_t lv = az_le16(az_cmd_db_va + at + l);
					if (nlevels > 0 && lv == 0) {
						break;
					}
					nlevels++;
				}
			}
			if (nlevels == 0) {
				return 0;
			}
			*top_idx_out = nlevels - 1u;
			return addr;
		}
	}
	return 0;
}

static bool
az_rpmh_raise_arc_rail(const char *rail_name)
{
	uint32_t top_idx = 0;
	uint32_t addr = az_cmddb_find_arc_top(rail_name, &top_idx);
	uint32_t drv_ver, cmd_stride, wait_off, ctl_off, sts_off, en_off, cmd_base;
	vm_offset_t tcs_blk;
	uint32_t tcs_off;
	bool done = false;

	if (addr == 0) {
		return true;
	}
	if (win_rsc.va == 0 && !az_io_map_aligned(AZ_RSC_DRV2_PHYS, AZ_RSC_DRV2_SIZE, &win_rsc)) {
		return false;
	}

	lck_mtx_lock(&hakios_rsc_lock);
	drv_ver = (az_rd32(win_rsc.va) >> 16) & 0xffu;
	if (drv_ver >= 3u) {
		cmd_stride = 24u; wait_off = 0x20u; ctl_off = 0x24u; sts_off = 0x28u; en_off = 0x2cu; cmd_base = 0x34u;
	} else {
		cmd_stride = 20u; wait_off = 0x10u; ctl_off = 0x14u; sts_off = 0x18u; en_off = 0x1cu; cmd_base = 0x30u;
	}
	(void)cmd_stride;
	tcs_blk = win_rsc.va + AZ_RSC_TCS_BASE;
	tcs_off = AZ_RPMH_TCS_ID * 672u;

	if (!az_poll_reg32(tcs_blk + tcs_off + sts_off, 1u, 1u, 10u, 1000u)) {
		lck_mtx_unlock(&hakios_rsc_lock);
		az_log("AdrenoZero-VPU: RPMh TCS %u busy for %s\n", AZ_RPMH_TCS_ID, rail_name);
		return false;
	}

	az_wr32(tcs_blk + tcs_off + ctl_off, 0u);
	az_wr32(tcs_blk + 0x08u, 1u << AZ_RPMH_TCS_ID);
	az_wr32(tcs_blk + tcs_off + cmd_base + 0u, 8u | (1u << 8) | (1u << 16));
	az_wr32(tcs_blk + tcs_off + cmd_base + 4u, addr);
	az_wr32(tcs_blk + tcs_off + cmd_base + 8u, top_idx);
	az_wr32(tcs_blk + tcs_off + wait_off, 1u);
	az_wr32(tcs_blk + tcs_off + en_off, 1u);
	az_wr32(tcs_blk + tcs_off + ctl_off, 1u << 16);
	az_wr32(tcs_blk + tcs_off + ctl_off, (1u << 16) | (1u << 24));

	for (uint32_t w = 0; w < 5000u; w++) {
		if ((az_rd32(tcs_blk + 0x04u) & (1u << AZ_RPMH_TCS_ID)) != 0 ||
		    (az_rd32(tcs_blk + tcs_off + sts_off) & 1u) != 0) {
			done = true;
			break;
		}
		az_spin_us(20u);
	}
	az_wr32(tcs_blk + 0x08u, 1u << AZ_RPMH_TCS_ID);
	az_wr32(tcs_blk + tcs_off + ctl_off, 0u);
	az_wr32(tcs_blk + tcs_off + en_off, 0u);
	lck_mtx_unlock(&hakios_rsc_lock);

	if (!done) {
		az_log("AdrenoZero-VPU: RPMh raise %s timed out\n", rail_name);
	}
	return done;
}

/* ---- 步骤 1：读取并解析原厂 ELF32 Xtensa 固件 vpu30_4v.mbn ----------------------------------------- */

struct az_elf32_hdr {
	uint8_t  ident[16];
	uint16_t type;
	uint16_t machine;
	uint32_t version;
	uint32_t entry;
	uint32_t phoff;
	uint32_t shoff;
	uint32_t flags;
	uint16_t ehsize;
	uint16_t phentsize;
	uint16_t phnum;
	uint16_t shentsize;
	uint16_t shnum;
	uint16_t shstrndx;
};

struct az_elf32_phdr {
	uint32_t type;
	uint32_t offset;
	uint32_t vaddr;
	uint32_t paddr;
	uint32_t filesz;
	uint32_t memsz;
	uint32_t flags;
	uint32_t align;
};

_Static_assert(sizeof(struct az_elf32_hdr) == 52, "ELF32 header size mismatch");
_Static_assert(sizeof(struct az_elf32_phdr) == 32, "ELF32 phdr size mismatch");

struct az_vpu_fw_blob {
	const uint8_t *raw;
	uint64_t       raw_size;
	bool           raw_allocated;
	uint8_t       *mdt;
	uint32_t       mdt_size;
	uint32_t       min_paddr;
	uint32_t       load_span;
	uint32_t       phnum;
	uint32_t       phoff;
	uint32_t       load_seg_cnt;
};

static uint8_t *
az_read_root_file(const char *abs_path, uint64_t *size_out)
{
	vfs_context_t ctx;
	vnode_t vp = NULLVP;
	struct vnode_attr va;
	uint8_t *buf;
	int resid = 0;
	int err;

	/* 严禁在 bsd_init / 根文件系统挂载完成前调用 VFS namei/vnode_lookup */
	if (rootvnode == NULLVP) {
		return NULL;
	}
	ctx = vfs_context_kernel();
	if (ctx == NULL || vnode_lookup(abs_path, 0, &vp, ctx) != 0) {
		return NULL;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size < 4096u || va.va_data_size > 16u * 1024u * 1024u) {
		vnode_put(vp);
		return NULL;
	}
	buf = kalloc_data((size_t)va.va_data_size, Z_WAITOK);
	if (buf == NULL) {
		vnode_put(vp);
		return NULL;
	}
	err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)va.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_put(vp);
	if (err != 0 || resid != 0) {
		kfree_data(buf, (size_t)va.va_data_size);
		return NULL;
	}
	*size_out = va.va_data_size;
	return buf;
}

static void
az_fw_release(struct az_vpu_fw_blob *fw)
{
	if (fw->mdt != NULL && fw->mdt_size != 0) {
		kfree_data(fw->mdt, fw->mdt_size);
	}
	if (fw->raw != NULL && fw->raw_allocated) {
		uint8_t *raw_ptr = __DECONST(uint8_t *, fw->raw);

		kfree_data(raw_ptr, (size_t)fw->raw_size);
	}
	bzero(fw, sizeof(*fw));
}

static bool
az_fw_load_and_parse(struct az_vpu_fw_blob *fw)
{
	struct az_elf32_hdr ehdr;
	uint32_t hash_off = 0, hash_sz = 0;
	uint32_t min_pa = ~0u, max_pa = 0;
	uint32_t hdr_table_bytes;

	bzero(fw, sizeof(*fw));

	/* 优先从 resident image fw/ 读取，否则轮询等待根文件系统 /fw/vpu30_4v.mbn 挂载就绪 */
	fw->raw = hakios_image_file("fw", "vpu30_4v.mbn", &fw->raw_size, NULL);
	if (fw->raw != NULL) {
		fw->raw_allocated = false;
	} else {
		for (unsigned wait_s = 0; wait_s < 30u && !az_vpu_leaving; wait_s++) {
			fw->raw = az_read_root_file("/fw/vpu30_4v.mbn", &fw->raw_size);
			if (fw->raw != NULL) {
				fw->raw_allocated = true;
				break;
			}
			az_sleep_ms(1000u);
		}
	}
	if (fw->raw == NULL || fw->raw_size < sizeof(ehdr)) {
		az_log("AdrenoZero-VPU: step1 FAIL: /fw/vpu30_4v.mbn not found\n");
		return false;
	}

	memcpy(&ehdr, fw->raw, sizeof(ehdr));
	if (memcmp(ehdr.ident, "\x7f" "ELF\x01\x01", 6) != 0 ||
	    ehdr.machine != 0x5eu || ehdr.phentsize != sizeof(struct az_elf32_phdr) ||
	    ehdr.phnum < 3u || ehdr.phnum > 64u ||
	    (uint64_t)ehdr.phoff + (uint64_t)ehdr.phnum * sizeof(struct az_elf32_phdr) > fw->raw_size) {
		az_log("AdrenoZero-VPU: step1 FAIL: invalid ELF32 Xtensa header (mach=%#x phnum=%u)\n",
		    ehdr.machine, ehdr.phnum);
		az_fw_release(fw);
		return false;
	}

	for (uint32_t i = 0; i < ehdr.phnum; i++) {
		struct az_elf32_phdr ph;
		uint32_t seg_type_flag;

		memcpy(&ph, fw->raw + ehdr.phoff + i * sizeof(ph), sizeof(ph));
		seg_type_flag = (ph.flags >> 24) & 0x7u;
		if (seg_type_flag == 2u) {
			hash_off = ph.offset;
			hash_sz = ph.filesz;
			continue;
		}
		if (ph.type != 1u || ph.memsz == 0) {
			continue;
		}
		if (ph.filesz > ph.memsz || (uint64_t)ph.offset + ph.filesz > fw->raw_size) {
			az_log("AdrenoZero-VPU: step1 FAIL: bad segment %u bounds\n", i);
			az_fw_release(fw);
			return false;
		}
		if (ph.paddr < min_pa) {
			min_pa = ph.paddr;
		}
		if (ph.paddr + ph.memsz > max_pa) {
			max_pa = ph.paddr + ph.memsz;
		}
		fw->load_seg_cnt++;
	}

	if (fw->load_seg_cnt == 0 || hash_sz == 0 || (uint64_t)hash_off + hash_sz > fw->raw_size) {
		az_log("AdrenoZero-VPU: step1 FAIL: missing load segments (%u) or hash segment (%u)\n",
		    fw->load_seg_cnt, hash_sz);
		az_fw_release(fw);
		return false;
	}
	fw->min_paddr = min_pa;
	fw->load_span = ((max_pa - min_pa) + 0xfffu) & ~0xfffu;
	if (fw->load_span == 0 || fw->load_span > AZ_VIDEO_MEM_SIZE) {
		az_log("AdrenoZero-VPU: step1 FAIL: load span %#x exceeds video_region %#llx\n",
		    fw->load_span, (unsigned long long)AZ_VIDEO_MEM_SIZE);
		az_fw_release(fw);
		return false;
	}

	/* 拼装 TrustZone PAS_INIT_IMAGE 所需 MDT 缓冲：[ELF 头 + PH 表] + [MBN 哈希签名段] */
	hdr_table_bytes = ehdr.phoff + ehdr.phnum * (uint32_t)sizeof(struct az_elf32_phdr);
	fw->mdt_size = hdr_table_bytes + hash_sz;
	fw->mdt = kalloc_data(fw->mdt_size, Z_WAITOK);
	if (fw->mdt == NULL) {
		az_fw_release(fw);
		return false;
	}
	memcpy(fw->mdt, fw->raw, hdr_table_bytes);
	memcpy(fw->mdt + hdr_table_bytes, fw->raw + hash_off, hash_sz);
	fw->phnum = ehdr.phnum;
	fw->phoff = ehdr.phoff;

	az_log("AdrenoZero-VPU: step1 OK: vpu30_4v.mbn %llu B, mdt=%u B (hash=%u B), %u segs, span=%#x @ %#x\n",
	    (unsigned long long)fw->raw_size, fw->mdt_size, hash_sz, fw->load_seg_cnt, fw->load_span, fw->min_paddr);
	return true;
}

static bool
az_fw_write_reserved_ram(const struct az_vpu_fw_blob *fw)
{
	vm_offset_t dst_va = ml_io_map_unmappable(AZ_VIDEO_MEM_PHYS, AZ_VIDEO_MEM_SIZE, VM_WIMG_WCOMB);

	if (dst_va == 0) {
		az_log("AdrenoZero-VPU: step4 FAIL: map video_region %#llx failed\n",
		    (unsigned long long)AZ_VIDEO_MEM_PHYS);
		return false;
	}
	/* 先整块清零 7 MiB 固件区（覆盖 BSS 段） */
	for (uint64_t off = 0; off < AZ_VIDEO_MEM_SIZE; off += 8u) {
		*(volatile uint64_t *)(dst_va + off) = 0ULL;
	}
	for (uint32_t i = 0; i < fw->phnum; i++) {
		struct az_elf32_phdr ph;
		uint32_t seg_type_flag;
		uint64_t rel_off;

		memcpy(&ph, fw->raw + fw->phoff + i * sizeof(ph), sizeof(ph));
		seg_type_flag = (ph.flags >> 24) & 0x7u;
		if (ph.type != 1u || seg_type_flag == 2u || ph.filesz == 0) {
			continue;
		}
		rel_off = (uint64_t)(ph.paddr - fw->min_paddr);
		if (rel_off + ph.filesz > AZ_VIDEO_MEM_SIZE) {
			ml_io_unmap(dst_va, AZ_VIDEO_MEM_SIZE);
			return false;
		}
		const uint8_t *src = fw->raw + ph.offset;
		volatile uint8_t *dst = (volatile uint8_t *)(dst_va + rel_off);
		for (uint32_t k = 0; k < ph.filesz; k++) {
			dst[k] = src[k];
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	ml_io_unmap(dst_va, AZ_VIDEO_MEM_SIZE);
	az_log("AdrenoZero-VPU: step4 OK: copied %u ELF segments into video_region@%#llx (span=%#x)\n",
	    fw->load_seg_cnt, (unsigned long long)AZ_VIDEO_MEM_PHYS, fw->load_span);
	return true;
}

/* ---- 步骤 2：SM8550 GCC + VIDEO_CC (PLL0 / MVS0C / MVS0 GDSC 与时钟) 上下电 ------------------------ */

static bool
az_gdsc_power_on(uint32_t gdscr_off, uint32_t cfg_off, const char *name, bool *flag_out)
{
	uint32_t val = az_rd32(win_vcc.va + gdscr_off);
	uint32_t cfg = az_rd32(win_vcc.va + cfg_off);

	if ((cfg & AZ_GDSC_CFG_PWR_UP) != 0 && (val & AZ_GDSC_SW_COLLAPSE) == 0) {
		*flag_out = true;
		return true;
	}
	/* 配置标准 SM8550 等待计数 (en_rest=2, en_few=2, clk_dis=6) 与 RETAIN_FF_ENABLE，清 HW_CONTROL */
	val &= ~(AZ_GDSC_SW_COLLAPSE | AZ_GDSC_HW_CONTROL | (0xfu << 20) | (0xfu << 16) | (0xfu << 12));
	val |= (0x2u << 20) | (0x2u << 16) | (0x6u << 12) | AZ_GDSC_RETAIN_FF_EN;
	az_wr32(win_vcc.va + gdscr_off, val);

	/* 遵循 SM8550 POLL_CFG_GDSCR 硬件规范：轮询 CFG_GDSCR (gdscr+0x4) bit 16 (PWR_UP_COMPLETE) */
	if (!az_poll_reg32(win_vcc.va + cfg_off, AZ_GDSC_CFG_PWR_UP, AZ_GDSC_CFG_PWR_UP, 10u, 2000u)) {
		az_log("AdrenoZero-VPU: GDSC %s (%#x) power-on timeout (gdscr=%#x cfg=%#x)\n",
		    name, gdscr_off, az_rd32(win_vcc.va + gdscr_off), az_rd32(win_vcc.va + cfg_off));
		return false;
	}
	*flag_out = true;
	az_spin_us(50u);
	return true;
}

static void
az_gdsc_power_off(uint32_t gdscr_off, uint32_t cfg_off, bool *flag_io)
{
	uint32_t val;

	if (!*flag_io || win_vcc.va == 0) {
		return;
	}
	val = az_rd32(win_vcc.va + gdscr_off);
	val &= ~AZ_GDSC_HW_CONTROL;
	val |= AZ_GDSC_SW_COLLAPSE;
	az_wr32(win_vcc.va + gdscr_off, val);
	/* 遵循 SM8550 POLL_CFG_GDSCR 硬件规范：轮询 CFG_GDSCR (gdscr+0x4) bit 15 (PWR_DOWN_COMPLETE) */
	(void)az_poll_reg32(win_vcc.va + cfg_off, AZ_GDSC_CFG_PWR_DOWN, AZ_GDSC_CFG_PWR_DOWN, 10u, 500u);
	*flag_io = false;
}

static bool
az_pll0_enable_nom(void)
{
	/* SM8550 VIDEO_CC_PLL0 Lucid Ole 官方 NOM 档 1332 MHz (MVS0 /3 = 444 MHz, +85% 算力):
	 * 19.2 MHz * (0x45 + 0x6000/0x10000) = 19.2 * 69.375 = 1332.000 MHz */
	const uint32_t want_l = 0x00000045u;
	const uint32_t want_alpha = 0x00006000u;
	uint32_t mode = az_rd32(win_vcc.va + AZ_PLL0_MODE);

	if ((mode & 1u) != 0 && (mode & (1u << 31)) != 0 &&
	    az_rd32(win_vcc.va + AZ_PLL0_L_VAL) == want_l &&
	    az_rd32(win_vcc.va + AZ_PLL0_ALPHA_VAL) == want_alpha) {
		az_wr32(win_vcc.va + AZ_PLL0_USER_CTL, az_rd32(win_vcc.va + AZ_PLL0_USER_CTL) | 1u);
		az_pll0_started = true;
		return true;
	}

	/* 重配 PLL0 前先确保 MVS0_CLK_SRC 安全切回 XO，避免无毛刺时钟抖动 */
	az_wr32(win_vcc.va + AZ_VCC_MVS0_CFG_RCGR, 0u);
	az_wr32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR, az_rd32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR) | AZ_RCGR_CMD_UPDATE);
	(void)az_poll_reg32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR, AZ_RCGR_CMD_UPDATE, 0u, 10u, 200u);

	az_wr32(win_vcc.va + AZ_PLL0_MODE, 0u);
	az_wr32(win_vcc.va + AZ_PLL0_OPMODE, 0u);
	az_wr32(win_vcc.va + AZ_PLL0_L_VAL, want_l);
	az_wr32(win_vcc.va + AZ_PLL0_ALPHA_VAL, want_alpha);
	az_wr32(win_vcc.va + AZ_PLL0_CONFIG_CTL, 0x20485699u);
	az_wr32(win_vcc.va + AZ_PLL0_CONFIG_CTL_U, 0x00182261u);
	az_wr32(win_vcc.va + AZ_PLL0_CONFIG_CTL_U1, 0x82aa299cu);
	az_wr32(win_vcc.va + AZ_PLL0_USER_CTL, 0x00000000u);
	az_wr32(win_vcc.va + AZ_PLL0_USER_CTL_U, 0x00000005u);
	az_wr32(win_vcc.va + AZ_PLL0_TEST_CTL, 0x00000000u);
	az_wr32(win_vcc.va + AZ_PLL0_TEST_CTL_U, 0x00000003u);
	az_wr32(win_vcc.va + AZ_PLL0_TEST_CTL_U1, 0x00009000u);
	az_wr32(win_vcc.va + AZ_PLL0_TEST_CTL_U2, 0x00000034u);

	/* 释放复位 (bit2) -> OPMODE=1 运行 -> 等 bit31 锁定 -> 打开 main 输出与 outctrl (bit0) */
	az_wr32(win_vcc.va + AZ_PLL0_MODE, 1u << 2);
	az_spin_us(20u);
	az_wr32(win_vcc.va + AZ_PLL0_OPMODE, 1u);
	if (!az_poll_reg32(win_vcc.va + AZ_PLL0_MODE, 1u << 31, 1u << 31, 10u, 3000u)) {
		az_log("AdrenoZero-VPU: VIDEO_CC PLL0 1332MHz lock timeout (mode=%#x sts=%#x)\n",
		    az_rd32(win_vcc.va + AZ_PLL0_MODE), az_rd32(win_vcc.va + AZ_PLL0_STATUS));
		return false;
	}
	az_wr32(win_vcc.va + AZ_PLL0_USER_CTL, az_rd32(win_vcc.va + AZ_PLL0_USER_CTL) | 1u);
	az_wr32(win_vcc.va + AZ_PLL0_MODE, az_rd32(win_vcc.va + AZ_PLL0_MODE) | 1u);
	az_pll0_started = true;
	return true;
}

static void
az_pll0_disable(void)
{
	if (!az_pll0_started || win_vcc.va == 0) {
		return;
	}
	az_wr32(win_vcc.va + AZ_PLL0_MODE, az_rd32(win_vcc.va + AZ_PLL0_MODE) & ~1u);
	az_wr32(win_vcc.va + AZ_PLL0_USER_CTL, az_rd32(win_vcc.va + AZ_PLL0_USER_CTL) & ~1u);
	az_wr32(win_vcc.va + AZ_PLL0_OPMODE, 0u);
	az_wr32(win_vcc.va + AZ_PLL0_MODE, 0u);
	az_pll0_started = false;
}

static bool
az_clocks_and_power_up(void)
{
	/* 1. 仅只升不降确认 mmcx.lvl / mxc.lvl，绝不触碰共用总线投票 */
	if (!az_rpmh_raise_arc_rail("mmcx.lvl") || !az_rpmh_raise_arc_rail("mxc.lvl")) {
		az_log("AdrenoZero-VPU: step2 FAIL: RPMh mmcx/mxc raise failed\n");
		return false;
	}
	az_spin_us(200u);

	/* 2. 使能 GCC 视频接口时钟（AHB/XO 关键分支） */
	az_wr32(win_gcc.va + AZ_GCC_OFF_VIDEO_AHB, az_rd32(win_gcc.va + AZ_GCC_OFF_VIDEO_AHB) | AZ_CBCR_ENABLE);
	az_wr32(win_gcc.va + AZ_GCC_OFF_VIDEO_XO, az_rd32(win_gcc.va + AZ_GCC_OFF_VIDEO_XO) | AZ_CBCR_ENABLE);
	az_spin_us(50u);

	/* 3. 使能 VIDEO_CC 关键分支 AHB/XO/SLEEP 并锁定 PLL0 (1332 MHz NOM -> MVS0=444 MHz) */
	az_wr32(win_vcc.va + AZ_VCC_AHB_CBCR, az_rd32(win_vcc.va + AZ_VCC_AHB_CBCR) | AZ_CBCR_ENABLE);
	az_wr32(win_vcc.va + AZ_VCC_XO_CBCR, az_rd32(win_vcc.va + AZ_VCC_XO_CBCR) | AZ_CBCR_ENABLE);
	az_wr32(win_vcc.va + AZ_VCC_SLEEP_CBCR, az_rd32(win_vcc.va + AZ_VCC_SLEEP_CBCR) | AZ_CBCR_ENABLE);
	az_spin_us(50u);

	if (!az_pll0_enable_nom()) {
		return false;
	}

	/* 4. 配置 video_cc_mvs0_clk_src: src=1 (PLL0_OUT_MAIN), hid_div=1 -> cfg=(1<<8)|1 = 0x101 */
	az_wr32(win_vcc.va + AZ_VCC_MVS0_CFG_RCGR, (1u << 8) | 1u);
	az_wr32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR, az_rd32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR) | AZ_RCGR_CMD_UPDATE);
	if (!az_poll_reg32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR, AZ_RCGR_CMD_UPDATE, 0u, 10u, 1000u)) {
		az_log("AdrenoZero-VPU: step2 FAIL: MVS0_CLK_SRC RCG update timeout\n");
		return false;
	}

	/* 5. 按控制器 -> 硬件核心顺序上电：MVS0C_GDSC -> GCC_VIDEO_AXI0 复位脉冲+使能 -> MVS0C_CLK -> MVS0_GDSC -> MVS0_CLK */
	if (!az_gdsc_power_on(AZ_VCC_MVS0C_GDSCR, AZ_VCC_MVS0C_CFG_GDSCR, "mvs0c", &az_gdsc_mvs0c_on)) {
		return false;
	}

	/* GCC_VIDEO_AXI0_CLK_ARES 脉冲 (bit 2, 1ms) */
	az_wr32(win_gcc.va + AZ_GCC_OFF_VIDEO_AXI0, az_rd32(win_gcc.va + AZ_GCC_OFF_VIDEO_AXI0) | AZ_CBCR_ARES);
	az_spin_us(1000u);
	az_wr32(win_gcc.va + AZ_GCC_OFF_VIDEO_AXI0, az_rd32(win_gcc.va + AZ_GCC_OFF_VIDEO_AXI0) & ~AZ_CBCR_ARES);
	az_spin_us(50u);
	az_wr32(win_gcc.va + AZ_GCC_OFF_VIDEO_AXI0, az_rd32(win_gcc.va + AZ_GCC_OFF_VIDEO_AXI0) | AZ_CBCR_ENABLE);
	az_clk_axi0_on = true;

	az_wr32(win_vcc.va + AZ_VCC_MVS0C_CBCR, az_rd32(win_vcc.va + AZ_VCC_MVS0C_CBCR) | AZ_CBCR_ENABLE);
	if (!az_poll_reg32(win_vcc.va + AZ_VCC_MVS0C_CBCR, AZ_CBCR_CLK_OFF, 0u, 10u, 1000u)) {
		az_log("AdrenoZero-VPU: step2 FAIL: MVS0C_CLK halt timeout (val=%#x)\n",
		    az_rd32(win_vcc.va + AZ_VCC_MVS0C_CBCR));
		return false;
	}
	az_clk_mvs0c_on = true;

	if (!az_gdsc_power_on(AZ_VCC_MVS0_GDSCR, AZ_VCC_MVS0_CFG_GDSCR, "mvs0", &az_gdsc_mvs0_on)) {
		return false;
	}
	/* video_cc_mvs0_clk 带 BRANCH_HALT_SKIP (hwcg bit 1) */
	az_wr32(win_vcc.va + AZ_VCC_MVS0_CBCR, az_rd32(win_vcc.va + AZ_VCC_MVS0_CBCR) | AZ_CBCR_ENABLE);
	az_clk_mvs0_on = true;
	az_spin_us(50u);

	az_log("AdrenoZero-VPU: step2 OK: PLL0=1332MHz (MVS0=444MHz) locked, MVS0C/MVS0 GDSC+clocks active\n");
	return true;
}

static void
az_clocks_hw_off(void)
{
	if (az_gdsc_mvs0_on) {
		az_gdsc_power_off(AZ_VCC_MVS0_GDSCR, AZ_VCC_MVS0_CFG_GDSCR, &az_gdsc_mvs0_on);
	}
	if (az_clk_mvs0_on && win_vcc.va != 0) {
		az_wr32(win_vcc.va + AZ_VCC_MVS0_CBCR, az_rd32(win_vcc.va + AZ_VCC_MVS0_CBCR) & ~AZ_CBCR_ENABLE);
		az_clk_mvs0_on = false;
	}
}

static void
az_clocks_ctrl_off(void)
{
	if (az_clk_mvs0c_on && win_vcc.va != 0) {
		az_wr32(win_vcc.va + AZ_VCC_MVS0C_CBCR, az_rd32(win_vcc.va + AZ_VCC_MVS0C_CBCR) & ~AZ_CBCR_ENABLE);
		(void)az_poll_reg32(win_vcc.va + AZ_VCC_MVS0C_CBCR, AZ_CBCR_CLK_OFF, AZ_CBCR_CLK_OFF, 10u, 300u);
		az_clk_mvs0c_on = false;
	}
	if (az_clk_axi0_on && win_gcc.va != 0) {
		az_wr32(win_gcc.va + AZ_GCC_OFF_VIDEO_AXI0, az_rd32(win_gcc.va + AZ_GCC_OFF_VIDEO_AXI0) & ~AZ_CBCR_ENABLE);
		az_clk_axi0_on = false;
	}
	if (az_gdsc_mvs0c_on) {
		az_gdsc_power_off(AZ_VCC_MVS0C_GDSCR, AZ_VCC_MVS0C_CFG_GDSCR, &az_gdsc_mvs0c_on);
	}
	/* 切回安全 XO 源后再关 PLL0 */
	if (win_vcc.va != 0) {
		az_wr32(win_vcc.va + AZ_VCC_MVS0_CFG_RCGR, 0u);
		az_wr32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR, az_rd32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR) | AZ_RCGR_CMD_UPDATE);
		(void)az_poll_reg32(win_vcc.va + AZ_VCC_MVS0_CMD_RCGR, AZ_RCGR_CMD_UPDATE, 0u, 10u, 200u);
	}
	az_pll0_disable();
}

/* ---- 步骤 3：apps_smmu@15000000 独立 SMR/CB 映射 (non_secure_cb SID 0x1940) ----------------------- */

#define AZ_SMMU_SCR0                    0x000u
#define AZ_SMMU_IDR0                    0x020u
#define AZ_SMMU_IDR1                    0x024u
#define AZ_SMMU_SGFSR                   0x048u
#define AZ_SMMU_SGFSYNR1                0x054u
#define AZ_SMMU_SMR(n)                  (0x800u + 4u * (n))
#define AZ_SMMU_S2CR(n)                 (0xc00u + 4u * (n))
#define AZ_SMMU_CBAR(n)                 (4u * (n))
#define AZ_SMMU_CBA2R(n)                (0x800u + 4u * (n))
#define AZ_SMMU_CBAR_STAGE1             ((1u << 16) | (3u << 8) | (0xfu << 12))

#define AZ_SMMU_CB_SCTLR                0x000u
#define AZ_SMMU_CB_TCR2                 0x010u
#define AZ_SMMU_CB_TTBR0                0x020u
#define AZ_SMMU_CB_TTBR1                0x028u
#define AZ_SMMU_CB_TCR                  0x030u
#define AZ_SMMU_CB_MAIR0                0x038u
#define AZ_SMMU_CB_MAIR1                0x03cu
#define AZ_SMMU_CB_FSR                  0x058u
#define AZ_SMMU_CB_FAR                  0x060u
#define AZ_SMMU_CB_FSYNR0               0x068u
#define AZ_SMMU_CB_TLBIASID             0x610u
#define AZ_SMMU_CB_TLBSYNC              0x7f0u
#define AZ_SMMU_CB_TLBSTATUS            0x7f4u

#define AZ_SMMU_SCTLR_EN                ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12))
#define AZ_SMMU_TCR_39B                 (25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23))
#define AZ_SMMU_TCR2_64B                (1u | (1u << 4) | (7u << 15))
#define AZ_SMMU_MAIR0_STD               0xf404ff44u
#define AZ_SMMU_FSR_CLEAR               0xc00001feu
/* Normal Non-Cacheable (AttrIndx=0 -> MAIR0[7:0]=0x44), AP=RW, SH=Outer, AF=1, nG=1 */
#define AZ_SMMU_PTE_NC_RW               (3ULL | (1ULL << 6) | (2ULL << 8) | (1ULL << 10) | (1ULL << 11))
/* Normal WBWA Inner-Shareable (AttrIndx=1 -> MAIR0[15:8]=0xFF), AP=RW, SH=Inner (硬件 dma-coherent 侦听), AF=1, nG=1 */
#define AZ_SMMU_PTE_COH_RW              (3ULL | (1ULL << 2) | (1ULL << 6) | (3ULL << 8) | (1ULL << 10) | (1ULL << 11))

static inline void
az_dma_sync_for_dev(vm_offset_t addr, size_t len)
{
	if (az_vpu_dma_coherent) {
		__asm__ volatile ("dsb ish" ::: "memory");
	} else {
		az_cache_clean_range(addr, len);
	}
}

static inline void
az_dma_sync_for_cpu(vm_offset_t addr, size_t len)
{
	if (az_vpu_dma_coherent) {
		__asm__ volatile ("dsb ish" ::: "memory");
	} else {
		az_cache_clean_range(addr, len);
	}
}

static bool az_smmu_tlb_dirty = false;

static void
az_smmu_tlb_flush_cb(void)
{
	if (win_smmu_cb.va == 0 || az_smmu_cb_idx == ~0u) {
		return;
	}
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_TLBIASID, az_smmu_cb_idx);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_TLBSYNC, 1u);
	(void)az_poll_reg32(win_smmu_cb.va + AZ_SMMU_CB_TLBSTATUS, 1u, 0u, 10u, 500u);
	az_smmu_tlb_dirty = false;
}

static bool
az_smmu_map_range_ex(vm_offset_t kva, uint64_t bytes, uint64_t iova_off, bool do_tlb_flush)
{
	uint64_t pg_start, pg_count;
	uint32_t t_first, t_last;

	if (!az_smmu_bound || az_smmu_pt_va == 0 || (iova_off & 0xfffULL) != 0 || (bytes & 0xfffULL) != 0 ||
	    bytes == 0 || iova_off + bytes > AZ_SMMU_IOVA_POOL_BYTES) {
		return false;
	}
	pg_start = iova_off >> 12;
	pg_count = bytes >> 12;
	t_first = (uint32_t)(pg_start >> 9);
	t_last = (uint32_t)((pg_start + pg_count - 1ULL) >> 9);

	for (uint64_t i = 0; i < pg_count; i++) {
		uint64_t idx = pg_start + i;
		uint32_t t = (uint32_t)(idx >> 9);
		uint32_t p = (uint32_t)(idx & 0x1ffu);
		uint64_t *l3 = (uint64_t *)(az_smmu_pt_va + (size_t)(AZ_SMMU_L3_BASE_PAGE + t) * 4096u);
		uint64_t phys_pg = kvtophys(kva + (i << 12));

		if (phys_pg == 0) {
			return false;
		}
		l3[p] = phys_pg | (az_vpu_dma_coherent ? AZ_SMMU_PTE_COH_RW : AZ_SMMU_PTE_NC_RW);
	}
	az_cache_clean_range(az_smmu_pt_va + (size_t)(AZ_SMMU_L3_BASE_PAGE + t_first) * 4096u,
	    (size_t)(t_last - t_first + 1u) * 4096u);
	if (do_tlb_flush) {
		az_smmu_tlb_flush_cb();
	}
	return true;
}

static bool
az_smmu_map_range(vm_offset_t kva, uint64_t bytes, uint64_t iova_off)
{
	return az_smmu_map_range_ex(kva, bytes, iova_off, true);
}

static void
az_smmu_unmap_range_ex(uint64_t bytes, uint64_t iova_off, bool do_tlb_flush)
{
	uint64_t pg_start, pg_count;
	uint32_t t_first, t_last;

	if (!az_smmu_bound || az_smmu_pt_va == 0 || (iova_off & 0xfffULL) != 0 || (bytes & 0xfffULL) != 0 ||
	    bytes == 0 || iova_off + bytes > AZ_SMMU_IOVA_POOL_BYTES) {
		return;
	}
	pg_start = iova_off >> 12;
	pg_count = bytes >> 12;
	t_first = (uint32_t)(pg_start >> 9);
	t_last = (uint32_t)((pg_start + pg_count - 1ULL) >> 9);

	for (uint64_t i = 0; i < pg_count; i++) {
		uint64_t idx = pg_start + i;
		uint32_t t = (uint32_t)(idx >> 9);
		uint32_t p = (uint32_t)(idx & 0x1ffu);
		uint64_t *l3 = (uint64_t *)(az_smmu_pt_va + (size_t)(AZ_SMMU_L3_BASE_PAGE + t) * 4096u);
		l3[p] = 0ULL;
	}
	az_cache_clean_range(az_smmu_pt_va + (size_t)(AZ_SMMU_L3_BASE_PAGE + t_first) * 4096u,
	    (size_t)(t_last - t_first + 1u) * 4096u);
	if (do_tlb_flush) {
		az_smmu_tlb_flush_cb();
	}
}

static void
az_smmu_unmap_range(uint64_t bytes, uint64_t iova_off)
{
	az_smmu_unmap_range_ex(bytes, iova_off, true);
}

static bool
az_smmu_map_uc_region(void)
{
	bool used_cb[256] = { false };
	uint32_t scr0, idr0, idr1, num_smr, num_cb, smmu_pgsz, num_gr_pages, max_cb;
	bool wide_s2cr;
	uint32_t total_4k_pages = (uint32_t)(az_uc_bytes >> 12);
	uint64_t *l1, *l2, ttbr0;

	/*
	 * 必须分配物理连续内存并以 Non-Cacheable (VM_WIMG_WCOMB) 映射给 CPU：
	 * HFI 队列头 q[0]/q[1] 中 rd_word 与 wr_word 仅相距 4B（共处同一 64B Cache Line），
	 * 若走 Cached + dc civac，整行回写会覆盖固件刚写入 DRAM 的相邻指针（导致 CMD 重读
	 * 0x4000003 或吞掉 RAW_DONE 致 coh=1 超时退化）；改为 WCOMB 32-bit 直读写彻底根治。
	 */
	if (kmem_alloc_contig(kernel_map, &az_uc_cached_va, az_uc_bytes, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		az_log("AdrenoZero-VPU: step3 FAIL: alloc %u KB contiguous UC_REGION failed\n",
		    (unsigned)(az_uc_bytes >> 10));
		return false;
	}
	az_uc_phys = kvtophys(az_uc_cached_va);
	if (az_uc_phys == 0ULL) {
		kmem_free(kernel_map, az_uc_cached_va, az_uc_bytes);
		az_uc_cached_va = 0;
		az_log("AdrenoZero-VPU: step3 FAIL: UC_REGION kvtophys failed\n");
		return false;
	}
	/* 一次性刷净 KMA_ZERO 留下的 CPU 缓存行，此后全生命周期仅经 WCOMB 别名 az_uc_va 访问 */
	az_cache_clean_range(az_uc_cached_va, az_uc_bytes);
	az_uc_va = ml_io_map_unmappable((vm_offset_t)az_uc_phys, az_uc_bytes, VM_WIMG_WCOMB);
	if (az_uc_va == 0) {
		kmem_free(kernel_map, az_uc_cached_va, az_uc_bytes);
		az_uc_cached_va = 0;
		az_uc_phys = 0;
		az_log("AdrenoZero-VPU: step3 FAIL: WCOMB map %u KB UC_REGION failed\n",
		    (unsigned)(az_uc_bytes >> 10));
		return false;
	}

	if (!az_io_map_aligned(AZ_SMMU_PHYS, 0x4000ULL, &win_smmu_gr0)) {
		ml_io_unmap(az_uc_va, az_uc_bytes);
		kmem_free(kernel_map, az_uc_cached_va, az_uc_bytes);
		az_uc_va = 0;
		az_uc_cached_va = 0;
		az_uc_phys = 0;
		az_log("AdrenoZero-VPU: step3 FAIL: map apps_smmu GR0 failed\n");
		return false;
	}

	lck_mtx_lock(&hakios_smmu_lock);
	scr0 = az_rd32(win_smmu_gr0.va + AZ_SMMU_SCR0);
	idr0 = az_rd32(win_smmu_gr0.va + AZ_SMMU_IDR0);
	idr1 = az_rd32(win_smmu_gr0.va + AZ_SMMU_IDR1);
	num_smr = idr0 & 0xffu;
	num_cb = idr1 & 0xffu;
	smmu_pgsz = (idr1 >> 31) ? 0x10000u : 0x1000u;
	num_gr_pages = 2u << ((idr1 >> 28) & 7u);
	wide_s2cr = (scr0 & (1u << 3)) != 0;
	max_cb = (num_cb > 4u) ? (num_cb - 4u) : num_cb;

	az_smmu_slot = ~0u;
	az_smmu_slot_px = ~0u;
	az_smmu_cb_idx = ~0u;

	for (uint32_t n = 0; n < num_smr && AZ_SMMU_SMR(n) < 0xc00u; n++) {
		uint32_t smr = az_rd32(win_smmu_gr0.va + AZ_SMMU_SMR(n));
		uint32_t s2cr = az_rd32(win_smmu_gr0.va + AZ_SMMU_S2CR(n));
		bool valid = wide_s2cr ? ((s2cr & (1u << 10)) != 0) : ((smr & 0x80000000u) != 0);

		if (valid) {
			used_cb[s2cr & 0xffu] = true;
			uint32_t eff_mask = ~(((smr >> 16) & 0x7fffu) | AZ_VPU_NS_SID_MASK);
			if ((((smr & 0x7fffu) ^ AZ_VPU_NS_SID) & eff_mask) == 0 ||
			    (((smr & 0x7fffu) ^ AZ_VPU_PIXEL_SID) & eff_mask) == 0) {
				lck_mtx_unlock(&hakios_smmu_lock);
				az_log("AdrenoZero-VPU: step3 FAIL: SMR %u (smr=%#x s2cr=%#x) already claims VPU SID\n",
				    n, smr, s2cr);
				return false;
			}
		} else if (n >= 16u) {
			if (az_smmu_slot == ~0u) {
				az_smmu_slot = n;
				az_smmu_saved_smr = smr;
				az_smmu_saved_s2cr = s2cr;
			} else if (az_smmu_slot_px == ~0u) {
				az_smmu_slot_px = n;
				az_smmu_saved_smr_px = smr;
				az_smmu_saved_s2cr_px = s2cr;
			}
		}
	}
	if (az_smmu_slot == ~0u || az_smmu_slot_px == ~0u) {
		for (uint32_t n = 8u; n < num_smr && AZ_SMMU_SMR(n) < 0xc00u; n++) {
			uint32_t smr = az_rd32(win_smmu_gr0.va + AZ_SMMU_SMR(n));
			uint32_t s2cr = az_rd32(win_smmu_gr0.va + AZ_SMMU_S2CR(n));
			bool valid = wide_s2cr ? ((s2cr & (1u << 10)) != 0) : ((smr & 0x80000000u) != 0);
			if (!valid && n != az_smmu_slot && n != az_smmu_slot_px) {
				if (az_smmu_slot == ~0u) {
					az_smmu_slot = n;
					az_smmu_saved_smr = smr;
					az_smmu_saved_s2cr = s2cr;
				} else if (az_smmu_slot_px == ~0u) {
					az_smmu_slot_px = n;
					az_smmu_saved_smr_px = smr;
					az_smmu_saved_s2cr_px = s2cr;
					break;
				}
			}
		}
	}

	if (win_smmu_gr1.va == 0 && !az_io_map_aligned(AZ_SMMU_PHYS + smmu_pgsz, 0x1000ULL, &win_smmu_gr1)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		ml_io_unmap(az_uc_va, az_uc_bytes);
		kmem_free(kernel_map, az_uc_cached_va, az_uc_bytes);
		az_uc_va = 0;
		az_uc_cached_va = 0;
		az_uc_phys = 0;
		az_log("AdrenoZero-VPU: step3 FAIL: map apps_smmu GR1 failed\n");
		return false;
	}

	for (uint32_t c = 6u; c < max_cb; c++) {
		if (!used_cb[c]) {
			struct az_io_window cand = { 0 };
			uint64_t cb_phys = AZ_SMMU_PHYS + (uint64_t)(num_gr_pages + c) * smmu_pgsz;
			if (az_io_map_aligned(cb_phys, 0x1000ULL, &cand)) {
				if ((az_rd32(cand.va + AZ_SMMU_CB_SCTLR) & 1u) == 0) {
					az_smmu_cb_idx = c;
					win_smmu_cb = cand;
					break;
				}
				ml_io_unmap(cand.raw_va, cand.raw_size);
			}
		}
	}

	if (az_smmu_slot == ~0u || az_smmu_slot_px == ~0u || az_smmu_cb_idx == ~0u || win_smmu_cb.va == 0) {
		lck_mtx_unlock(&hakios_smmu_lock);
		ml_io_unmap(az_uc_va, az_uc_bytes);
		kmem_free(kernel_map, az_uc_cached_va, az_uc_bytes);
		az_uc_va = 0;
		az_uc_cached_va = 0;
		az_uc_phys = 0;
		az_log("AdrenoZero-VPU: step3 FAIL: no free SMMU SMR/CB (smrs=%u cbs=%u)\n", num_smr, num_cb);
		return false;
	}

	/* 预建覆盖 2 GiB ([0x25800000, 0xa5800000)) 的 ARMv8 Stage-1 三级页表 (1 L1 + 3 L2 + 1024 L3) */
	az_smmu_pt_bytes = (vm_size_t)(AZ_SMMU_L3_BASE_PAGE + AZ_SMMU_L3_COUNT) * 4096u;
	if (kmem_alloc(kernel_map, &az_smmu_pt_va, az_smmu_pt_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		lck_mtx_unlock(&hakios_smmu_lock);
		ml_io_unmap(az_uc_va, az_uc_bytes);
		kmem_free(kernel_map, az_uc_cached_va, az_uc_bytes);
		az_uc_va = 0;
		az_uc_cached_va = 0;
		az_uc_phys = 0;
		az_smmu_pt_va = 0;
		return false;
	}

	l1 = (uint64_t *)az_smmu_pt_va;
	l2 = (uint64_t *)(az_smmu_pt_va + 4096u);
	{
		uint64_t *l2_1 = (uint64_t *)(az_smmu_pt_va + 2u * 4096u);
		uint64_t *l2_2 = (uint64_t *)(az_smmu_pt_va + 3u * 4096u);
		l1[0] = kvtophys((vm_offset_t)l2) | 3ULL;
		l1[1] = kvtophys((vm_offset_t)l2_1) | 3ULL;
		l1[2] = kvtophys((vm_offset_t)l2_2) | 3ULL;
		for (uint32_t t = 0; t < AZ_SMMU_L3_COUNT; t++) {
			uint64_t blk_iova = AZ_IOVA_BASE + ((uint64_t)t << 21);
			uint32_t l1i = (uint32_t)((blk_iova >> 30) & 0x1ffu);
			uint32_t l2i = (uint32_t)((blk_iova >> 21) & 0x1ffu);
			uint64_t *l2_sel = (l1i == 0u) ? l2 : ((l1i == 1u) ? l2_1 : l2_2);
			uint64_t *l3 = (uint64_t *)(az_smmu_pt_va + (size_t)(AZ_SMMU_L3_BASE_PAGE + t) * 4096u);
			l2_sel[l2i] = kvtophys((vm_offset_t)l3) | 3ULL;
		}
	}
	/* 先映射前 1 MiB 物理连续 UC_REGION ([0x25800000, 0x25900000)) */
	{
		uint64_t *l3_0 = (uint64_t *)(az_smmu_pt_va + (size_t)AZ_SMMU_L3_BASE_PAGE * 4096u);
		for (uint32_t p = 0; p < total_4k_pages && p < 512u; p++) {
			l3_0[p] = (az_uc_phys + 4096ULL * p) | AZ_SMMU_PTE_NC_RW;
		}
	}
	az_cache_clean_range(az_smmu_pt_va, az_smmu_pt_bytes);

	ttbr0 = kvtophys(az_smmu_pt_va) | ((uint64_t)az_smmu_cb_idx << 48);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_SCTLR, 0u);
	az_wr32(win_smmu_gr1.va + AZ_SMMU_CBA2R(az_smmu_cb_idx), 1u);
	az_wr32(win_smmu_gr1.va + AZ_SMMU_CBAR(az_smmu_cb_idx), AZ_SMMU_CBAR_STAGE1);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_TCR2, AZ_SMMU_TCR2_64B);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_TCR, AZ_SMMU_TCR_39B);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_TTBR0, (uint32_t)ttbr0);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_TTBR0 + 4u, (uint32_t)(ttbr0 >> 32));
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_TTBR1, 0u);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_TTBR1 + 4u, 0u);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_MAIR0, AZ_SMMU_MAIR0_STD);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_MAIR1, 0u);
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_FSR, AZ_SMMU_FSR_CLEAR);
	az_smmu_tlb_flush_cb();
	az_wr32(win_smmu_cb.va + AZ_SMMU_CB_SCTLR, AZ_SMMU_SCTLR_EN);

	/* 绑定双非安全 SID: 0x1940 (非像素/队列/码流) + 0x1947 (像素 DPB/NV12 RAW) 共用同一 CB */
	az_wr32(win_smmu_gr0.va + AZ_SMMU_S2CR(az_smmu_slot), az_smmu_cb_idx | (wide_s2cr ? (1u << 10) : 0u));
	az_wr32(win_smmu_gr0.va + AZ_SMMU_SMR(az_smmu_slot),
	    0x80000000u | (AZ_VPU_NS_SID_MASK << 16) | AZ_VPU_NS_SID);
	az_wr32(win_smmu_gr0.va + AZ_SMMU_S2CR(az_smmu_slot_px), az_smmu_cb_idx | (wide_s2cr ? (1u << 10) : 0u));
	az_wr32(win_smmu_gr0.va + AZ_SMMU_SMR(az_smmu_slot_px),
	    0x80000000u | (AZ_VPU_NS_SID_MASK << 16) | AZ_VPU_PIXEL_SID);
	az_smmu_bound = true;
	lck_mtx_unlock(&hakios_smmu_lock);

	az_log("AdrenoZero-VPU: step3 OK: apps_smmu dual-SID %#x(slot=%u)+%#x(slot=%u) -> cb=%u, pool=2048MB @ IOVA %#llx\n",
	    AZ_VPU_NS_SID, az_smmu_slot, AZ_VPU_PIXEL_SID, az_smmu_slot_px, az_smmu_cb_idx,
	    (unsigned long long)AZ_IOVA_BASE);
	return true;
}

static void
az_smmu_log_fault_if_any(void)
{
	if (!az_smmu_bound || win_smmu_cb.va == 0 || win_smmu_gr0.va == 0) {
		return;
	}
	uint32_t fsr = az_rd32(win_smmu_cb.va + AZ_SMMU_CB_FSR);
	uint32_t gfsr = az_rd32(win_smmu_gr0.va + AZ_SMMU_SGFSR);
	if ((fsr & AZ_SMMU_FSR_CLEAR) != 0 || gfsr != 0) {
		uint64_t far = ((uint64_t)az_rd32(win_smmu_cb.va + AZ_SMMU_CB_FAR + 4u) << 32) |
		    az_rd32(win_smmu_cb.va + AZ_SMMU_CB_FAR);
		az_log("AdrenoZero-VPU: SMMU FAULT cb=%u fsr=%#x far=%#llx fsynr=%#x gfsr=%#x gsynr=%#x\n",
		    az_smmu_cb_idx, fsr, (unsigned long long)far,
		    az_rd32(win_smmu_cb.va + AZ_SMMU_CB_FSYNR0), gfsr,
		    az_rd32(win_smmu_gr0.va + AZ_SMMU_SGFSYNR1));
	}
}

static void
az_smmu_unbind(void)
{
	if (!az_smmu_bound) {
		return;
	}
	az_smmu_log_fault_if_any();
	if (!az_vpu_leaving) {
		lck_mtx_lock(&hakios_smmu_lock);
	}
	if (az_smmu_slot != ~0u && win_smmu_gr0.va != 0) {
		az_wr32(win_smmu_gr0.va + AZ_SMMU_SMR(az_smmu_slot), az_smmu_saved_smr);
		az_wr32(win_smmu_gr0.va + AZ_SMMU_S2CR(az_smmu_slot), az_smmu_saved_s2cr);
	}
	if (az_smmu_slot_px != ~0u && win_smmu_gr0.va != 0) {
		az_wr32(win_smmu_gr0.va + AZ_SMMU_SMR(az_smmu_slot_px), az_smmu_saved_smr_px);
		az_wr32(win_smmu_gr0.va + AZ_SMMU_S2CR(az_smmu_slot_px), az_smmu_saved_s2cr_px);
	}
	if (win_smmu_cb.va != 0) {
		az_wr32(win_smmu_cb.va + AZ_SMMU_CB_SCTLR, 0u);
		az_smmu_tlb_flush_cb();
	}
	if (!az_vpu_leaving) {
		lck_mtx_unlock(&hakios_smmu_lock);
	}
	az_smmu_bound = false;
	az_smmu_slot = ~0u;
	az_smmu_slot_px = ~0u;
	az_smmu_cb_idx = ~0u;
	/* 非关中断 quiesce 路径（如启动失败回滚）配对释放 WCOMB 映射、底层连续页与 SMMU 页表 */
	if (!az_vpu_leaving) {
		if (az_uc_va != 0) {
			ml_io_unmap(az_uc_va, az_uc_bytes);
			az_uc_va = 0;
		}
		if (az_uc_cached_va != 0) {
			kmem_free(kernel_map, az_uc_cached_va, az_uc_bytes);
			az_uc_cached_va = 0;
		}
		az_uc_phys = 0;
		if (az_smmu_pt_va != 0 && az_smmu_pt_bytes > 0) {
			kmem_free(kernel_map, az_smmu_pt_va, az_smmu_pt_bytes);
			az_smmu_pt_va = 0;
			az_smmu_pt_bytes = 0;
		}
	}
}

/* ---- HFI Gen2 共享环队与自主编解码协议栈 ----------------------------------------------------------- */

#define AZ_Q_CMD                        0u
#define AZ_Q_MSG                        1u
#define AZ_Q_DBG                        2u
#define AZ_Q_COUNT                      3u
#define AZ_Q_HDR_MAGIC                  0x0101u
#define AZ_Q_RING_BYTES                 (256u * 1024u)  /* 256 KiB * 3 + 456 B < 1 MiB */
#define AZ_Q_RING_WORDS                 (AZ_Q_RING_BYTES / 4u)
#define AZ_Q_AREA_ALIGNED_SIZE          0x0c1000u       /* ALIGN(456 + 3*256KB, 4KB) */
#define AZ_SFR_OFFSET_IN_UC             AZ_Q_AREA_ALIGNED_SIZE

/* 二进制硬件共享队列头（56 字节，对应 Iris v3 固件约定） */
struct az_q_hdr {
	uint32_t status;
	uint32_t start_iova;
	uint16_t queue_id;
	uint16_t hdr_type;
	uint32_t ring_words;
	uint32_t fixed_pkt_sz;
	uint32_t drop_cnt;
	uint32_t rx_wm;
	uint32_t tx_wm;
	uint32_t rx_req;
	uint32_t tx_req;
	uint32_t rx_irq;
	uint32_t tx_irq;
	uint32_t rd_word;
	uint32_t wr_word;
};

/* 二进制队列总表头（288 + 3*56 = 456 字节） */
struct az_qtbl_hdr {
	uint32_t        version;
	uint32_t        total_bytes;
	uint32_t        first_qhdr_off;
	uint32_t        qhdr_bytes;
	uint32_t        num_queues;
	uint32_t        active_queues;
	uint64_t        host_cookie;
	char            label[256];
	struct az_q_hdr q[AZ_Q_COUNT];
};

_Static_assert(sizeof(struct az_q_hdr) == 56, "HFI queue header must be 56 bytes");
_Static_assert(sizeof(struct az_qtbl_hdr) == 456, "HFI queue table header must be 456 bytes");

/* HFI Gen2 帧头（32 字节）与子包头（32 字节） */
struct az_hfi_frame_hdr {
	uint32_t total_bytes;
	uint32_t session_id;
	uint32_t seq_id;
	uint32_t rsvd[4];
	uint32_t pkt_count;
};

struct az_hfi_pkt_hdr {
	uint32_t pkt_bytes;
	uint32_t type;
	uint32_t flags;
	uint32_t payload_kind;
	uint32_t port;
	uint32_t pkt_id;
	uint32_t rsvd[2];
};

_Static_assert(sizeof(struct az_hfi_frame_hdr) == 32, "HFI Gen2 frame header must be 32 bytes");
_Static_assert(sizeof(struct az_hfi_pkt_hdr) == 32, "HFI Gen2 packet header must be 32 bytes");

/* HFI Gen2 64 字节缓冲描述符 */
struct az_hfi_buf_desc {
	uint32_t type;
	uint32_t index;
	uint64_t base_iova;
	uint32_t addr_offset;
	uint32_t buffer_size;
	uint32_t data_offset;
	uint32_t data_size;
	uint64_t timestamp;
	uint32_t flags;
	uint32_t rsvd[5];
};

_Static_assert(sizeof(struct az_hfi_buf_desc) == 64, "HFI Gen2 buffer descriptor must be 64 bytes");

/* HFI Gen2 协议命令/属性/缓冲/标志常量 */
#define AZ_HFI_CMD_INIT                 0x01000001u
#define AZ_HFI_CMD_POWER_COLLAPSE       0x01000002u
#define AZ_HFI_CMD_OPEN                 0x01000003u
#define AZ_HFI_CMD_CLOSE                0x01000004u
#define AZ_HFI_CMD_START                0x01000005u
#define AZ_HFI_CMD_STOP                 0x01000006u
#define AZ_HFI_CMD_DRAIN                0x01000007u
#define AZ_HFI_CMD_RESUME               0x01000008u
#define AZ_HFI_CMD_BUFFER               0x01000009u
#define AZ_HFI_CMD_SUBSCRIBE_MODE       0x0100000bu
#define AZ_HFI_CMD_SETTINGS_CHANGE      0x0100000cu

#define AZ_HFI_PROP_IMAGE_VERSION       0x03000001u
#define AZ_HFI_PROP_IFPC                0x03000002u
#define AZ_HFI_PROP_UBWC_MAX_CH         0x03000003u
#define AZ_HFI_PROP_UBWC_MAL_LEN        0x03000004u
#define AZ_HFI_PROP_UBWC_HBB            0x03000005u
#define AZ_HFI_PROP_UBWC_SWZL1          0x03000006u
#define AZ_HFI_PROP_UBWC_SWZL2          0x03000007u
#define AZ_HFI_PROP_UBWC_SWZL3          0x03000008u
#define AZ_HFI_PROP_UBWC_SPREAD         0x03000009u

#define AZ_HFI_PROP_CODEC               0x03000100u
#define AZ_HFI_PROP_COLOR_FORMAT        0x03000101u
#define AZ_HFI_PROP_BS_RESOLUTION       0x03000103u
#define AZ_HFI_PROP_LINEAR_STRIDE       0x03000104u
#define AZ_HFI_PROP_CROP_OFFSETS        0x03000105u
#define AZ_HFI_PROP_PROFILE             0x03000107u
#define AZ_HFI_PROP_LEVEL               0x03000108u
#define AZ_HFI_PROP_TIER                0x03000109u
#define AZ_HFI_PROP_STAGE               0x0300010au
#define AZ_HFI_PROP_PIPE                0x0300010bu
#define AZ_HFI_PROP_BIT_DEPTH           0x0300010fu
#define AZ_HFI_PROP_CODED_FRAMES        0x03000120u
#define AZ_HFI_PROP_CABAC_SESSION       0x03000121u
#define AZ_HFI_PROP_HOST_MAX_COUNT      0x03000123u
#define AZ_HFI_PROP_MIN_OUT_COUNT       0x03000124u
#define AZ_HFI_PROP_POC_TYPE            0x03000128u
#define AZ_HFI_PROP_COLOR_INFO          0x03000155u
#define AZ_HFI_PROP_DECODE_ORDER        0x0300015bu
#define AZ_HFI_PROP_PICTURE_TYPE        0x03000162u
#define AZ_HFI_PROP_DEC_DEFAULT_HDR     0x03000168u
#define AZ_HFI_PROP_DEC_START_RAP       0x03000169u
#define AZ_HFI_PROP_NO_OUTPUT           0x0300016au
#define AZ_HFI_PROP_OPB_ENABLE          0x03000184u
#define AZ_HFI_PROP_COMV_COUNT          0x03000193u

#define AZ_HFI_STAGE_1                  1u
#define AZ_HFI_STAGE_2                  2u
#define AZ_HFI_PIPE_SM8550              4u
#define AZ_HFI_HOST_MAX_BUFS            64u
#define AZ_HFI_COLOR_INFO_DEFAULT       0x14000003u     /* unspecified video_format=5, matrix_reserved=3 */

#define AZ_HFI_ERR_SESSION_BEGIN        0x04000000u
#define AZ_HFI_ERR_SESSION_END          0x04ffffffu
#define AZ_HFI_INFO_BEGIN               0x06000000u
#define AZ_HFI_INFO_DRAIN_LAST          0x06000006u
#define AZ_HFI_INFO_PSC_LAST            0x06000007u
#define AZ_HFI_INFO_END                 0x06ffffffu
#define AZ_HFI_MODE_PSC                 0x00000001u
#define AZ_HFI_MODE_PROPERTY            0x00000002u

#define AZ_HFI_CODEC_DEC_AVC            1u
#define AZ_HFI_CODEC_DEC_HEVC           3u
#define AZ_HFI_FMT_NV12                 1u
#define AZ_HFI_FMT_P010                 3u

#define AZ_HFI_BUF_BITSTREAM            0x1u
#define AZ_HFI_BUF_RAW                  0x2u
#define AZ_HFI_BUF_DPB                  0x6u
#define AZ_HFI_BUF_BIN                  0x7u
#define AZ_HFI_BUF_LINE                 0x8u
#define AZ_HFI_BUF_COMV                 0xau
#define AZ_HFI_BUF_NON_COMV             0xbu
#define AZ_HFI_BUF_PERSIST              0xcu

#define AZ_HFI_BUF_HF_NON_SECURE        0x00000200u

#define AZ_HFI_PAY_NONE                 0x0u
#define AZ_HFI_PAY_U32                  0x1u
#define AZ_HFI_PAY_STRUCT               0x5u
#define AZ_HFI_PAY_U32_ENUM             0x9u
#define AZ_HFI_PAY_32_PACKED            0xau
#define AZ_HFI_PAY_U32_ARRAY            0xbu
#define AZ_HFI_PAY_64_PACKED            0xdu

#define AZ_HFI_PORT_NONE                0x0u
#define AZ_HFI_PORT_BITSTREAM           0x1u
#define AZ_HFI_PORT_RAW                 0x2u

#define AZ_HFI_HF_NONE                  0x0u
#define AZ_HFI_HF_INTR                  0x1u
#define AZ_HFI_HF_RESP                  0x2u
#define AZ_HFI_HF_NON_DISCARD           0x4u
#define AZ_HFI_HF_GET_PROP              0x8u

#define AZ_HFI_FF_SUCCESS               0x1u
#define AZ_HFI_FF_INFO                  0x2u
#define AZ_HFI_FF_SESS_ERR              0x4u
#define AZ_HFI_FF_SYS_ERR               0x8u

static uint32_t az_hfi_seq_gen = 1u;
static uint32_t az_hfi_pkt_gen = 1u;

static inline struct az_qtbl_hdr *
az_qtbl_ptr(void)
{
	return (struct az_qtbl_hdr *)az_uc_va;
}

static inline uint8_t *
az_ring_ptr(uint32_t qid)
{
	return (uint8_t *)(az_uc_va + sizeof(struct az_qtbl_hdr) + (size_t)qid * AZ_Q_RING_BYTES);
}

static void
az_hfi_queues_setup(void)
{
	struct az_qtbl_hdr *tbl = az_qtbl_ptr();
	volatile uint32_t *sfr_hdr = (volatile uint32_t *)(az_uc_va + AZ_SFR_OFFSET_IN_UC);

	bzero((void *)az_uc_va, az_uc_bytes);
	tbl->version = 0u;
	tbl->total_bytes = (uint32_t)sizeof(struct az_qtbl_hdr);
	tbl->first_qhdr_off = (uint32_t)(sizeof(struct az_qtbl_hdr) - sizeof(tbl->q));
	tbl->qhdr_bytes = (uint32_t)sizeof(struct az_q_hdr);
	tbl->num_queues = AZ_Q_COUNT;
	tbl->active_queues = AZ_Q_COUNT;
	tbl->host_cookie = 0x415a565055303031ULL;
	strlcpy(tbl->label, "AdrenoZero-VPU", sizeof(tbl->label));

	for (uint32_t id = 0; id < AZ_Q_COUNT; id++) {
		uint32_t ring_off = (uint32_t)sizeof(struct az_qtbl_hdr) + id * AZ_Q_RING_BYTES;
		tbl->q[id].status = 1u;
		tbl->q[id].start_iova = (uint32_t)(AZ_IOVA_BASE + ring_off);
		tbl->q[id].queue_id = (uint16_t)id;
		tbl->q[id].hdr_type = AZ_Q_HDR_MAGIC;
		tbl->q[id].ring_words = AZ_Q_RING_WORDS;
		tbl->q[id].fixed_pkt_sz = 0u;
		tbl->q[id].drop_cnt = 0u;
		tbl->q[id].rx_wm = 1u;
		tbl->q[id].tx_wm = 1u;
		tbl->q[id].rx_req = (id == AZ_Q_DBG) ? 0u : 1u;
		tbl->q[id].tx_req = 0u;
		tbl->q[id].rx_irq = 0u;
		tbl->q[id].tx_irq = 0u;
		tbl->q[id].rd_word = 0u;
		tbl->q[id].wr_word = 0u;
	}
	/* SFR 首字写入缓冲区长度供固件填报故障文本；WCOMB 非缓存映射仅需 dsb sy 排空写缓冲 */
	sfr_hdr[0] = AZ_SFR_SIZE;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
az_dump_sfr_reason(void)
{
	char msg[128];
	const volatile uint8_t *sfr;
	uint32_t n = 0;

	if (az_uc_va == 0) {
		return;
	}
	__asm__ volatile ("dsb ishld" ::: "memory");
	sfr = (const volatile uint8_t *)(az_uc_va + AZ_SFR_OFFSET_IN_UC + 4u);
	for (uint32_t i = 0; i < sizeof(msg) - 1u && sfr[i] != '\0'; i++) {
		uint8_t c = sfr[i];
		if (c >= 0x20u && c <= 0x7eu) {
			msg[n++] = (char)c;
		}
	}
	msg[n] = '\0';
	if (n > 0) {
		az_log("AdrenoZero-VPU: SFR diagnostic: \"%s\"\n", msg);
	}
}

static bool
az_hfi_ring_push_cmd(const void *frame, uint32_t frame_bytes)
{
	struct az_qtbl_hdr *tbl = az_qtbl_ptr();
	volatile struct az_q_hdr *qh = &tbl->q[AZ_Q_CMD];
	uint8_t *ring = az_ring_ptr(AZ_Q_CMD);
	uint32_t rd_b, wr_b, free_b, next_wr;

	if (frame_bytes == 0 || (frame_bytes & 3u) != 0 || frame_bytes >= AZ_Q_RING_BYTES) {
		return false;
	}
	__asm__ volatile ("dsb ishld" ::: "memory");
	rd_b = qh->rd_word * 4u;
	wr_b = qh->wr_word * 4u;
	if (rd_b >= AZ_Q_RING_BYTES || wr_b >= AZ_Q_RING_BYTES) {
		return false;
	}
	free_b = (wr_b >= rd_b) ? (AZ_Q_RING_BYTES - (wr_b - rd_b)) : (rd_b - wr_b);
	if (free_b <= frame_bytes) {
		return false;
	}

	qh->tx_req = 0u;
	next_wr = wr_b + frame_bytes;
	if (next_wr < AZ_Q_RING_BYTES) {
		memcpy(ring + wr_b, frame, frame_bytes);
	} else {
		uint32_t tail = AZ_Q_RING_BYTES - wr_b;
		uint32_t head = frame_bytes - tail;
		memcpy(ring + wr_b, frame, tail);
		if (head > 0) {
			memcpy(ring, (const uint8_t *)frame + tail, head);
		}
		next_wr = head;
	}
	/* 严格先将环队帧体排入 DRAM，再以单次 32-bit 非缓存写推进 wr_word（零踩踏相邻 rd_word） */
	__asm__ volatile ("dsb ishst" ::: "memory");
	qh->wr_word = next_wr / 4u;
	__asm__ volatile ("dsb sy" ::: "memory");

	/* 触发 Host->Xtensa 门铃中断 */
	az_wr32(win_iris.va + AZ_CPU_IC_SOFTINT, 1u);
	return true;
}

static bool
az_hfi_ring_pop(uint32_t qid, uint8_t *out_buf, uint32_t max_bytes, uint32_t *actual_bytes)
{
	struct az_qtbl_hdr *tbl = az_qtbl_ptr();
	volatile struct az_q_hdr *qh = &tbl->q[qid];
	uint8_t *ring = az_ring_ptr(qid);
	uint32_t rd_b, wr_b, pkt_b, next_rd;

	__asm__ volatile ("dsb ishld" ::: "memory");
	rd_b = qh->rd_word * 4u;
	wr_b = qh->wr_word * 4u;
	if (rd_b == wr_b || rd_b >= AZ_Q_RING_BYTES || wr_b >= AZ_Q_RING_BYTES) {
		if (qid == AZ_Q_MSG) {
			qh->rx_req = 1u;
			__asm__ volatile ("dsb sy" ::: "memory");
		}
		return false;
	}

	__asm__ volatile ("dsb ishld" ::: "memory");
	memcpy(&pkt_b, ring + rd_b, 4u);
	if (pkt_b < 4u || (pkt_b & 3u) != 0 || pkt_b > max_bytes || pkt_b >= AZ_Q_RING_BYTES) {
		/* 丢弃异常包并追平读指针，防止队列卡死 */
		qh->rd_word = wr_b / 4u;
		qh->rx_req = (qid == AZ_Q_MSG) ? 1u : 0u;
		__asm__ volatile ("dsb sy" ::: "memory");
		return false;
	}

	next_rd = rd_b + pkt_b;
	if (next_rd < AZ_Q_RING_BYTES) {
		memcpy(out_buf, ring + rd_b, pkt_b);
	} else {
		uint32_t tail = AZ_Q_RING_BYTES - rd_b;
		uint32_t head = pkt_b - tail;
		memcpy(out_buf, ring + rd_b, tail);
		if (head > 0) {
			memcpy(out_buf + tail, ring, head);
		}
		next_rd = head;
	}

	/* 确保整包数据读出完毕再以单次 32-bit 非缓存写推进 rd_word（零踩踏相邻 wr_word） */
	__asm__ volatile ("dsb ish" ::: "memory");
	qh->rd_word = next_rd / 4u;
	qh->rx_req = (qid == AZ_Q_MSG) ? 1u : 0u;
	__asm__ volatile ("dsb sy" ::: "memory");
	*actual_bytes = pkt_b;
	return true;
}

static void
az_hfi_frame_begin(uint8_t *buf, uint32_t session_id)
{
	struct az_hfi_frame_hdr *fh = (struct az_hfi_frame_hdr *)buf;

	bzero(fh, sizeof(*fh));
	fh->total_bytes = (uint32_t)sizeof(*fh);
	fh->session_id = session_id;
	fh->seq_id = az_hfi_seq_gen++;
	fh->pkt_count = 0u;
}

static void
az_hfi_frame_append_raw(uint8_t *buf, uint32_t cap, uint32_t type, uint32_t flags,
    uint32_t pay_kind, uint32_t port, const void *payload, uint32_t pay_bytes)
{
	struct az_hfi_frame_hdr *fh = (struct az_hfi_frame_hdr *)buf;
	uint32_t aligned_pay = (pay_bytes + 3u) & ~3u;
	uint32_t pkt_sz = (uint32_t)sizeof(struct az_hfi_pkt_hdr) + aligned_pay;
	struct az_hfi_pkt_hdr *ph;

	if (fh->total_bytes + pkt_sz > cap) {
		return;
	}
	ph = (struct az_hfi_pkt_hdr *)(buf + fh->total_bytes);
	bzero(ph, pkt_sz);
	ph->pkt_bytes = pkt_sz;
	ph->type = type;
	ph->flags = flags;
	ph->payload_kind = pay_kind;
	ph->port = port;
	ph->pkt_id = az_hfi_pkt_gen++;
	if (payload != NULL && pay_bytes > 0) {
		memcpy((uint8_t *)ph + sizeof(*ph), payload, pay_bytes);
	}
	fh->total_bytes += pkt_sz;
	fh->pkt_count++;
}

static void
az_hfi_frame_append_u32(uint8_t *buf, uint32_t cap, uint32_t type, uint32_t flags,
    bool has_u32, uint32_t val)
{
	az_hfi_frame_append_raw(buf, cap, type, flags,
	    has_u32 ? AZ_HFI_PAY_U32 : AZ_HFI_PAY_NONE, AZ_HFI_PORT_NONE,
	    has_u32 ? &val : NULL, has_u32 ? 4u : 0u);
}

static void
az_drain_dbg_queue(void)
{
	static uint8_t dbg_buf[1024];
	uint32_t sz = 0;

	for (unsigned k = 0; k < 4u; k++) {
		if (!az_hfi_ring_pop(AZ_Q_DBG, dbg_buf, sizeof(dbg_buf), &sz)) {
			break;
		}
		if (sz > 16u) {
			char text[96];
			uint32_t n = 0;
			for (uint32_t i = 16u; i < sz && n < sizeof(text) - 1u; i++) {
				uint8_t c = dbg_buf[i];
				if (c == '\0' || c == '\n' || c == '\r') {
					break;
				}
				if (c >= 0x20u && c <= 0x7eu) {
					text[n++] = (char)c;
				}
			}
			text[n] = '\0';
			if (n > 0) {
				az_log("AdrenoZero-VPU: [fw-dbg] %s\n", text);
			}
		}
	}
}

/* ---- 步骤 5/6/7：TrustZone PAS 9 鉴权拉起 + Xtensa 引导 + HFI SYS_INIT & 固件版本读取 ------------- */

static bool
az_pas_auth_and_start(const struct az_vpu_fw_blob *fw)
{
	vm_offset_t mdt_va = 0;
	uint64_t mdt_pa = 0;
	uint64_t ans = ~0ULL;
	int32_t ret;

	/* 1. 提交 MDT 元数据至 TrustZone 验签 */
	if (!az_alloc_scm_page(&mdt_va, &mdt_pa, fw->mdt_size)) {
		az_log("AdrenoZero-VPU: step5 FAIL: alloc MDT page failed\n");
		return false;
	}
	memcpy((void *)mdt_va, fw->mdt, fw->mdt_size);
	az_cache_clean_range(mdt_va, fw->mdt_size);
	ret = az_scm_invoke(AZ_SCM_PAS_INIT_IMAGE, AZ_SCM_ARGINFO_VAL_RWBUF,
	    AZ_PAS_VIDEO_ID, mdt_pa, 0ULL, 0ULL, &ans);
	kmem_free(kernel_map, mdt_va, (fw->mdt_size + PAGE_MASK) & ~(vm_size_t)PAGE_MASK);
	if (ret != 0 || ans != 0) {
		az_log("AdrenoZero-VPU: step5 FAIL: PAS_INIT_IMAGE(9, pa=%#llx): ret=%d ans=%#llx\n",
		    (unsigned long long)mdt_pa, ret, (unsigned long long)ans);
		return false;
	}
	az_log("AdrenoZero-VPU: step5a OK: TrustZone accepted vpu30_4v.mbn signature (PAS 9)\n");

	/* 2. 向 TrustZone 声明固件物理区 */
	ret = az_scm_invoke(AZ_SCM_PAS_MEM_SETUP, AZ_SCM_ARGINFO_3VAL,
	    AZ_PAS_VIDEO_ID, AZ_VIDEO_MEM_PHYS, fw->load_span, 0ULL, &ans);
	if (ret != 0 || ans != 0) {
		az_log("AdrenoZero-VPU: step5 FAIL: PAS_MEM_SETUP(9, %#llx+%#x): ret=%d ans=%#llx\n",
		    (unsigned long long)AZ_VIDEO_MEM_PHYS, fw->load_span, ret, (unsigned long long)ans);
		return false;
	}

	/* 3. 鉴权并释放 Xtensa 核复位 */
	ret = az_scm_invoke(AZ_SCM_PAS_AUTH_AND_RESET, AZ_SCM_ARGINFO_1VAL,
	    AZ_PAS_VIDEO_ID, 0ULL, 0ULL, 0ULL, &ans);
	if (ret != 0 || ans != 0) {
		az_log("AdrenoZero-VPU: step5 FAIL: PAS_AUTH_AND_RESET(9): ret=%d ans=%#llx\n",
		    ret, (unsigned long long)ans);
		return false;
	}
	az_pas_active = true;
	az_log("AdrenoZero-VPU: step5b OK: TrustZone PAS 9 AUTH_AND_RESET succeeded\n");

	/* 4. 配置 TrustZone CP 保护边界，开放非安全 SMMU 地址池 [0x25800000, 0xe0000000) */
	if (!az_scm_protect_video_cp()) {
		az_log("AdrenoZero-VPU: step5 FAIL: SCM_MP_VIDEO_VAR failed, shutting down PAS 9\n");
		(void)az_scm_invoke(AZ_SCM_PAS_SHUTDOWN, AZ_SCM_ARGINFO_1VAL, AZ_PAS_VIDEO_ID, 0, 0, 0, &ans);
		az_pas_active = false;
		return false;
	}
	return true;
}

static bool
az_vpu3_boot_xtensa(void)
{
	uint32_t mask, ctrl_sts = 0;

	/* SM8550 Iris v3 预设寄存器 (DTB qcom,reg-presets: 0xb0088 = 0x0) */
	az_wr32(win_iris.va + AZ_WRAPPER_CORE_CLK_CFG, 0u);

	/* 解除 A2H 与看门狗中断屏蔽 */
	mask = az_rd32(win_iris.va + AZ_WRAPPER_INTR_MASK);
	mask &= ~(AZ_INTR_A2H_BIT | AZ_INTR_A2HWD_BIT);
	az_wr32(win_iris.va + AZ_WRAPPER_INTR_MASK, mask);

	/* 填写 UC_REGION / QTBL / SFR 引导邮箱寄存器 */
	az_wr32(win_iris.va + AZ_CPU_CS_UC_REGION_ADDR, (uint32_t)AZ_IOVA_BASE);
	az_wr32(win_iris.va + AZ_CPU_CS_UC_REGION_SIZE, AZ_UC_REGION_SIZE);
	az_wr32(win_iris.va + AZ_CPU_CS_QTBL_ADDR, (uint32_t)AZ_IOVA_BASE);
	az_wr32(win_iris.va + AZ_CPU_CS_QTBL_INFO, 1u);
	az_wr32(win_iris.va + AZ_CPU_CS_SFR_ADDR, (uint32_t)(AZ_IOVA_BASE + AZ_SFR_OFFSET_IN_UC + AZ_VIDEO_ARCH_LX));

	/* 触发固件启动并等待 CTRL_STATUS 非零就绪 */
	az_wr32(win_iris.va + AZ_CPU_CS_CTRL_INIT, 1u);
	az_wr32(win_iris.va + AZ_CPU_CS_SCIACMDARG3, 1u);

	for (uint32_t i = 0; i < 2000u; i++) {
		ctrl_sts = az_rd32(win_iris.va + AZ_CPU_CS_CTRL_STATUS);
		if (ctrl_sts != 0u) {
			break;
		}
		az_spin_us(100u);
	}
	if (ctrl_sts == 0u || (ctrl_sts & AZ_CTRL_ERR_MASK) != 0u) {
		az_log("AdrenoZero-VPU: step6 FAIL: Xtensa boot error (ctrl_sts=%#x intr=%#x tz_cpu=%#x)\n",
		    ctrl_sts, az_rd32(win_iris.va + AZ_WRAPPER_INTR_STATUS),
		    az_rd32(win_iris.va + AZ_WRAPPER_TZ_CPU_STATUS));
		az_smmu_log_fault_if_any();
		az_dump_sfr_reason();
		return false;
	}

	az_wr32(win_iris.va + AZ_CPU_CS_H2XSOFTINTEN, 1u);
	az_wr32(win_iris.va + AZ_CPU_CS_X2RPMH, 0u);
	az_ctrl_booted = true;
	az_log("AdrenoZero-VPU: step6 OK: Xtensa booted (ctrl_sts=%#x)\n", ctrl_sts);
	return true;
}

static bool
az_hfi_wait_response(uint32_t want_type, uint32_t timeout_ms, uint8_t *rx_buf, uint32_t rx_cap, uint32_t *rx_len_out)
{
	for (uint32_t t = 0; t < timeout_ms && !az_vpu_leaving; t++) {
		uint32_t intr = az_rd32(win_iris.va + AZ_WRAPPER_INTR_STATUS);
		if ((intr & (AZ_INTR_A2H_BIT | AZ_INTR_A2HWD_BIT)) != 0u) {
			az_wr32(win_iris.va + AZ_CPU_CS_A2HSOFTINTCLR, 1u);
			if ((intr & AZ_INTR_A2HWD_BIT) != 0u) {
				az_log("AdrenoZero-VPU: WATCHDOG IRQ during HFI wait!\n");
				az_dump_sfr_reason();
				return false;
			}
		}
		az_drain_dbg_queue();

		uint32_t got = 0;
		while (az_hfi_ring_pop(AZ_Q_MSG, rx_buf, rx_cap, &got)) {
			if (got < sizeof(struct az_hfi_frame_hdr)) {
				continue;
			}
			struct az_hfi_frame_hdr *fh = (struct az_hfi_frame_hdr *)rx_buf;
			uint32_t off = (uint32_t)sizeof(*fh);

			for (uint32_t p = 0; p < fh->pkt_count && off + sizeof(struct az_hfi_pkt_hdr) <= got; p++) {
				struct az_hfi_pkt_hdr *ph = (struct az_hfi_pkt_hdr *)(rx_buf + off);
				if (ph->pkt_bytes < sizeof(*ph) || off + ph->pkt_bytes > got) {
					break;
				}
				if ((ph->flags & AZ_HFI_FF_SYS_ERR) != 0u) {
					az_log("AdrenoZero-VPU: HFI SYS_ERROR pkt type=%#x flags=%#x\n",
					    ph->type, ph->flags);
					az_dump_sfr_reason();
					return false;
				}
				if (ph->type == want_type) {
					*rx_len_out = got;
					return true;
				}
				off += ph->pkt_bytes;
			}
		}
		az_sleep_ms(1u);
	}
	return false;
}

static bool
az_hfi_sys_init_handshake(void)
{
	uint8_t tx_buf[512];
	static uint8_t rx_buf[2048];
	uint32_t rx_len = 0;

	/* 1. 构造 HFI_CMD_INIT + SM8550 7 项 UBWC 4.0/4.3 参数复合帧 */
	az_hfi_frame_begin(tx_buf, 0u);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_CMD_INIT,
	    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD, true, AZ_VIDEO_ARCH_LX);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_PROP_UBWC_MAX_CH, AZ_HFI_HF_NONE, true, 8u);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_PROP_UBWC_MAL_LEN, AZ_HFI_HF_NONE, true, 32u);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_PROP_UBWC_HBB, AZ_HFI_HF_NONE, true, 16u);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_PROP_UBWC_SWZL1, AZ_HFI_HF_NONE, true, 0u);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_PROP_UBWC_SWZL2, AZ_HFI_HF_NONE, true, 1u);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_PROP_UBWC_SWZL3, AZ_HFI_HF_NONE, true, 1u);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_PROP_UBWC_SPREAD, AZ_HFI_HF_NONE, true, 1u);

	struct az_hfi_frame_hdr *fh = (struct az_hfi_frame_hdr *)tx_buf;
	if (!az_hfi_ring_push_cmd(tx_buf, fh->total_bytes)) {
		az_log("AdrenoZero-VPU: step7 FAIL: push HFI_CMD_INIT failed\n");
		return false;
	}
	if (!az_hfi_wait_response(AZ_HFI_CMD_INIT, 1000u, rx_buf, sizeof(rx_buf), &rx_len)) {
		az_log("AdrenoZero-VPU: step7 FAIL: timeout waiting HFI_CMD_INIT ACK (ctrl_sts=%#x)\n",
		    az_rd32(win_iris.va + AZ_CPU_CS_CTRL_STATUS));
		az_smmu_log_fault_if_any();
		az_dump_sfr_reason();
		return false;
	}
	az_log("AdrenoZero-VPU: step7a OK: HFI_CMD_INIT ACK received (%u B)\n", rx_len);

	/* 2. 请求固件版本号字符串 HFI_PROP_IMAGE_VERSION */
	az_hfi_frame_begin(tx_buf, 0u);
	az_hfi_frame_append_u32(tx_buf, sizeof(tx_buf), AZ_HFI_PROP_IMAGE_VERSION,
	    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_GET_PROP, false, 0u);
	if (az_hfi_ring_push_cmd(tx_buf, fh->total_bytes) &&
	    az_hfi_wait_response(AZ_HFI_PROP_IMAGE_VERSION, 500u, rx_buf, sizeof(rx_buf), &rx_len)) {
		struct az_hfi_frame_hdr *rfh = (struct az_hfi_frame_hdr *)rx_buf;
		uint32_t off = (uint32_t)sizeof(*rfh);
		for (uint32_t p = 0; p < rfh->pkt_count && off + sizeof(struct az_hfi_pkt_hdr) <= rx_len; p++) {
			struct az_hfi_pkt_hdr *rph = (struct az_hfi_pkt_hdr *)(rx_buf + off);
			if (rph->pkt_bytes < sizeof(*rph) || off + rph->pkt_bytes > rx_len) {
				break;
			}
			if (rph->type == AZ_HFI_PROP_IMAGE_VERSION && rph->pkt_bytes > sizeof(*rph)) {
				const uint8_t *str = (const uint8_t *)rph + sizeof(*rph);
				uint32_t slen = rph->pkt_bytes - (uint32_t)sizeof(*rph);
				uint32_t dst = 0;
				for (uint32_t i = 0; i < slen && dst < sizeof(az_vpu_fw_ver) - 1u; i++) {
					uint8_t c = str[i];
					if (c == '\0') {
						if (dst > 0 && az_vpu_fw_ver[dst - 1u] != ' ') {
							az_vpu_fw_ver[dst++] = ' ';
						}
						continue;
					}
					if (c >= 0x20u && c <= 0x7eu) {
						az_vpu_fw_ver[dst++] = (char)c;
					}
				}
				while (dst > 0 && az_vpu_fw_ver[dst - 1u] == ' ') {
					dst--;
				}
				az_vpu_fw_ver[dst] = '\0';
				break;
			}
			off += rph->pkt_bytes;
		}
	} else {
		strlcpy(az_vpu_fw_ver, "vpu30_4v(ack-no-ver)", sizeof(az_vpu_fw_ver));
	}

	/* 注：不开启 HFI IFPC（需配套 MVS0_GDSC HW_CONTROL），空闲低功耗由 300ms 深度断电折叠全权保障 */
	az_hfi_ready = true;
	az_log("AdrenoZero-VPU: step7b OK: HFI SYS_INIT complete! fw_ver=\"%s\"\n", az_vpu_fw_ver);
	return true;
}

/* ---- M2-A 里程碑：完全洁净室 HFI Gen2 会话引擎与 128x128 真实 H.264 像素级硬件解码自检 ----------- */

/*
 * 106 字节 ITU-T H.264 Constrained Baseline Level 3.0 Annex-B IDR 测试码流 (128x128)：
 * 已在本地经 ffmpeg 解码实测 0 警告 0 错误，输出 24,576 B 线性 NV12：
 *   全部 16,384 个 Y 像素 == 0xD2 (210)，全部 4,096 个 U == 0x5A (90)，全部 4,096 个 V == 0xA5 (165)。
 */
static const uint8_t az_m2_test_h264_128x128[106] = {
	0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x1e, 0xda, 0x08, 0x11, 0xa1, 0x00, 0x00, 0x03, 0x00,
	0x01, 0x00, 0x00, 0x03, 0x00, 0x3c, 0x8f, 0x16, 0x2e, 0xa0, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce,
	0x01, 0x0c, 0xb2, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x3a, 0x11, 0x8a, 0x00, 0x02, 0xea, 0x51,
	0xc0, 0x00, 0x47, 0xd6, 0x38, 0x00, 0x08, 0xf3, 0x49, 0xc9, 0xc9, 0xc9, 0xc9, 0xc9, 0xc9, 0xd7,
	0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
	0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75,
	0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xe0,
};

struct az_m2_sess_events {
	uint32_t session_id;
	bool     ack_open;
	bool     ack_start_ip;
	bool     ack_start_op;
	bool     ack_resume;
	bool     ack_drain;
	bool     ack_stop_ip;
	bool     ack_stop_op;
	bool     ack_close;
	bool     got_psc;
	bool     got_raw_done;
	bool     got_error;
	uint32_t err_code;

	/* 固件 PSC 回传属性 */
	uint32_t bs_res;
	uint32_t crop_lo;
	uint32_t crop_hi;
	uint32_t bit_depth;
	uint32_t coded_frames;
	uint32_t fw_min_out;
	uint32_t poc_type;
	uint32_t color_info;
	uint32_t profile;
	uint32_t level;

	/* 固件解出 RAW 帧回报 */
	uint32_t raw_index;
	uint32_t raw_data_off;
	uint32_t raw_filled;
	uint64_t raw_ts;
	uint32_t raw_flags;
};

static bool
az_hfi_send_sess_pkt(uint32_t hdr_sid, uint32_t type, uint32_t flags, uint32_t pay_kind,
    uint32_t port, const void *payload, uint32_t pay_bytes)
{
	uint8_t tx[256];
	struct az_hfi_frame_hdr *fh = (struct az_hfi_frame_hdr *)tx;

	az_hfi_frame_begin(tx, hdr_sid);
	az_hfi_frame_append_raw(tx, sizeof(tx), type, flags, pay_kind, port, payload, pay_bytes);
	return az_hfi_ring_push_cmd(tx, fh->total_bytes);
}

static bool
az_hfi_send_buf_cmd(uint32_t sid, uint32_t port, uint32_t buf_type, uint32_t idx,
    uint64_t iova, uint32_t buf_size, uint32_t data_size, uint64_t ts)
{
	struct az_hfi_buf_desc bd;

	bzero(&bd, sizeof(bd));
	bd.type = buf_type;
	bd.index = idx;
	bd.base_iova = iova;
	bd.addr_offset = 0u;
	bd.buffer_size = (buf_type == AZ_HFI_BUF_BITSTREAM) ? ((buf_size + 255u) & ~255u) : buf_size;
	bd.data_offset = 0u;
	bd.data_size = data_size;
	bd.timestamp = ts;
	bd.flags = AZ_HFI_BUF_HF_NON_SECURE;

	return az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_BUFFER, AZ_HFI_HF_INTR, AZ_HFI_PAY_STRUCT,
	    port, &bd, (uint32_t)sizeof(bd));
}

static void
az_hfi_process_msg_frame(struct az_m2_sess_events *ev, const uint8_t *rx_buf, uint32_t rx_len)
{
	const struct az_hfi_frame_hdr *fh;
	uint32_t off;

	if (rx_len < sizeof(*fh)) {
		return;
	}
	fh = (const struct az_hfi_frame_hdr *)rx_buf;
	off = (uint32_t)sizeof(*fh);

	for (uint32_t p = 0; p < fh->pkt_count && off + sizeof(struct az_hfi_pkt_hdr) <= rx_len; p++) {
		const struct az_hfi_pkt_hdr *ph = (const struct az_hfi_pkt_hdr *)(rx_buf + off);
		const uint8_t *pay = rx_buf + off + sizeof(*ph);
		uint32_t pay_len;

		if (ph->pkt_bytes < sizeof(*ph) || off + ph->pkt_bytes > rx_len) {
			break;
		}
		pay_len = ph->pkt_bytes - (uint32_t)sizeof(*ph);

		if ((ph->flags & (AZ_HFI_FF_SYS_ERR | AZ_HFI_FF_SESS_ERR)) != 0u ||
		    (ph->type > AZ_HFI_ERR_SESSION_BEGIN && ph->type <= AZ_HFI_ERR_SESSION_END)) {
			uint32_t p0 = 0u, p1 = 0u;
			if (pay_len >= 4u) {
				memcpy(&p0, pay, 4u);
			}
			if (pay_len >= 8u) {
				memcpy(&p1, pay + 4u, 4u);
			}
			ev->got_error = true;
			ev->err_code = ph->type;
			az_log("AdrenoZero-VPU: M2 HFI ERROR sid=%u type=%#x flags=%#x port=%u pkt_id=%u pay_len=%u p0=%#x p1=%#x\n",
			    fh->session_id, ph->type, ph->flags, ph->port, ph->pkt_id, pay_len, p0, p1);
		} else if (ph->type == AZ_HFI_CMD_OPEN) {
			ev->ack_open = true;
		} else if (ph->type == AZ_HFI_CMD_START) {
			if (ph->port == AZ_HFI_PORT_BITSTREAM) {
				ev->ack_start_ip = true;
			} else if (ph->port == AZ_HFI_PORT_RAW) {
				ev->ack_start_op = true;
			}
		} else if (ph->type == AZ_HFI_CMD_RESUME) {
			ev->ack_resume = true;
		} else if (ph->type == AZ_HFI_CMD_DRAIN) {
			ev->ack_drain = true;
		} else if (ph->type == AZ_HFI_CMD_STOP) {
			if (ph->port == AZ_HFI_PORT_BITSTREAM) {
				ev->ack_stop_ip = true;
			} else if (ph->port == AZ_HFI_PORT_RAW) {
				ev->ack_stop_op = true;
			}
		} else if (ph->type == AZ_HFI_CMD_CLOSE) {
			ev->ack_close = true;
		} else if (ph->type == AZ_HFI_CMD_SETTINGS_CHANGE) {
			ev->got_psc = true;
		} else if ((ph->flags & AZ_HFI_FF_INFO) != 0u) {
			/* 固件信息提示属性包不覆盖 PSC 订阅参数 */
		} else if (ph->type == AZ_HFI_PROP_BS_RESOLUTION && pay_len >= 4u) {
			memcpy(&ev->bs_res, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_CROP_OFFSETS && pay_len >= 8u) {
			memcpy(&ev->crop_lo, pay, 4u);
			memcpy(&ev->crop_hi, pay + 4u, 4u);
		} else if (ph->type == AZ_HFI_PROP_BIT_DEPTH && pay_len >= 4u) {
			memcpy(&ev->bit_depth, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_CODED_FRAMES && pay_len >= 4u) {
			memcpy(&ev->coded_frames, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_MIN_OUT_COUNT && pay_len >= 4u) {
			memcpy(&ev->fw_min_out, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_POC_TYPE && pay_len >= 4u) {
			memcpy(&ev->poc_type, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_COLOR_INFO && pay_len >= 4u) {
			memcpy(&ev->color_info, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_PROFILE && pay_len >= 4u) {
			memcpy(&ev->profile, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_LEVEL && pay_len >= 4u) {
			memcpy(&ev->level, pay, 4u);
		} else if (ph->type == AZ_HFI_CMD_BUFFER && pay_len >= sizeof(struct az_hfi_buf_desc)) {
			struct az_hfi_buf_desc bd;
			memcpy(&bd, pay, sizeof(bd));
			if (bd.type == AZ_HFI_BUF_RAW && bd.data_size > 0u) {
				ev->got_raw_done = true;
				ev->raw_index = bd.index;
				ev->raw_data_off = bd.data_offset;
				ev->raw_filled = bd.data_size;
				ev->raw_ts = bd.timestamp;
				ev->raw_flags = bd.flags;
			}
		}
		off += ph->pkt_bytes;
	}
}

static bool
az_hfi_wait_flag(struct az_m2_sess_events *ev, const bool *flag_ptr, uint32_t timeout_ms)
{
	static uint8_t rx_buf[2048];

	for (uint32_t t = 0; t < timeout_ms && !az_vpu_leaving; t++) {
		uint32_t intr = az_rd32(win_iris.va + AZ_WRAPPER_INTR_STATUS);
		if ((intr & (AZ_INTR_A2H_BIT | AZ_INTR_A2HWD_BIT)) != 0u) {
			az_wr32(win_iris.va + AZ_CPU_CS_A2HSOFTINTCLR, 1u);
			if ((intr & AZ_INTR_A2HWD_BIT) != 0u) {
				az_log("AdrenoZero-VPU: M2 WATCHDOG IRQ!\n");
				az_dump_sfr_reason();
				ev->got_error = true;
				return false;
			}
		}
		az_drain_dbg_queue();

		uint32_t got = 0u;
		while (az_hfi_ring_pop(AZ_Q_MSG, rx_buf, sizeof(rx_buf), &got)) {
			az_hfi_process_msg_frame(ev, rx_buf, got);
		}
		if (ev->got_error) {
			az_smmu_log_fault_if_any();
			az_dump_sfr_reason();
			return false;
		}
		if (*flag_ptr) {
			return true;
		}
		az_sleep_ms(1u);
	}
	return *flag_ptr;
}

static void az_vpu3_hw_and_ctrl_off(void);

static bool
az_vpu_m2_selftest(bool try_coherent)
{
	/* M2-A 临时工作池布局（映射至 IOVA 0x25900000，总计 10,944 KiB = 10.69 MiB，自检完立即全量释放） */
	/* 注：H.264 CABAC BIN 缓冲硬件最低下界按 1280x736 阈值计算为 5,652,480 B (0x564000)，此处给足 5,632 KiB */
	const uint64_t pool_iova_off = 0x00100000ULL;           /* 紧接 1 MiB UC_REGION */
	const uint32_t off_persist   = 0x00000000u;             /* 512 KiB (硬件下界 498,176 B) */
	const uint32_t sz_persist    = 0x00080000u;
	const uint32_t off_bin       = 0x00080000u;             /* 5632 KiB (硬件下界 5,652,480 B) */
	const uint32_t sz_bin        = 0x00580000u;
	const uint32_t off_comv      = 0x00600000u;             /* 1024 KiB (硬件下界 639,488 B) */
	const uint32_t sz_comv       = 0x00100000u;
	const uint32_t off_non_comv  = 0x00700000u;             /* 1024 KiB (硬件下界 434,176 B) */
	const uint32_t sz_non_comv   = 0x00100000u;
	const uint32_t off_line      = 0x00800000u;             /* 1024 KiB (硬件下界 424,704 B) */
	const uint32_t sz_line       = 0x00100000u;
	const uint32_t off_dpb       = 0x00900000u;             /* 6 * 256 KiB = 1536 KiB (硬件下界 32,768 B/帧) */
	const uint32_t sz_dpb_each   = 0x00040000u;
	const uint32_t max_dpb_cnt   = 6u;
	const uint32_t off_raw       = 0x00a80000u;             /* 2 * 64 KiB = 128 KiB (128x128 NV12 = 24,576 B) */
	const uint32_t sz_raw_each   = 0x00010000u;
	const uint32_t off_bs        = 0x00aa0000u;             /* 64 KiB */
	const uint32_t sz_bs         = 0x00010000u;
	const uint32_t pool_bytes    = 0x00ab0000u;             /* 10,944 KiB, 4KB 对齐 */

	const uint32_t sid = try_coherent ? 1u : 2u;
	const uint64_t test_ts = 0x1122334455667788ULL;
	vm_offset_t pool_va = 0;
	struct az_m2_sess_events ev;
	uint64_t t0_abs, dt_ns = 0;
	bool opened = false, ip_started = false, op_started = false, passed = false;

	az_vpu_dma_coherent = try_coherent;
	bzero(&ev, sizeof(ev));
	ev.session_id = sid;
	ev.bs_res = (192u << 16) | 192u;
	ev.bit_depth = (8u << 16) | 8u;
	ev.coded_frames = 1u;
	ev.fw_min_out = 4u;
	ev.color_info = AZ_HFI_COLOR_INFO_DEFAULT;
	ev.profile = 4u;
	ev.level = 15u;

	if (kmem_alloc(kernel_map, &pool_va, pool_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		az_log("AdrenoZero-VPU: M2-A FAIL: alloc %u KB decode pool failed\n", pool_bytes >> 10);
		return false;
	}
	if (!az_smmu_map_range(pool_va, pool_bytes, pool_iova_off)) {
		az_log("AdrenoZero-VPU: M2-A FAIL: SMMU map %u KB decode pool failed\n", pool_bytes >> 10);
		kmem_free(kernel_map, pool_va, pool_bytes);
		return false;
	}

	/* 预填 RAW 输出缓冲为 0x33 哨兵字节（coherent 自证模式故意不 dc civac，实测硬件 ACE-Lite 侦听！） */
	memset((void *)(pool_va + off_raw), 0x33, (size_t)sz_raw_each * 2u);
	memcpy((void *)(pool_va + off_bs), az_m2_test_h264_128x128, sizeof(az_m2_test_h264_128x128));
	az_dma_sync_for_dev(pool_va, pool_bytes);

	t0_abs = mach_absolute_time();

	/* 1. HFI_CMD_OPEN + HFI_PROP_CODEC (AVC) + HFI_PROP_DEC_DEFAULT_HEADER (0) */
	if (!az_hfi_send_sess_pkt(0u, AZ_HFI_CMD_OPEN, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
	    AZ_HFI_PAY_U32, AZ_HFI_PORT_NONE, &sid, 4u) ||
	    !az_hfi_wait_flag(&ev, &ev.ack_open, 500u)) {
		az_log("AdrenoZero-VPU: M2-A FAIL: HFI_CMD_OPEN timeout/err (%#x)\n", ev.err_code);
		goto cleanup;
	}
	opened = true;

	{
		uint32_t codec = AZ_HFI_CODEC_DEC_AVC;
		uint32_t def_hdr = 0u;
		uint32_t crop[2] = { 0u, 0u };
		uint32_t sub_psc[10] = {
			AZ_HFI_MODE_PSC,
			AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_PROP_BIT_DEPTH,
			AZ_HFI_PROP_CODED_FRAMES, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_PROP_POC_TYPE,
			AZ_HFI_PROP_PROFILE, AZ_HFI_PROP_LEVEL, AZ_HFI_PROP_COLOR_INFO
		};
		uint32_t sub_ip_prop[2] = { AZ_HFI_MODE_PROPERTY, AZ_HFI_PROP_NO_OUTPUT };
		uint32_t num_comv = 0u;
		uint32_t host_max_cnt = AZ_HFI_HOST_MAX_BUFS;
		uint32_t work_stage = AZ_HFI_STAGE_1;
		uint32_t work_pipe = AZ_HFI_PIPE_SM8550;
		uint32_t start_rap = 1u;

		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CODEC, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
		    AZ_HFI_PORT_NONE, &codec, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_DEC_DEFAULT_HDR, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &def_hdr, 4u);

		/* 设置输入侧初始属性（故意设为 192x192 触发真实 128x128 PSC）+ SM8550 必需会话资源属性 */
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &ev.bs_res, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_HF_NONE, AZ_HFI_PAY_64_PACKED,
		    AZ_HFI_PORT_BITSTREAM, crop, 8u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BIT_DEPTH, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &ev.bit_depth, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CODED_FRAMES, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &ev.coded_frames, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &ev.fw_min_out, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_POC_TYPE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &ev.poc_type, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PROFILE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
		    AZ_HFI_PORT_BITSTREAM, &ev.profile, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_LEVEL, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
		    AZ_HFI_PORT_BITSTREAM, &ev.level, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COLOR_INFO, AZ_HFI_HF_NONE, AZ_HFI_PAY_32_PACKED,
		    AZ_HFI_PORT_BITSTREAM, &ev.color_info, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_HOST_MAX_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &host_max_cnt, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_STAGE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_NONE, &work_stage, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PIPE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_NONE, &work_pipe, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_DEC_START_RAP, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &start_rap, 4u);

		/* 挂入 PERSIST + 输入内部缓冲 BIN/COMV/NON_COMV/LINE */
		(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_NONE, AZ_HFI_BUF_PERSIST, 0u,
		    AZ_IOVA_BASE + pool_iova_off + off_persist, sz_persist, 0u, 0ULL);
		(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_BIN, 0u,
		    AZ_IOVA_BASE + pool_iova_off + off_bin, sz_bin, 0u, 0ULL);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COMV_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &num_comv, 4u);
		(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_COMV, 0u,
		    AZ_IOVA_BASE + pool_iova_off + off_comv, sz_comv, 0u, 0ULL);
		(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_NON_COMV, 0u,
		    AZ_IOVA_BASE + pool_iova_off + off_non_comv, sz_non_comv, 0u, 0ULL);
		(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_LINE, 0u,
		    AZ_IOVA_BASE + pool_iova_off + off_line, sz_line, 0u, 0ULL);

		/* 订阅输入侧 PSC 与属性并 START(BITSTREAM) */
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_BITSTREAM, sub_psc, (uint32_t)sizeof(sub_psc));
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_BITSTREAM, sub_ip_prop, (uint32_t)sizeof(sub_ip_prop));
	}

	if (!az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_START, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
	    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u) ||
	    !az_hfi_wait_flag(&ev, &ev.ack_start_ip, 500u)) {
		az_log("AdrenoZero-VPU: M2-A FAIL: START(BITSTREAM) timeout/err (%#x)\n", ev.err_code);
		goto cleanup;
	}
	ip_started = true;

	/* 2. 推入 106 字节 128x128 H.264 Annex-B IDR 码流，等待固件 PSC 解析回报 */
	if (!az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_BITSTREAM, 0u,
	    AZ_IOVA_BASE + pool_iova_off + off_bs, sz_bs, (uint32_t)sizeof(az_m2_test_h264_128x128), test_ts) ||
	    !az_hfi_wait_flag(&ev, &ev.got_psc, 800u)) {
		volatile struct az_qtbl_hdr *qt = az_qtbl_ptr();
		__asm__ volatile ("dsb ishld" ::: "memory");
		az_log("AdrenoZero-VPU: M2-A FAIL: wait PSC timeout/err (%#x) ctrl=%#x cmd=%u/%u msg=%u/%u\n",
		    ev.err_code, az_rd32(win_iris.va + AZ_CPU_CS_CTRL_STATUS),
		    qt->q[AZ_Q_CMD].rd_word, qt->q[AZ_Q_CMD].wr_word,
		    qt->q[AZ_Q_MSG].rd_word, qt->q[AZ_Q_MSG].wr_word);
		az_smmu_log_fault_if_any();
		az_dump_sfr_reason();
		goto cleanup;
	}

	{
		uint32_t det_w = (ev.bs_res >> 16) & 0xffffu;
		uint32_t det_h = ev.bs_res & 0xffffu;
		uint32_t stride_y = (det_w + 127u) & ~127u;
		uint32_t scan_y = (det_h + 31u) & ~31u;
		uint32_t stride_uv = stride_y;
		uint32_t scan_uv = scan_y / 2u;
		uint32_t opb_en = 1u;
		uint32_t fmt_nv12 = AZ_HFI_FMT_NV12;
		uint32_t stride_packed[2] = { (stride_y << 16) | scan_y, (stride_uv << 16) | scan_uv };
		uint32_t crop_pair[2] = { ev.crop_lo, ev.crop_hi };
		uint32_t sub_op_psc[10] = {
			AZ_HFI_MODE_PSC,
			AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_PROP_BIT_DEPTH,
			AZ_HFI_PROP_CODED_FRAMES, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_PROP_POC_TYPE,
			AZ_HFI_PROP_PROFILE, AZ_HFI_PROP_LEVEL, AZ_HFI_PROP_COLOR_INFO
		};
		uint32_t sub_op_prop[3] = { AZ_HFI_MODE_PROPERTY, AZ_HFI_PROP_PICTURE_TYPE, AZ_HFI_PROP_CABAC_SESSION };
		uint32_t dpb_cnt = (ev.fw_min_out > 0u && ev.fw_min_out <= max_dpb_cnt) ? ev.fw_min_out : 4u;
		uint32_t raw_need = stride_y * scan_y + stride_uv * scan_uv;

		az_log("AdrenoZero-VPU: M2-A PSC OK: detected %ux%u (stride=%ux%u, min_out=%u, prof=%u, lvl=%u)\n",
		    det_w, det_h, stride_y, scan_y, ev.fw_min_out, ev.profile, ev.level);

		if (det_w != 128u || det_h != 128u || raw_need > sz_raw_each) {
			az_log("AdrenoZero-VPU: M2-A FAIL: unexpected PSC dims %ux%u (raw_need=%u)\n",
			    det_w, det_h, raw_need);
			goto cleanup;
		}

		/* 3. 配置输出侧线性 NV12 + OPB + 重设 STAGE/PIPE -> RESUME(DRC) -> OPSC 订阅回写 -> START(RAW) */
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_OPB_ENABLE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &opb_en, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COLOR_FORMAT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
		    AZ_HFI_PORT_RAW, &fmt_nv12, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_LINEAR_STRIDE, AZ_HFI_HF_NONE, AZ_HFI_PAY_64_PACKED,
		    AZ_HFI_PORT_RAW, stride_packed, 8u);

		{
			uint32_t work_stage = AZ_HFI_STAGE_1;
			uint32_t work_pipe = AZ_HFI_PIPE_SM8550;
			uint32_t resume_arg = AZ_HFI_CMD_SETTINGS_CHANGE;

			(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_STAGE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
			    AZ_HFI_PORT_NONE, &work_stage, 4u);
			(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PIPE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
			    AZ_HFI_PORT_NONE, &work_pipe, 4u);
			if (!az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_RESUME, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
			    AZ_HFI_PAY_U32, AZ_HFI_PORT_BITSTREAM, &resume_arg, 4u) ||
			    !az_hfi_wait_flag(&ev, &ev.ack_resume, 500u)) {
				az_log("AdrenoZero-VPU: M2-A FAIL: RESUME(DRC) timeout/err (%#x)\n", ev.err_code);
				goto cleanup;
			}
		}

		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_RAW, sub_op_psc, (uint32_t)sizeof(sub_op_psc));
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &ev.bs_res, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_HF_NONE, AZ_HFI_PAY_64_PACKED,
		    AZ_HFI_PORT_RAW, crop_pair, 8u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BIT_DEPTH, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &ev.bit_depth, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CODED_FRAMES, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &ev.coded_frames, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &ev.fw_min_out, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_POC_TYPE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &ev.poc_type, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PROFILE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &ev.profile, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_LEVEL, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &ev.level, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COLOR_INFO, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &ev.color_info, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_RAW, sub_op_prop, (uint32_t)sizeof(sub_op_prop));

		if (!az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_START, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_NONE, AZ_HFI_PORT_RAW, NULL, 0u) ||
		    !az_hfi_wait_flag(&ev, &ev.ack_start_op, 500u)) {
			az_log("AdrenoZero-VPU: M2-A FAIL: START(RAW) timeout/err (%#x)\n", ev.err_code);
			goto cleanup;
		}
		op_started = true;

		/* 4. 挂入 UBWC DPB 参考帧 + 线性 NV12 RAW 输出帧 -> DRAIN 冲出首帧 IDR */
		for (uint32_t i = 0; i < dpb_cnt; i++) {
			(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_RAW, AZ_HFI_BUF_DPB, i,
			    AZ_IOVA_BASE + pool_iova_off + off_dpb + i * sz_dpb_each, sz_dpb_each, 0u, 0ULL);
		}
		for (uint32_t i = 0; i < 2u; i++) {
			(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_RAW, AZ_HFI_BUF_RAW, i,
			    AZ_IOVA_BASE + pool_iova_off + off_raw + i * sz_raw_each, raw_need, 0u, 0ULL);
		}

		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_DRAIN,
		    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
		    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u);

		/* 5. 等待 SM8550 Iris v3 吐出硬件解码完成的线性 NV12 帧并逐像素校验！ */
		if (!az_hfi_wait_flag(&ev, &ev.got_raw_done, 1000u)) {
			az_log("AdrenoZero-VPU: M2-A FAIL: timeout waiting decoded NV12 frame (err=%#x drain=%d)\n",
			    ev.err_code, (int)ev.ack_drain);
			az_smmu_log_fault_if_any();
			az_dump_sfr_reason();
			goto cleanup;
		}

		absolutetime_to_nanoseconds(mach_absolute_time() - t0_abs, &dt_ns);
		if (ev.raw_index < 2u && ev.raw_filled >= 24576u) {
			vm_offset_t raw_va = pool_va + off_raw + (size_t)ev.raw_index * sz_raw_each + ev.raw_data_off;
			const uint8_t *y_ptr;
			const uint8_t *uv_ptr;
			uint32_t y_exact = 0u, uv_exact = 0u;

			az_dma_sync_for_cpu(raw_va, raw_need);
			y_ptr = (const uint8_t *)raw_va;
			uv_ptr = (const uint8_t *)(raw_va + (size_t)stride_y * scan_y);

			for (uint32_t i = 0; i < 128u * 128u; i++) {
				if (y_ptr[i] == 0xd2u) {
					y_exact++;
				}
			}
			for (uint32_t i = 0; i < 64u * 64u; i++) {
				if (uv_ptr[i * 2u] == 0x5au && uv_ptr[i * 2u + 1u] == 0xa5u) {
					uv_exact++;
				}
			}

			passed = (y_exact == 128u * 128u && uv_exact == 64u * 64u && ev.raw_ts == test_ts);
			az_log("AdrenoZero-VPU: M2-A SELFTEST %s! 128x128 NV12 idx=%u filled=%u B "
			    "Y=0x%02x(%u/16384) U=0x%02x V=0x%02x(%u/4096) ts=%#llx flags=%#x coh=%d elapsed=%llu us\n",
			    passed ? "PASS" : "MISMATCH",
			    ev.raw_index, ev.raw_filled, y_ptr[0], y_exact,
			    uv_ptr[0], uv_ptr[1], uv_exact,
			    (unsigned long long)ev.raw_ts, ev.raw_flags, (int)az_vpu_dma_coherent,
			    (unsigned long long)(dt_ns / 1000ULL));
		} else {
			az_log("AdrenoZero-VPU: M2-A FAIL: invalid RAW desc idx=%u filled=%u\n",
			    ev.raw_index, ev.raw_filled);
		}
	}

cleanup:
	/* 优雅关闭会话并全量释放临时内存，零泄漏（清除先前错误标志确保 CLOSE ACK 正常回执） */
	ev.got_error = false;
	if (ip_started) {
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_STOP,
		    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
		    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u);
		(void)az_hfi_wait_flag(&ev, &ev.ack_stop_ip, 300u);
	}
	if (op_started) {
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_STOP,
		    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
		    AZ_HFI_PAY_NONE, AZ_HFI_PORT_RAW, NULL, 0u);
		(void)az_hfi_wait_flag(&ev, &ev.ack_stop_op, 300u);
	}
	if (opened) {
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_CLOSE,
		    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
		    AZ_HFI_PAY_NONE, AZ_HFI_PORT_NONE, NULL, 0u);
		(void)az_hfi_wait_flag(&ev, &ev.ack_close, 300u);
	}
	az_smmu_unmap_range(pool_bytes, pool_iova_off);
	kmem_free(kernel_map, pool_va, pool_bytes);
	return passed;
}

/* ---- 硬件安全下电与热休眠/热唤醒序列（支持空闲 0 mW 深度折叠与关机单核 <=30ms quiesce） -------- */

static void
az_vpu3_hw_and_ctrl_off(void)
{
	/* 1. VPU3 硬件核心安全断链复位 */
	if (az_gdsc_mvs0_on && win_iris.va != 0) {
		if (az_rd32(win_iris.va + AZ_WRAPPER_CORE_PWR_STS) != 0u) {
			az_wr32(win_iris.va + AZ_WRAPPER_CORE_CLK_CFG, 0u);
			for (uint32_t i = 0; i < 6u; i++) {
				(void)az_poll_reg32(win_iris.va + AZ_VCODEC_SS_IDLE_STATUSN + 4u * i,
				    0x1fffffu, 0x1fffffu, 20u, 50u);
			}
			az_wr32(win_iris.va + AZ_AON_MVP_NOC_RESET_REQ, AZ_VIDEO_NOC_RESET_MASK);
			(void)az_poll_reg32(win_iris.va + AZ_AON_MVP_NOC_RESET_ACK,
			    AZ_VIDEO_NOC_RESET_MASK, AZ_VIDEO_NOC_RESET_MASK, 20u, 100u);
			az_wr32(win_iris.va + AZ_AON_MVP_NOC_RESET_REQ, 0u);
			(void)az_poll_reg32(win_iris.va + AZ_AON_MVP_NOC_RESET_ACK,
			    AZ_VIDEO_NOC_RESET_MASK, 0u, 20u, 100u);

			az_wr32(win_iris.va + AZ_CPU_CS_AHB_BRIDGE_RESET, 0x3u);
			az_wr32(win_iris.va + AZ_CPU_CS_AHB_BRIDGE_RESET, 0x2u);
			az_wr32(win_iris.va + AZ_CPU_CS_AHB_BRIDGE_RESET, 0x0u);
		}
	}
	az_clocks_hw_off();

	/* 2. VPU3 控制器安全断链复位 */
	if (az_gdsc_mvs0c_on && win_iris.va != 0) {
		az_wr32(win_iris.va + AZ_CPU_CS_X2RPMH, 0x3u);
		az_wr32(win_iris.va + AZ_AON_MVP_NOC_LPI_CTL, 1u);
		(void)az_poll_reg32(win_iris.va + AZ_AON_MVP_NOC_LPI_STS, 1u, 1u, 50u, 40u);
		az_wr32(win_iris.va + AZ_WRAPPER_CPU_NOC_LPI_CTL, 1u);
		(void)az_poll_reg32(win_iris.va + AZ_WRAPPER_CPU_NOC_LPI_STS, 1u, 1u, 50u, 40u);
		az_wr32(win_iris.va + AZ_WRAPPER_DBG_BRIDGE_LPI_CTL, 0u);
		(void)az_poll_reg32(win_iris.va + AZ_WRAPPER_DBG_BRIDGE_LPI_STS, ~0u, 0u, 50u, 40u);
		az_wr32(win_iris.va + AZ_WRAPPER_TZ_CTL_AXI_CLK_CFG, 0x3u);
		az_wr32(win_iris.va + AZ_WRAPPER_TZ_QNS4PDXFIFO_RST, 1u);
		az_wr32(win_iris.va + AZ_WRAPPER_TZ_QNS4PDXFIFO_RST, 0u);
		az_wr32(win_iris.va + AZ_WRAPPER_TZ_CTL_AXI_CLK_CFG, 0u);
	}
	az_clocks_ctrl_off();
	az_ctrl_booted = false;
}

static void
az_vpu_suspend_locked(void)
{
	uint8_t pc_buf[96];
	struct az_hfi_frame_hdr *fh = (struct az_hfi_frame_hdr *)pc_buf;
	uint64_t ans = 0;
	int32_t sret;
	bool pc_ok = false, wfi_ok = false;

	if (!az_hfi_ready || az_vpu_power_collapsed || !az_pas_active || win_iris.va == 0 || az_uc_va == 0) {
		return;
	}
	/* 断电 MVS0C 前必须先屏蔽 GIC INTID 206，杜绝折叠过程或断电态误触发中断 */
	az_vpu_irq_disable();
	az_hfi_frame_begin(pc_buf, 0u);
	az_hfi_frame_append_u32(pc_buf, sizeof(pc_buf), AZ_HFI_CMD_POWER_COLLAPSE, AZ_HFI_HF_NONE, false, 0u);
	if (az_hfi_ring_push_cmd(pc_buf, fh->total_bytes)) {
		pc_ok = az_poll_reg32(win_iris.va + AZ_CPU_CS_CTRL_STATUS, AZ_CTRL_PC_READY, AZ_CTRL_PC_READY, 100u, 30u);
		wfi_ok = az_poll_reg32(win_iris.va + AZ_WRAPPER_TZ_CPU_STATUS, 1u, 1u, 100u, 20u);
	}
	az_hfi_ready = false;

	/* 若固件已入 PC_READY+WFI 则走标准远程挂起；否则先请 TZ PAS 9 SHUTDOWN 隔离远端核，绝不带活 DMA 裸切 GDSC */
	if (pc_ok && wfi_ok) {
		sret = az_scm_invoke(AZ_SCM_SET_REMOTE_STATE, AZ_SCM_ARGINFO_2VAL, 0ULL, 0ULL, 0ULL, 0ULL, &ans);
		az_vpu3_hw_and_ctrl_off();
		az_vpu_power_collapsed = true;
		az_log("AdrenoZero-VPU: idle-suspend OK (pc_ready=%d wfi=%d tz_remote0=%d/%#llx gdsc_off=1)\n",
		    (int)pc_ok, (int)wfi_ok, sret, (unsigned long long)ans);
	} else {
		sret = az_scm_invoke(AZ_SCM_PAS_SHUTDOWN, AZ_SCM_ARGINFO_1VAL, AZ_PAS_VIDEO_ID, 0ULL, 0ULL, 0ULL, &ans);
		az_pas_active = false;
		az_vpu3_hw_and_ctrl_off();
		az_vpu_power_collapsed = true;
		az_log("AdrenoZero-VPU: idle-suspend PAS-fallback OK (pc_ready=%d wfi=%d pas_sd=%d/%#llx gdsc_off=1)\n",
		    (int)pc_ok, (int)wfi_ok, sret, (unsigned long long)ans);
	}
}

static bool
az_vpu_resume_locked(void)
{
	uint64_t ans = 0;
	int32_t sret;
	uint64_t t0 = mach_absolute_time(), dt_ns = 0;

	if (az_hfi_ready && !az_vpu_power_collapsed) {
		return true;
	}
	if (!az_pas_active || !az_smmu_bound || win_iris.va == 0 || az_uc_va == 0) {
		return false;
	}

	/* 路径 A：标准 SM8550 热唤醒（重开时钟/GDSC -> SCM_SET_REMOTE_STATE(1) -> 重建环队 -> Xtensa + HFI） */
	if (az_clocks_and_power_up()) {
		sret = az_scm_invoke(AZ_SCM_SET_REMOTE_STATE, AZ_SCM_ARGINFO_2VAL, 1ULL, 0ULL, 0ULL, 0ULL, &ans);
		if (sret == 0 && ans == 0) {
			az_hfi_queues_setup();
			if (az_vpu3_boot_xtensa() && az_hfi_sys_init_handshake()) {
				az_vpu_power_collapsed = false;
				if (az_smmu_tlb_dirty) {
					az_smmu_tlb_flush_cb();
				}
				az_vpu_irq_enable();
				absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dt_ns);
				az_log("AdrenoZero-VPU: hot-resume OK (tz_remote1=0, elapsed=%llu us)\n",
				    (unsigned long long)(dt_ns / 1000ULL));
				return true;
			}
		} else {
			az_log("AdrenoZero-VPU: hot-resume tz_remote1=%d ans=%#llx, falling back to cold PAS 9 reload\n",
			    sret, (unsigned long long)ans);
		}
		az_vpu3_hw_and_ctrl_off();
	}

	/* 路径 B：终极安全冷恢复兜底（PAS 9 SHUTDOWN -> 重载 0x9bb00000 鉴权拉起，绝不卡死二次开视频） */
	if (az_pas_active) {
		(void)az_scm_invoke(AZ_SCM_PAS_SHUTDOWN, AZ_SCM_ARGINFO_1VAL, AZ_PAS_VIDEO_ID, 0, 0, 0, &ans);
		az_pas_active = false;
	}
	{
		struct az_vpu_fw_blob fw;
		bool ok = false;

		if (az_fw_load_and_parse(&fw)) {
			if (az_clocks_and_power_up()) {
				az_hfi_queues_setup();
				if (az_fw_write_reserved_ram(&fw) && az_pas_auth_and_start(&fw) &&
				    az_vpu3_boot_xtensa() && az_hfi_sys_init_handshake()) {
					az_vpu_power_collapsed = false;
					if (az_smmu_tlb_dirty) {
						az_smmu_tlb_flush_cb();
					}
					az_vpu_irq_enable();
					ok = true;
				} else {
					az_vpu3_hw_and_ctrl_off();
				}
			}
			az_fw_release(&fw);
		}
		if (ok) {
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dt_ns);
			az_log("AdrenoZero-VPU: cold-resume recovery OK (elapsed=%llu us)\n",
			    (unsigned long long)(dt_ns / 1000ULL));
			return true;
		}
	}
	az_log("AdrenoZero-VPU: resume FAIL\n");
	return false;
}

static void
az_vpu3_power_down_all(void)
{
	uint64_t ans = 0;

	/* 0. 先屏蔽并摘除 GIC INTID 206，绝不在断电/关机路径留任何悬空硬中断 */
	az_vpu_irq_detach_all();

	/* 1. 若 HFI 已握手且尚未进入空闲折叠态，限时 <=5ms 请求固件进入低功耗 WFI 态 */
	if (az_hfi_ready && !az_vpu_power_collapsed && win_iris.va != 0 && az_uc_va != 0) {
		uint8_t pc_buf[96];
		struct az_hfi_frame_hdr *fh = (struct az_hfi_frame_hdr *)pc_buf;

		az_hfi_frame_begin(pc_buf, 0u);
		az_hfi_frame_append_u32(pc_buf, sizeof(pc_buf), AZ_HFI_CMD_POWER_COLLAPSE,
		    AZ_HFI_HF_NONE, false, 0u);
		(void)az_hfi_ring_push_cmd(pc_buf, fh->total_bytes);
		(void)az_poll_reg32(win_iris.va + AZ_CPU_CS_CTRL_STATUS, AZ_CTRL_PC_READY, AZ_CTRL_PC_READY, 100u, 30u);
		(void)az_poll_reg32(win_iris.va + AZ_WRAPPER_TZ_CPU_STATUS, 1u, 1u, 100u, 20u);
	}
	az_hfi_ready = false;
	az_vpu_power_collapsed = false;

	/* 2. 安全断链关闭硬件核心与控制器（若此前已深度折叠，gdsc 标志已为 false 自动跳过） */
	az_vpu3_hw_and_ctrl_off();

	/* 3. 通知 TrustZone 彻底关停 PAS 9 */
	if (az_pas_active) {
		int32_t ret = az_scm_invoke(AZ_SCM_PAS_SHUTDOWN, AZ_SCM_ARGINFO_1VAL,
		    AZ_PAS_VIDEO_ID, 0ULL, 0ULL, 0ULL, &ans);
		az_pas_active = false;
		az_log("AdrenoZero-VPU: PAS 9 SHUTDOWN ret=%d ans=%#llx\n", ret, (unsigned long long)ans);
	}

	/* 4. 解绑我们独占的 SMMU SMR 槽与 CB（绝不触碰共用 RPMh 电源轨） */
	az_smmu_unbind();
}

/* ---- M2-B 里程碑：生产级多会话硬件解码引擎与 0666 /dev/hakios-vdec 克隆字符设备 -------------------- */

#define AZ_ALIGN_UP(v, a)               (((uint32_t)(v) + ((uint32_t)(a) - 1u)) & ~((uint32_t)(a) - 1u))
#define AZ_DIV_UP(v, d)                 (((uint32_t)(v) + ((uint32_t)(d) - 1u)) / (uint32_t)(d))

/*
 * 动态 2 MiB 粒度 SMMU IOVA 池（覆盖 [0x01000000, 0x80000000) = 2032 MiB = 1016 * 2 MiB）：
 *   - 严格守在 2 GiB SMMU 池 (AZ_SMMU_IOVA_POOL_BYTES = 0x80000000) 边界内，零越界、零浪费；
 *   - 8 路 1080p (~114~132 MiB/路) 合计仅 ~912~1056 MiB << 2032 MiB，8 路 1440p (~192~218 MiB/路) <= 1744 MiB；
 *   - 同时无损保留单路真 4K-DCI HEVC (~492 MiB/路，支持 4 路真 4K 或 2 路 4K + 6 路 1080p 混合并发)；
 *   - 物理内存全部 <=16 MiB 分块按需分配，热保留池不足时自动按 LRU 驱逐腾挪连续 IOVA。
 */
#define AZ_VDEC_IOVA_START_OFF          0x01000000ULL   /* 保留前 16 MiB 给 UC_REGION 与开机 M2 自检 */
#define AZ_VDEC_IOVA_BLK_BYTES          (2ULL * 1024ULL * 1024ULL)
#define AZ_VDEC_IOVA_BLK_COUNT          1016u           /* (2048 - 16) / 2 = 1016 块 <= 16 * 64 */
#define AZ_VDEC_IOVA_BMP_WORDS          16u
#define AZ_VDEC_SLOT_IN_CAP             0x0dc00000u     /* 单会话输入区上限 220 MiB (覆盖真 4K H.264/HEVC) */
#define AZ_VDEC_SLOT_OUT_CAP            AZ_VDEC_OUT_CAP_8BIT  /* 8-bit 单会话输出区上限 284 MiB (零改动) */
#define AZ_VDEC_SLOT_OUT_CAP_10BIT      AZ_VDEC_OUT_CAP_10BIT /* 10-bit 4K Main10 上限 416 MiB (TP10_UBWC DPB + P010 RAW) */

#define AZ_VDEC_BS_SLOTS                4u
#define AZ_VDEC_MAX_RAW_SLOTS           12u
#define AZ_VDEC_MAX_DPB_SLOTS           16u
#define AZ_VDEC_TAG_SLOTS               64u
#define AZ_VDEC_DONE_SLOTS              32u
#define AZ_VDEC_MAX_SEGS                16u
#define AZ_VDEC_SEG_MAX_BYTES           (16u * 1024u * 1024u)   /* 单次 kmem_alloc 严格 <= 16 MiB，防 kernel_map 碎片 */
#define AZ_HFI_BUF_FW_LAST              0x10000000u             /* HFI_BUF_FW_FLAG_LAST */

/* 会话内存池热缓存与休眠门限（专杀抖音连切视频 90MB 分配风暴与间隙反复断电重启） */
#define AZ_VDEC_KEPT_MAX_SLOTS          2u                      /* 最多同时热保留 2 个空闲会话槽（<=190 MiB 上限） */
#define AZ_VDEC_KEPT_MAX_PIXELS         (2048ULL * 1152ULL)     /* 覆盖 1920x1080 / 1080x2040，4K 巨池关闭即归还 */
#define AZ_VDEC_KEPT_TTL_MS             5000ULL                 /* 5 秒空闲自动回收，零长期内存滞留 */
#define AZ_VDEC_IDLE_SUSPEND_MS         2000ULL                 /* 2 秒无活跃会话再深度折叠，消除划屏间隙反复重启 */

/* 分块独立 kmem_alloc 拼接至连续 SMMU IOVA 空间的通用缓冲描述 */
struct az_vdec_segbuf {
	vm_offset_t va[AZ_VDEC_MAX_SEGS];
	uint32_t    len[AZ_VDEC_MAX_SEGS];
	uint32_t    n_segs;
	uint32_t    total_bytes;
	uint64_t    iova_off;
};

struct az_vdec_chunk {
	vm_offset_t va;
	uint32_t    bytes;
	uint64_t    iova_off;
};

/* 用于锁外分配/释放与热池摘取的独立值快照（单组合计 ~1.8 KiB，内核栈安全） */
struct az_vdec_in_pool {
	bool                  ready;
	uint32_t              codec;
	uint32_t              alloc_w;
	uint32_t              alloc_h;
	struct az_vdec_segbuf buf_persist;
	struct az_vdec_segbuf buf_bin;
	struct az_vdec_segbuf buf_comv;
	struct az_vdec_segbuf buf_non_comv;
	struct az_vdec_segbuf buf_line;
	struct az_vdec_chunk  buf_bs[AZ_VDEC_BS_SLOTS];
	uint32_t              sz_persist;
	uint32_t              sz_bin;
	uint32_t              sz_comv;
	uint32_t              sz_non_comv;
	uint32_t              sz_line;
	uint32_t              sz_bs_each;
	uint32_t              iova_blk_start;
	uint32_t              iova_blk_cnt;
};

struct az_vdec_out_pool {
	bool                  ready;
	bool                  is_10bit;
	uint32_t              alloc_w;
	uint32_t              alloc_h;
	struct az_vdec_segbuf buf_dpb[AZ_VDEC_MAX_DPB_SLOTS];
	struct az_vdec_segbuf buf_raw[AZ_VDEC_MAX_RAW_SLOTS];
	uint32_t              sz_dpb_each;
	uint32_t              dpb_alloc_cnt;
	uint32_t              sz_raw_each;
	uint32_t              raw_alloc_cnt;
	uint32_t              iova_blk_start;
	uint32_t              iova_blk_cnt;
};

/* 锁外释放/冷分配暂存对 (~7.2 KiB)：严禁放进 16 KiB XNU 内核栈，一律堆分配或单线程静态 BSS */
struct az_vdec_pool_reap {
	struct az_vdec_in_pool  in;
	struct az_vdec_out_pool out;
};

static struct az_vdec_pool_reap az_vdec_rx_reap_buf;
static struct az_vdec_pool_reap az_vdec_close_fallback_buf;
static bool                     az_vdec_close_fallback_busy;

struct az_vdec_tag_entry {
	uint64_t cookie;
	int64_t  pts_us;
	uint64_t user_tag;
};

#define AZ_VDEC_ZC_FREE                 0u
#define AZ_VDEC_ZC_HW                   1u
#define AZ_VDEC_ZC_USER                 2u

struct az_vdec_zc_slot {
	uint32_t sid;
	uint32_t state;
	uint64_t iova_off;
	uint8_t *kva;
	void    *handle;
};

struct az_vdec_done_frame {
	uint32_t raw_idx;
	uint8_t  zc_slot; /* 0 = kernel buf_raw, 1..zc_cnt = zc_pool[zc_slot - 1] */
	uint32_t data_off;
	uint32_t data_size;
	uint32_t width;
	uint32_t height;
	uint32_t crop_x;
	uint32_t crop_y;
	uint32_t crop_w;
	uint32_t crop_h;
	uint32_t y_stride;
	uint32_t scan_y;
	uint32_t color_range;
	bool     is_10bit;
	int64_t  pts_us;
	uint64_t user_tag;
};

struct az_vdec_session {
	uint32_t slot;
	bool     fd_open;
	bool     sess_active;
	bool     ip_started;
	bool     op_started;
	bool     psc_pending;
	bool     draining;
	bool     got_eos;
	bool     got_error;
	uint32_t err_code;

	/* HFI 会话与同步 ACK 标志 */
	uint32_t hfi_sid;
	bool     ack_open;
	bool     ack_start_ip;
	bool     ack_start_op;
	bool     ack_resume;
	bool     ack_drain;
	bool     ack_stop_ip;
	bool     ack_stop_op;
	bool     ack_close;

	/* 编解码器与当前有效视频参数 */
	uint32_t codec;                 /* HAKIOS_VDEC_CODEC_H264 / HEVC */
	bool     decode_order;          /* true = 启用 HFI_PROP_DECODE_ORDER_OUTPUT 立即出帧 */
	bool     allow_10bit;           /* true = 允许 HEVC Main10 10-bit -> 线性 P010 硬解 */
	bool     stream_is_10bit;       /* 当前 PSC 检测结果是否为 10-bit P010 */
	uint32_t info_log_cnt;
	uint32_t cfg_w;
	uint32_t cfg_h;
	uint32_t det_w;
	uint32_t det_h;
	uint32_t crop_x;
	uint32_t crop_y;
	uint32_t crop_w;
	uint32_t crop_h;
	uint32_t y_stride;
	uint32_t scan_y;
	uint32_t color_range;

	/* 固件 PSC 回传属性快照 */
	uint32_t bs_res;
	uint32_t crop_lo;
	uint32_t crop_hi;
	uint32_t bit_depth;
	uint32_t coded_frames;
	uint32_t fw_min_out;
	uint32_t poc_type;
	uint32_t color_info;
	uint32_t profile;
	uint32_t level;
	uint32_t tier;

	/* 首帧前自动前置拼接的 Annex-B CSD (SPS/PPS/VPS) */
	uint8_t *csd_buf;
	uint32_t csd_len;
	bool     csd_sent;

	/* 输入区分块共享缓冲（每块 <=16 MiB 锁外独立 kmem_alloc，SMMU 合并单次 TLB 刷，<=1080p 热保留 5s） */
	bool                  in_ready;
	uint32_t              in_codec;
	uint32_t              in_alloc_w;
	uint32_t              in_alloc_h;
	struct az_vdec_segbuf buf_persist;
	struct az_vdec_segbuf buf_bin;
	struct az_vdec_segbuf buf_comv;
	struct az_vdec_segbuf buf_non_comv;
	struct az_vdec_segbuf buf_line;
	struct az_vdec_chunk  buf_bs[AZ_VDEC_BS_SLOTS];
	uint32_t              sz_persist;
	uint32_t              sz_bin;
	uint32_t              sz_comv;
	uint32_t              sz_non_comv;
	uint32_t              sz_line;
	uint32_t              sz_bs_each;
	uint32_t              in_iova_blk_start;
	uint32_t              in_iova_blk_cnt;
	uint32_t              bs_free_mask;
	uint32_t              bs_inflight;

	/* 输出区分块共享缓冲（每段 <=16 MiB 经 SMMU 拼连续 IOVA，覆盖 4K P010 23.9 MiB 零碎片） */
	bool                  out_ready;
	bool                  out_is_10bit;
	uint32_t              out_alloc_w;
	uint32_t              out_alloc_h;
	struct az_vdec_segbuf buf_dpb[AZ_VDEC_MAX_DPB_SLOTS];
	struct az_vdec_segbuf buf_raw[AZ_VDEC_MAX_RAW_SLOTS];
	uint32_t              sz_dpb_each;
	uint32_t              dpb_alloc_cnt;
	uint32_t              dpb_cnt;
	uint32_t              sz_raw_each;
	uint32_t              raw_alloc_cnt;
	uint32_t              raw_cnt;
	uint32_t              raw_need;
	uint32_t              out_iova_blk_start;
	uint32_t              out_iova_blk_cnt;
	uint32_t              copyout_inflight;
	uint32_t              reset_gen;

	/* 热池保留状态与锁外分配并发门闩 */
	bool                  pool_kept;
	uint64_t              kept_since;
	bool                  open_in_progress;
	bool                  psc_in_progress;

	/* 64 槽 cookie -> (pts_us, user_tag) 硬件原生 B 帧重排映射表 */
	uint64_t cookie_seq;
	struct az_vdec_tag_entry tags[AZ_VDEC_TAG_SLOTS];

	/* 已解码待取出的线性 NV12 帧环队 */
	struct az_vdec_done_frame done_q[AZ_VDEC_DONE_SLOTS];
	uint32_t done_head;
	uint32_t done_tail;
	uint32_t done_count;

	/* 统计计数 */
	uint64_t frames_submitted;
	uint64_t frames_dequeued;
	uint64_t bs_done_cnt;
	uint64_t raw_rx_cnt;
	uint64_t copy_total_ns;
	uint64_t ios_fast_frames;
	uint64_t raw_zc_frames;
	/* r883 Tier 3: dedicated SMMU-mapped MiniIOSurface pool for 0-copy VPU DMA */
	bool                  zc_bound;
	uint32_t              zc_cnt;
	uint32_t              zc_sz_each;
	uint32_t              zc_iova_blk_start;
	uint32_t              zc_iova_blk_cnt;
	uint32_t              zc_stride;
	uint32_t              zc_scan_y;
	struct az_vdec_zc_slot zc_pool[HAKIOS_VDEC_MAX_ZC_SURFACES];
	uint8_t               raw_zc_slot[AZ_VDEC_MAX_RAW_SLOTS]; /* 0 = kernel buf_raw, 1..zc_cnt = ZC slot */
	int      wait_ev;
};

static LCK_GRP_DECLARE(az_vdec_lck_grp, "adrenozero-vpu");
static LCK_MTX_DECLARE(az_vdec_mtx, &az_vdec_lck_grp);

static struct az_vdec_session az_sessions[HAKIOS_VDEC_MAX_SESSIONS];
static uint32_t az_vdec_active_cnt = 0u;
static uint32_t az_vdec_clone_rr = 0u;
static uint32_t az_vdec_sid_gen = 16u;
static bool     az_vdec_cdev_ready = false;
static uint32_t az_vdec_in_pool_hits = 0u;
static uint32_t az_vdec_out_pool_hits = 0u;
static uint64_t az_vdec_iova_bmp[AZ_VDEC_IOVA_BMP_WORDS];
static uint32_t az_vdec_iova_used_blks = 0u;

static inline uint32_t
az_vdec_bytes_to_iova_blks(uint64_t bytes)
{
	if (bytes == 0ULL) {
		return 0u;
	}
	return (uint32_t)((bytes + AZ_VDEC_IOVA_BLK_BYTES - 1ULL) / AZ_VDEC_IOVA_BLK_BYTES);
}

static inline uint64_t
az_vdec_iova_blk_to_off(uint32_t blk_start)
{
	return AZ_VDEC_IOVA_START_OFF + (uint64_t)blk_start * AZ_VDEC_IOVA_BLK_BYTES;
}

static bool
az_vdec_iova_alloc_locked(uint64_t bytes, uint32_t *blk_start_out, uint32_t *blk_cnt_out)
{
	uint32_t need = az_vdec_bytes_to_iova_blks(bytes);
	uint32_t run = 0u;
	uint32_t start = 0u;

	if (need == 0u || need > AZ_VDEC_IOVA_BLK_COUNT) {
		return false;
	}
	for (uint32_t b = 0u; b < AZ_VDEC_IOVA_BLK_COUNT; b++) {
		if ((az_vdec_iova_bmp[b >> 6] & (1ULL << (b & 63u))) == 0ULL) {
			if (run == 0u) {
				start = b;
			}
			run++;
			if (run == need) {
				for (uint32_t k = start; k < start + need; k++) {
					az_vdec_iova_bmp[k >> 6] |= (1ULL << (k & 63u));
				}
				az_vdec_iova_used_blks += need;
				*blk_start_out = start;
				*blk_cnt_out = need;
				return true;
			}
		} else {
			run = 0u;
		}
	}
	return false;
}

static void
az_vdec_iova_free_locked(uint32_t blk_start, uint32_t blk_cnt)
{
	if (blk_cnt == 0u || blk_start >= AZ_VDEC_IOVA_BLK_COUNT) {
		return;
	}
	uint32_t end = blk_start + blk_cnt;
	if (end > AZ_VDEC_IOVA_BLK_COUNT) {
		end = AZ_VDEC_IOVA_BLK_COUNT;
	}
	for (uint32_t k = blk_start; k < end; k++) {
		uint64_t bit = 1ULL << (k & 63u);
		if ((az_vdec_iova_bmp[k >> 6] & bit) != 0ULL) {
			az_vdec_iova_bmp[k >> 6] &= ~bit;
			if (az_vdec_iova_used_blks > 0u) {
				az_vdec_iova_used_blks--;
			}
		}
	}
}

/* ---- SM8550 Iris v3 H.264 / HEVC 硬件内部缓冲尺寸精确计算（洁净室自主实现） ------------------------ */

static uint32_t
az_calc_persist_sz(uint32_t codec)
{
	return az_vdec_calc_persist_sz(codec);
}

static uint32_t
az_calc_bin_sz(uint32_t codec, uint32_t w, uint32_t h)
{
	return az_vdec_calc_bin_sz(codec, w, h);
}

static uint32_t
az_calc_comv_sz(uint32_t codec, uint32_t w, uint32_t h)
{
	return az_vdec_calc_comv_sz(codec, w, h);
}

static uint32_t
az_calc_non_comv_sz(uint32_t codec, uint32_t w, uint32_t h)
{
	return az_vdec_calc_non_comv_sz(codec, w, h);
}

static uint32_t
az_calc_line_sz(uint32_t codec, uint32_t w, uint32_t h)
{
	return az_vdec_calc_line_sz(codec, w, h);
}

static uint32_t
az_calc_dpb_qc08c_sz(uint32_t w, uint32_t h)
{
	uint32_t dw = AZ_ALIGN_UP(w, 128u);
	uint32_t dh = AZ_ALIGN_UP(h, 32u);
	uint32_t ym_s = AZ_ALIGN_UP(AZ_DIV_UP(dw, 32u), 64u);
	uint32_t ym_p = AZ_ALIGN_UP(ym_s * AZ_ALIGN_UP(AZ_DIV_UP(dh, 8u), 16u), 4096u);
	uint32_t yp   = AZ_ALIGN_UP(dw * dh, 4096u);
	uint32_t uvm_s = AZ_ALIGN_UP(AZ_DIV_UP(dw / 2u, 16u), 64u);
	uint32_t uvm_p = AZ_ALIGN_UP(uvm_s * AZ_ALIGN_UP(AZ_DIV_UP(dh / 2u, 8u), 16u), 4096u);
	uint32_t uvp  = AZ_ALIGN_UP(dw * AZ_ALIGN_UP(dh / 2u, 32u), 4096u);

	return AZ_ALIGN_UP(ym_p + yp + uvm_p + uvp, 4096u);
}

static uint32_t
az_calc_raw_nv12_sz(uint32_t w, uint32_t h, uint32_t *stride_out, uint32_t *scan_out, uint32_t *uv_off_out)
{
	uint32_t sy = AZ_ALIGN_UP(w, 128u);
	uint32_t sc = AZ_ALIGN_UP(h, 32u);
	uint32_t y_bytes = sy * sc;
	uint32_t uv_bytes = sy * (sc / 2u);

	if (stride_out != NULL) {
		*stride_out = sy;
	}
	if (scan_out != NULL) {
		*scan_out = sc;
	}
	if (uv_off_out != NULL) {
		*uv_off_out = y_bytes;
	}
	return y_bytes + uv_bytes;
}

/* ---- 多会话 HFI 消息泵与精准按 session_id 路由 ----------------------------------------------------- */

extern bool hakios_is_quiescing(void);
static void az_venc_dispatch_frame_locked(const uint8_t *rx_buf, uint32_t rx_len);
static void az_venc_on_watchdog_locked(void);
static uint32_t az_venc_quiesce_stop_active_locked(void);
static void az_venc_quiesce_active_locked(void);
static uint32_t az_venc_active_cnt;

static struct az_vdec_session *
az_vdec_find_by_sid_locked(uint32_t sid)
{
	if (sid == 0u) {
		return NULL;
	}
	for (uint32_t i = 0; i < HAKIOS_VDEC_MAX_SESSIONS; i++) {
		if (az_sessions[i].sess_active && az_sessions[i].hfi_sid == sid) {
			return &az_sessions[i];
		}
	}
	return NULL;
}

static void
az_vdec_dispatch_frame_locked(const uint8_t *rx_buf, uint32_t rx_len)
{
	const struct az_hfi_frame_hdr *fh;
	struct az_vdec_session *sess;
	uint32_t off;
	bool wake = false;

	if (rx_len < sizeof(*fh)) {
		return;
	}
	fh = (const struct az_hfi_frame_hdr *)rx_buf;
	sess = az_vdec_find_by_sid_locked(fh->session_id);
	if (sess == NULL) {
		az_venc_dispatch_frame_locked(rx_buf, rx_len);
		return;
	}

	off = (uint32_t)sizeof(*fh);
	for (uint32_t p = 0; p < fh->pkt_count && off + sizeof(struct az_hfi_pkt_hdr) <= rx_len; p++) {
		const struct az_hfi_pkt_hdr *ph = (const struct az_hfi_pkt_hdr *)(rx_buf + off);
		const uint8_t *pay = rx_buf + off + sizeof(*ph);
		uint32_t pay_len;

		if (ph->pkt_bytes < sizeof(*ph) || off + ph->pkt_bytes > rx_len) {
			break;
		}
		pay_len = ph->pkt_bytes - (uint32_t)sizeof(*ph);

		if ((ph->flags & (AZ_HFI_FF_SYS_ERR | AZ_HFI_FF_SESS_ERR)) != 0u ||
		    (ph->type > AZ_HFI_ERR_SESSION_BEGIN && ph->type <= AZ_HFI_ERR_SESSION_END)) {
			uint32_t p0 = 0u, p1 = 0u;
			if (pay_len >= 4u) {
				memcpy(&p0, pay, 4u);
			}
			if (pay_len >= 8u) {
				memcpy(&p1, pay + 4u, 4u);
			}
			sess->got_error = true;
			sess->err_code = ph->type;
			az_log("AdrenoZero-VPU: vdec[%u] HFI ERROR sid=%u type=%#x flags=%#x port=%u p0=%#x p1=%#x\n",
			    sess->slot, sess->hfi_sid, ph->type, ph->flags, ph->port, p0, p1);
			wake = true;
		} else if (ph->type == AZ_HFI_CMD_OPEN) {
			sess->ack_open = true;
			wake = true;
		} else if (ph->type == AZ_HFI_CMD_START) {
			if (ph->port == AZ_HFI_PORT_BITSTREAM) {
				sess->ack_start_ip = true;
			} else if (ph->port == AZ_HFI_PORT_RAW) {
				sess->ack_start_op = true;
			}
			wake = true;
		} else if (ph->type == AZ_HFI_CMD_RESUME) {
			sess->ack_resume = true;
			wake = true;
		} else if (ph->type == AZ_HFI_CMD_DRAIN) {
			sess->ack_drain = true;
			wake = true;
		} else if (ph->type == AZ_HFI_CMD_STOP) {
			if (ph->port == AZ_HFI_PORT_BITSTREAM) {
				sess->ack_stop_ip = true;
			} else if (ph->port == AZ_HFI_PORT_RAW) {
				sess->ack_stop_op = true;
			}
			wake = true;
		} else if (ph->type == AZ_HFI_CMD_CLOSE) {
			sess->ack_close = true;
			wake = true;
		} else if (ph->type == AZ_HFI_CMD_SETTINGS_CHANGE && ph->port == AZ_HFI_PORT_BITSTREAM) {
			sess->psc_pending = true;
			wake = true;
		} else if ((ph->flags & AZ_HFI_FF_INFO) != 0u ||
		    (ph->type >= AZ_HFI_INFO_BEGIN && ph->type <= AZ_HFI_INFO_END)) {
			/* 信息提示属性不覆盖 PSC 订阅参数；非例行 LAST 提示限频打印便于真机观测 */
			if (ph->type != AZ_HFI_INFO_DRAIN_LAST && ph->type != AZ_HFI_INFO_PSC_LAST &&
			    sess->info_log_cnt < 4u) {
				uint32_t p0 = 0u;
				if (pay_len >= 4u) {
					memcpy(&p0, pay, 4u);
				}
				sess->info_log_cnt++;
				az_log("AdrenoZero-VPU: vdec[%u] HFI INFO type=%#x flags=%#x port=%u p0=%#x\n",
				    sess->slot, ph->type, ph->flags, ph->port, p0);
			}
		} else if (ph->type == AZ_HFI_PROP_BS_RESOLUTION && pay_len >= 4u) {
			memcpy(&sess->bs_res, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_CROP_OFFSETS && pay_len >= 8u) {
			memcpy(&sess->crop_lo, pay, 4u);
			memcpy(&sess->crop_hi, pay + 4u, 4u);
		} else if (ph->type == AZ_HFI_PROP_BIT_DEPTH && pay_len >= 4u) {
			memcpy(&sess->bit_depth, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_CODED_FRAMES && pay_len >= 4u) {
			memcpy(&sess->coded_frames, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_MIN_OUT_COUNT && pay_len >= 4u) {
			memcpy(&sess->fw_min_out, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_POC_TYPE && pay_len >= 4u) {
			memcpy(&sess->poc_type, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_COLOR_INFO && pay_len >= 4u) {
			memcpy(&sess->color_info, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_PROFILE && pay_len >= 4u) {
			memcpy(&sess->profile, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_LEVEL && pay_len >= 4u) {
			memcpy(&sess->level, pay, 4u);
		} else if (ph->type == AZ_HFI_PROP_TIER && pay_len >= 4u) {
			memcpy(&sess->tier, pay, 4u);
		} else if (ph->type == AZ_HFI_CMD_BUFFER && pay_len >= sizeof(struct az_hfi_buf_desc)) {
			struct az_hfi_buf_desc bd;
			memcpy(&bd, pay, sizeof(bd));
			if (bd.type == AZ_HFI_BUF_BITSTREAM) {
				if (bd.index < AZ_VDEC_BS_SLOTS) {
					sess->bs_free_mask |= (1u << bd.index);
				}
				sess->bs_done_cnt++;
				wake = true;
			} else if (bd.type == AZ_HFI_BUF_RAW) {
				if (bd.data_size > 0u && bd.index < sess->raw_cnt &&
				    sess->done_count < AZ_VDEC_DONE_SLOTS) {
					struct az_vdec_done_frame *df = &sess->done_q[sess->done_tail];
					struct az_vdec_tag_entry *te = &sess->tags[bd.timestamp & (AZ_VDEC_TAG_SLOTS - 1u)];
					df->raw_idx = bd.index;
					df->zc_slot = (bd.index < AZ_VDEC_MAX_RAW_SLOTS) ? sess->raw_zc_slot[bd.index] : 0u;
					if (bd.index < AZ_VDEC_MAX_RAW_SLOTS) {
						sess->raw_zc_slot[bd.index] = 0u;
					}
					df->data_off = bd.data_offset;
					df->data_size = bd.data_size;
					df->width = sess->det_w;
					df->height = sess->det_h;
					df->crop_x = sess->crop_x;
					df->crop_y = sess->crop_y;
					df->crop_w = sess->crop_w;
					df->crop_h = sess->crop_h;
					df->y_stride = sess->y_stride;
					df->scan_y = sess->scan_y;
					df->color_range = sess->color_range;
					df->is_10bit = sess->stream_is_10bit;
					if (bd.timestamp != 0ULL && te->cookie == bd.timestamp) {
						df->pts_us = te->pts_us;
						df->user_tag = te->user_tag;
					} else {
						df->pts_us = (int64_t)bd.timestamp;
						df->user_tag = 0ULL;
					}
					sess->done_tail = (sess->done_tail + 1u) % AZ_VDEC_DONE_SLOTS;
					sess->done_count++;
					sess->raw_rx_cnt++;
				} else {
					/* 空输出帧或错误/停口路径：始终归还该 RAW 槽挂接的 ZC 槽，防止残留 busy_hw */
					if (bd.index < AZ_VDEC_MAX_RAW_SLOTS && sess->raw_zc_slot[bd.index] > 0u) {
						uint32_t zi = (uint32_t)sess->raw_zc_slot[bd.index] - 1u;
						if (zi < sess->zc_cnt) {
							sess->zc_pool[zi].state = AZ_VDEC_ZC_FREE;
						}
						sess->raw_zc_slot[bd.index] = 0u;
					}
					if (bd.index < sess->raw_cnt && sess->op_started &&
					    sess->out_ready && sess->buf_raw[bd.index].total_bytes > 0u && !sess->got_error) {
						/* 空输出帧（如 LAST/NO_OUTPUT）：仅在输出口活跃时归还 RAW 槽继续使用 */
						(void)az_hfi_send_buf_cmd(sess->hfi_sid, AZ_HFI_PORT_RAW, AZ_HFI_BUF_RAW,
						    bd.index, AZ_IOVA_BASE + sess->buf_raw[bd.index].iova_off,
						    sess->raw_need, 0u, 0ULL);
					}
				}
				if ((bd.flags & AZ_HFI_BUF_FW_LAST) != 0u ||
				    (sess->draining && bd.data_size == 0u)) {
					sess->got_eos = true;
				}
				wake = true;
			}
		}
		off += ph->pkt_bytes;
	}
	if (wake) {
		thread_wakeup((event_t)&sess->wait_ev);
	}
}

static bool
az_vdec_pump_locked(void)
{
	static uint8_t rx_buf[2048];
	bool any = false;

	if (!az_hfi_ready || az_vpu_power_collapsed || win_iris.va == 0 || az_uc_va == 0) {
		return false;
	}
	bool wd = __atomic_exchange_n(&az_vpu_wd_fired, false, __ATOMIC_ACQ_REL);
	uint32_t intr = az_rd32(win_iris.va + AZ_WRAPPER_INTR_STATUS);
	if ((intr & (AZ_INTR_A2H_BIT | AZ_INTR_A2HWD_BIT)) != 0u) {
		az_wr32(win_iris.va + AZ_CPU_CS_A2HSOFTINTCLR, 1u);
		if ((intr & AZ_INTR_A2HWD_BIT) != 0u) {
			wd = true;
		}
	}
	if (wd) {
		az_log("AdrenoZero-VPU: WATCHDOG IRQ in M2-B!\n");
		az_dump_sfr_reason();
		for (uint32_t i = 0; i < HAKIOS_VDEC_MAX_SESSIONS; i++) {
			if (az_sessions[i].sess_active) {
				az_sessions[i].got_error = true;
				az_sessions[i].err_code = 0x05000001u;
				thread_wakeup((event_t)&az_sessions[i].wait_ev);
			}
		}
		az_venc_on_watchdog_locked();
		return true;
	}
	az_drain_dbg_queue();

	uint32_t got = 0u;
	while (az_hfi_ring_pop(AZ_Q_MSG, rx_buf, sizeof(rx_buf), &got)) {
		az_vdec_dispatch_frame_locked(rx_buf, got);
		any = true;
	}
	return any;
}

static bool
az_vdec_wait_flag_locked(struct az_vdec_session *sess, const bool *flag, uint32_t timeout_ms)
{
	uint64_t end_abs;
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &end_abs);

	while (!*flag && !sess->got_error && !az_vpu_leaving) {
		if (az_vdec_pump_locked()) {
			continue;
		}
		uint64_t now = mach_absolute_time();
		if (now >= end_abs) {
			break;
		}
		uint64_t step_dl;
		clock_interval_to_deadline(2u, NSEC_PER_MSEC, &step_dl);
		if (step_dl > end_abs) {
			step_dl = end_abs;
		}
		(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&sess->wait_ev,
		    THREAD_UNINT, step_dl);
	}
	return *flag && !sess->got_error;
}

/* ---- 会话输入/输出分块内存池管理（锁外 kmem_alloc/free + 批量单次 TLB 刷 + <=1080p 热池复用） ---- */

static bool
az_chunk_kalloc_unlocked(struct az_vdec_chunk *c, uint32_t bytes, uint64_t iova_off, bool zero_mem)
{
	uint32_t sz = AZ_ALIGN_UP(bytes, 4096u);
	vm_offset_t va = 0;
	kma_flags_t kma = KMA_KOBJECT | KMA_DATA | (zero_mem ? KMA_ZERO : KMA_NONE);

	bzero(c, sizeof(*c));
	if (sz == 0u || iova_off + sz > AZ_SMMU_IOVA_POOL_BYTES) {
		return false;
	}
	if (kmem_alloc(kernel_map, &va, sz, kma, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	c->va = va;
	c->bytes = sz;
	c->iova_off = iova_off;
	return true;
}

static void
az_chunk_kfree_unlocked(struct az_vdec_chunk *c)
{
	if (c->va != 0 && c->bytes > 0u) {
		kmem_free(kernel_map, c->va, c->bytes);
	}
	bzero(c, sizeof(*c));
}

static void
az_segbuf_kfree_unlocked(struct az_vdec_segbuf *sb)
{
	for (uint32_t i = 0; i < sb->n_segs && i < AZ_VDEC_MAX_SEGS; i++) {
		if (sb->va[i] != 0 && sb->len[i] > 0u) {
			kmem_free(kernel_map, sb->va[i], sb->len[i]);
		}
	}
	bzero(sb, sizeof(*sb));
}

static bool
az_segbuf_kalloc_unlocked(struct az_vdec_segbuf *sb, uint32_t total_bytes, uint64_t iova_off, bool zero_mem)
{
	uint32_t rem = AZ_ALIGN_UP(total_bytes, 4096u);
	uint32_t mapped = 0u;
	kma_flags_t kma = KMA_KOBJECT | KMA_DATA | (zero_mem ? KMA_ZERO : KMA_NONE);

	bzero(sb, sizeof(*sb));
	if (rem == 0u || iova_off + rem > AZ_SMMU_IOVA_POOL_BYTES) {
		return false;
	}
	sb->iova_off = iova_off;

	while (rem > 0u) {
		uint32_t step = (rem > AZ_VDEC_SEG_MAX_BYTES) ? AZ_VDEC_SEG_MAX_BYTES : rem;
		vm_offset_t va = 0;

		if (sb->n_segs >= AZ_VDEC_MAX_SEGS) {
			az_segbuf_kfree_unlocked(sb);
			return false;
		}
		if (kmem_alloc(kernel_map, &va, step, kma, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			az_segbuf_kfree_unlocked(sb);
			return false;
		}
		sb->va[sb->n_segs] = va;
		sb->len[sb->n_segs] = step;
		sb->n_segs++;
		mapped += step;
		sb->total_bytes = mapped;
		rem -= step;
	}
	return true;
}

static void
az_segbuf_zero_and_sync(struct az_vdec_segbuf *sb)
{
	for (uint32_t i = 0; i < sb->n_segs && i < AZ_VDEC_MAX_SEGS; i++) {
		if (sb->va[i] != 0 && sb->len[i] > 0u) {
			bzero((void *)sb->va[i], sb->len[i]);
			az_dma_sync_for_dev(sb->va[i], sb->len[i]);
		}
	}
}

static void
az_segbuf_sync_for_cpu(const struct az_vdec_segbuf *sb, uint32_t off, uint32_t len)
{
	uint32_t cur = 0u;
	uint32_t end = off + len;

	if (sb == NULL || len == 0u || end < off || end > sb->total_bytes) {
		return;
	}
	for (uint32_t i = 0; i < sb->n_segs && i < AZ_VDEC_MAX_SEGS; i++) {
		uint32_t slen = sb->len[i];
		if (sb->va[i] != 0 && slen > 0u) {
			uint32_t s_end = cur + slen;
			if (s_end > off && cur < end) {
				uint32_t lo = (off > cur) ? off : cur;
				uint32_t hi = (end < s_end) ? end : s_end;
				az_dma_sync_for_cpu(sb->va[i] + (lo - cur), hi - lo);
			}
		}
		cur += slen;
	}
}

/* ---- r882 K20B: 4-core stripe-parallel non-temporal copy directly into wired MiniIOSurface ---- */
extern bool hakios_iosurface_pin_biplanar_kva(uint32_t sid,
    uint32_t expect_y_stride, uint32_t expect_y_cap,
    uint32_t expect_uv_stride, uint32_t expect_uv_cap,
    uint8_t **out_y_kva, uint32_t *out_y_stride, uint32_t *out_y_size,
    uint8_t **out_uv_kva, uint32_t *out_uv_stride, uint32_t *out_uv_size,
    void **out_handle);
extern void hakios_iosurface_unpin(void *handle);
extern bool hakios_iosurface_pin_raw_vdec(uint32_t sid,
    uint32_t expect_stride, uint32_t expect_scan_y, uint32_t expect_raw_need,
    uint8_t **out_kva, void **out_handle);
extern void hakios_iosurface_bump_seed(void *handle);
static uint32_t az_vdec_raw_zc = 1u; /* r883 boot-arg vdec_raw_zc=0 disables Tier 3 VPU zero-copy */

static inline uint32_t
az_vdec_zc_unbind_locked(struct az_vdec_session *sess, void **drop_handles)
{
	uint32_t ndrop = 0u;
	bzero(sess->raw_zc_slot, sizeof(sess->raw_zc_slot));
	if (!sess->zc_bound && sess->zc_cnt == 0u && sess->zc_iova_blk_cnt == 0u) {
		return 0u;
	}
	bool unmapped_any = false;
	for (uint32_t i = 0u; i < sess->zc_cnt && i < HAKIOS_VDEC_MAX_ZC_SURFACES; i++) {
		if (sess->zc_pool[i].kva != NULL && sess->zc_sz_each > 0u && az_smmu_bound) {
			az_smmu_unmap_range_ex(sess->zc_sz_each, sess->zc_pool[i].iova_off, false);
			unmapped_any = true;
		}
		if (sess->zc_pool[i].handle != NULL && drop_handles != NULL) {
			drop_handles[ndrop++] = sess->zc_pool[i].handle;
		}
		bzero(&sess->zc_pool[i], sizeof(sess->zc_pool[i]));
	}
	if (unmapped_any) {
		az_smmu_tlb_flush_cb();
	}
	if (sess->zc_iova_blk_cnt > 0u) {
		az_vdec_iova_free_locked(sess->zc_iova_blk_start, sess->zc_iova_blk_cnt);
		sess->zc_iova_blk_start = 0u;
		sess->zc_iova_blk_cnt = 0u;
	}
	sess->zc_bound = false;
	sess->zc_cnt = 0u;
	sess->zc_sz_each = 0u;
	sess->zc_stride = 0u;
	sess->zc_scan_y = 0u;
	return ndrop;
}

static inline void
az_vdec_zc_drop_handles_unlocked(void **drop_handles, uint32_t ndrop)
{
	for (uint32_t i = 0u; i < ndrop; i++) {
		hakios_iosurface_unpin(drop_handles[i]);
	}
}

static inline uint8_t
az_vdec_zc_pick_free_locked(struct az_vdec_session *sess)
{
	if (az_vdec_raw_zc == 0u || !sess->zc_bound || sess->zc_cnt == 0u ||
	    sess->crop_x != 0u || sess->crop_y != 0u ||
	    sess->y_stride != sess->zc_stride || sess->scan_y != sess->zc_scan_y) {
		return 0u;
	}
	for (uint32_t i = 0u; i < sess->zc_cnt && i < HAKIOS_VDEC_MAX_ZC_SURFACES; i++) {
		if (sess->zc_pool[i].state == AZ_VDEC_ZC_FREE && sess->zc_pool[i].kva != NULL) {
			sess->zc_pool[i].state = AZ_VDEC_ZC_HW;
			return (uint8_t)(i + 1u);
		}
	}
	return 0u;
}

#define AZ_VDEC_COPY_WORKERS            4u
#define AZ_VDEC_COPY_HELPERS            (AZ_VDEC_COPY_WORKERS - 1u)
#define AZ_VDEC_IOS_FAST_MIN_BYTES      (2u * 1024u * 1024u)

struct az_vdec_copy_job {
	const struct az_vdec_segbuf *sb;
	uint8_t  *dst_y;
	uint8_t  *dst_uv;
	uint32_t  y_base_off;
	uint32_t  uv_base_off;
	uint32_t  src_stride;
	uint32_t  y_x_bytes;
	uint32_t  crop_y;
	uint32_t  y_w_bytes;
	uint32_t  crop_h;
	uint32_t  dst_y_stride;
	uint32_t  uv_x_bytes;
	uint32_t  uv_y;
	uint32_t  uv_w_bytes;
	uint32_t  uv_h;
	uint32_t  dst_uv_stride;
	uint32_t  nworkers;
	int       err;
};

static LCK_MTX_DECLARE(az_vdec_copy_mtx, &az_vdec_lck_grp);
static struct az_vdec_copy_job *az_vdec_copy_active_job = NULL;
static uint64_t az_vdec_copy_gen = 0ULL;
static uint32_t az_vdec_copy_busy = 0u;
static uint32_t az_vdec_copy_started = 0u;
static bool     az_vdec_copy_spawned = false;
static uint32_t az_vdec_ios_fast = 1u; /* boot-arg vdec_ios_fast=0 disables K20B direct MiniIOSurface path */

static int
az_segbuf_memcpy(const struct az_vdec_segbuf *sb, uint32_t off, uint8_t *dst, uint32_t len)
{
	uint32_t cur = 0u;
	uint32_t rem = len;
	uint32_t pos = off;
	uint8_t *out = dst;

	if (sb == NULL || dst == NULL || off > sb->total_bytes || len > sb->total_bytes - off) {
		return EFAULT;
	}
	for (uint32_t i = 0; i < sb->n_segs && i < AZ_VDEC_MAX_SEGS && rem > 0u; i++) {
		uint32_t slen = sb->len[i];
		if (pos < cur + slen) {
			uint32_t seg_off = pos - cur;
			uint32_t chunk = slen - seg_off;
			if (chunk > rem) {
				chunk = rem;
			}
			if (sb->va[i] == 0) {
				return EFAULT;
			}
			/* XNU osfmk/arm64/bcopy.s uses non-temporal ldnp/stnp streaming for large copies */
			memcpy(out, (const void *)(sb->va[i] + seg_off), chunk);
			pos += chunk;
			out += chunk;
			rem -= chunk;
		}
		cur += slen;
	}
	return (rem == 0u) ? 0 : EFAULT;
}

static int
az_vdec_copy_run_stripe(const struct az_vdec_copy_job *job, uint32_t stripe)
{
	uint32_t nw = job->nworkers;
	uint32_t y0 = (job->crop_h * stripe) / nw;
	uint32_t y1 = (job->crop_h * (stripe + 1u)) / nw;
	uint32_t u0 = (job->uv_h * stripe) / nw;
	uint32_t u1 = (job->uv_h * (stripe + 1u)) / nw;
	int err = 0;

	if (y1 > y0) {
		if (job->y_x_bytes == 0u && job->dst_y_stride == job->src_stride) {
			err = az_segbuf_memcpy(job->sb,
			    job->y_base_off + (job->crop_y + y0) * job->src_stride,
			    job->dst_y + (size_t)y0 * job->dst_y_stride,
			    (y1 - y0) * job->src_stride);
		} else {
			for (uint32_t r = y0; r < y1 && err == 0; r++) {
				err = az_segbuf_memcpy(job->sb,
				    job->y_base_off + (job->crop_y + r) * job->src_stride + job->y_x_bytes,
				    job->dst_y + (size_t)r * job->dst_y_stride,
				    job->y_w_bytes);
			}
		}
	}
	if (err == 0 && u1 > u0) {
		if (job->uv_x_bytes == 0u && job->dst_uv_stride == job->src_stride) {
			err = az_segbuf_memcpy(job->sb,
			    job->uv_base_off + (job->uv_y + u0) * job->src_stride,
			    job->dst_uv + (size_t)u0 * job->dst_uv_stride,
			    (u1 - u0) * job->src_stride);
		} else {
			for (uint32_t r = u0; r < u1 && err == 0; r++) {
				err = az_segbuf_memcpy(job->sb,
				    job->uv_base_off + (job->uv_y + r) * job->src_stride + job->uv_x_bytes,
				    job->dst_uv + (size_t)r * job->dst_uv_stride,
				    job->uv_w_bytes);
			}
		}
	}
	return err;
}

static void
az_vdec_copy_worker_main(void *arg, wait_result_t wr __unused)
{
	uint32_t my_stripe = (uint32_t)(uintptr_t)arg;
	uint64_t seen_gen = 0ULL;

	lck_mtx_lock(&az_vdec_copy_mtx);
	seen_gen = az_vdec_copy_gen;
	az_vdec_copy_started++;
	for (;;) {
		while (az_vdec_copy_gen == seen_gen && !az_vpu_leaving && !hakios_is_quiescing()) {
			uint64_t dl;
			clock_interval_to_deadline(50u, NSEC_PER_MSEC, &dl);
			(void)lck_mtx_sleep_deadline(&az_vdec_copy_mtx, LCK_SLEEP_DEFAULT,
			    (event_t)&az_vdec_copy_gen, THREAD_UNINT, dl);
		}
		if (az_vpu_leaving || hakios_is_quiescing()) {
			if (az_vdec_copy_gen != seen_gen && az_vdec_copy_busy > 0u) {
				if (az_vdec_copy_active_job != NULL && az_vdec_copy_active_job->err == 0) {
					az_vdec_copy_active_job->err = ECANCELED;
				}
				az_vdec_copy_busy--;
				if (az_vdec_copy_busy == 0u) {
					thread_wakeup((event_t)&az_vdec_copy_busy);
				}
			}
			break;
		}
		seen_gen = az_vdec_copy_gen;
		struct az_vdec_copy_job *job = az_vdec_copy_active_job;
		lck_mtx_unlock(&az_vdec_copy_mtx);

		int err = 0;
		if (job != NULL && my_stripe < job->nworkers) {
			err = az_vdec_copy_run_stripe(job, my_stripe);
		}

		lck_mtx_lock(&az_vdec_copy_mtx);
		if (err != 0 && job != NULL && job->err == 0) {
			job->err = err;
		}
		if (az_vdec_copy_busy > 0u) {
			az_vdec_copy_busy--;
			if (az_vdec_copy_busy == 0u) {
				thread_wakeup((event_t)&az_vdec_copy_busy);
			}
		}
	}
	if (az_vdec_copy_started > 0u) {
		az_vdec_copy_started--;
	}
	lck_mtx_unlock(&az_vdec_copy_mtx);
	thread_terminate(current_thread());
}

static void
az_vdec_copy_ensure_workers_locked(void)
{
	if (az_vdec_copy_spawned || az_vpu_leaving || hakios_is_quiescing()) {
		return;
	}
	az_vdec_copy_spawned = true;
	for (uint32_t i = 1u; i < AZ_VDEC_COPY_WORKERS; i++) {
		thread_t th = THREAD_NULL;
		if (kernel_thread_start_priority(az_vdec_copy_worker_main, (void *)(uintptr_t)i, 31, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
	}
}

static int
az_vdec_copy_iosurface_parallel(struct az_vdec_copy_job *job)
{
	int err = 0;

	if (!az_vpu_leaving && !hakios_is_quiescing() && lck_mtx_try_lock(&az_vdec_copy_mtx)) {
		az_vdec_copy_ensure_workers_locked();
		if (az_vdec_copy_started == AZ_VDEC_COPY_HELPERS && az_vdec_copy_busy == 0u) {
			job->nworkers = AZ_VDEC_COPY_WORKERS;
			job->err = 0;
			az_vdec_copy_active_job = job;
			az_vdec_copy_busy = AZ_VDEC_COPY_HELPERS;
			az_vdec_copy_gen++;
			thread_wakeup((event_t)&az_vdec_copy_gen);
			lck_mtx_unlock(&az_vdec_copy_mtx);

			err = az_vdec_copy_run_stripe(job, 0u);

			lck_mtx_lock(&az_vdec_copy_mtx);
			while (az_vdec_copy_busy > 0u) {
				(void)lck_mtx_sleep(&az_vdec_copy_mtx, LCK_SLEEP_DEFAULT,
				    (event_t)&az_vdec_copy_busy, THREAD_UNINT);
			}
			if (err == 0) {
				err = job->err;
			}
			az_vdec_copy_active_job = NULL;
			lck_mtx_unlock(&az_vdec_copy_mtx);
			return err;
		}
		lck_mtx_unlock(&az_vdec_copy_mtx);
	}
	/* Fallback: single-core kernel bcopy.s (still ldnp/stnp non-temporal, zero lock contention) */
	job->nworkers = 1u;
	job->err = 0;
	return az_vdec_copy_run_stripe(job, 0u);
}

static int
az_segbuf_copyout(const struct az_vdec_segbuf *sb, uint32_t off, user_addr_t uaddr, uint32_t len)
{
	uint32_t cur = 0u;
	uint32_t rem = len;
	uint32_t pos = off;
	user_addr_t dst = uaddr;

	if (sb == NULL || off > sb->total_bytes || len > sb->total_bytes - off) {
		return EFAULT;
	}
	for (uint32_t i = 0; i < sb->n_segs && i < AZ_VDEC_MAX_SEGS && rem > 0u; i++) {
		uint32_t slen = sb->len[i];
		if (pos < cur + slen) {
			uint32_t seg_off = pos - cur;
			uint32_t chunk = slen - seg_off;
			if (chunk > rem) {
				chunk = rem;
			}
			if (sb->va[i] == 0) {
				return EFAULT;
			}
			int err = copyout((const void *)(sb->va[i] + seg_off), dst, chunk);
			if (err != 0) {
				return err;
			}
			pos += chunk;
			dst += chunk;
			rem -= chunk;
		}
		cur += slen;
	}
	return (rem == 0u) ? 0 : EFAULT;
}

static bool
az_segbuf_smmu_map_noflush_locked(const struct az_vdec_segbuf *sb)
{
	uint32_t off = 0u;

	for (uint32_t i = 0; i < sb->n_segs && i < AZ_VDEC_MAX_SEGS; i++) {
		if (sb->va[i] == 0 || sb->len[i] == 0u) {
			return false;
		}
		if (!az_smmu_map_range_ex(sb->va[i], sb->len[i], sb->iova_off + off, false)) {
			return false;
		}
		az_dma_sync_for_dev(sb->va[i], sb->len[i]);
		off += sb->len[i];
	}
	return true;
}

static void
az_in_pool_kfree_unlocked(struct az_vdec_in_pool *p)
{
	if (p == NULL) {
		return;
	}
	for (uint32_t i = 0; i < AZ_VDEC_BS_SLOTS; i++) {
		az_chunk_kfree_unlocked(&p->buf_bs[i]);
	}
	az_segbuf_kfree_unlocked(&p->buf_line);
	az_segbuf_kfree_unlocked(&p->buf_non_comv);
	az_segbuf_kfree_unlocked(&p->buf_comv);
	az_segbuf_kfree_unlocked(&p->buf_bin);
	az_segbuf_kfree_unlocked(&p->buf_persist);
	bzero(p, sizeof(*p));
}

static void
az_out_pool_kfree_unlocked(struct az_vdec_out_pool *p)
{
	if (p == NULL) {
		return;
	}
	for (uint32_t i = 0; i < AZ_VDEC_MAX_RAW_SLOTS; i++) {
		az_segbuf_kfree_unlocked(&p->buf_raw[i]);
	}
	for (uint32_t i = 0; i < AZ_VDEC_MAX_DPB_SLOTS; i++) {
		az_segbuf_kfree_unlocked(&p->buf_dpb[i]);
	}
	bzero(p, sizeof(*p));
}

static void
az_in_pool_smmu_unmap_locked(const struct az_vdec_in_pool *p)
{
	bool any = false;

	if (p == NULL || !az_smmu_bound) {
		return;
	}
	for (uint32_t i = 0; i < AZ_VDEC_BS_SLOTS; i++) {
		if (p->buf_bs[i].va != 0 && p->buf_bs[i].bytes > 0u) {
			az_smmu_unmap_range_ex(p->buf_bs[i].bytes, p->buf_bs[i].iova_off, false);
			any = true;
		}
	}
	if (p->buf_line.total_bytes > 0u) {
		az_smmu_unmap_range_ex(p->buf_line.total_bytes, p->buf_line.iova_off, false);
		any = true;
	}
	if (p->buf_non_comv.total_bytes > 0u) {
		az_smmu_unmap_range_ex(p->buf_non_comv.total_bytes, p->buf_non_comv.iova_off, false);
		any = true;
	}
	if (p->buf_comv.total_bytes > 0u) {
		az_smmu_unmap_range_ex(p->buf_comv.total_bytes, p->buf_comv.iova_off, false);
		any = true;
	}
	if (p->buf_bin.total_bytes > 0u) {
		az_smmu_unmap_range_ex(p->buf_bin.total_bytes, p->buf_bin.iova_off, false);
		any = true;
	}
	if (p->buf_persist.total_bytes > 0u) {
		az_smmu_unmap_range_ex(p->buf_persist.total_bytes, p->buf_persist.iova_off, false);
		any = true;
	}
	if (any) {
		if (az_vpu_power_collapsed) {
			az_smmu_tlb_dirty = true;
		} else {
			az_smmu_tlb_flush_cb();
		}
	}
}

static void
az_out_pool_smmu_unmap_locked(const struct az_vdec_out_pool *p)
{
	bool any = false;

	if (p == NULL || !az_smmu_bound) {
		return;
	}
	for (uint32_t i = 0; i < AZ_VDEC_MAX_RAW_SLOTS; i++) {
		if (p->buf_raw[i].total_bytes > 0u) {
			az_smmu_unmap_range_ex(p->buf_raw[i].total_bytes, p->buf_raw[i].iova_off, false);
			any = true;
		}
	}
	for (uint32_t i = 0; i < AZ_VDEC_MAX_DPB_SLOTS; i++) {
		if (p->buf_dpb[i].total_bytes > 0u) {
			az_smmu_unmap_range_ex(p->buf_dpb[i].total_bytes, p->buf_dpb[i].iova_off, false);
			any = true;
		}
	}
	if (any) {
		if (az_vpu_power_collapsed) {
			az_smmu_tlb_dirty = true;
		} else {
			az_smmu_tlb_flush_cb();
		}
	}
}

static bool
az_in_pool_smmu_map_locked(const struct az_vdec_in_pool *p)
{
	if (!az_segbuf_smmu_map_noflush_locked(&p->buf_persist) ||
	    !az_segbuf_smmu_map_noflush_locked(&p->buf_bin) ||
	    !az_segbuf_smmu_map_noflush_locked(&p->buf_comv) ||
	    !az_segbuf_smmu_map_noflush_locked(&p->buf_non_comv) ||
	    !az_segbuf_smmu_map_noflush_locked(&p->buf_line)) {
		az_in_pool_smmu_unmap_locked(p);
		return false;
	}
	for (uint32_t i = 0; i < AZ_VDEC_BS_SLOTS; i++) {
		if (!az_smmu_map_range_ex(p->buf_bs[i].va, p->buf_bs[i].bytes, p->buf_bs[i].iova_off, false)) {
			az_in_pool_smmu_unmap_locked(p);
			return false;
		}
		az_dma_sync_for_dev(p->buf_bs[i].va, p->buf_bs[i].bytes);
	}
	/* 整个 in_pool 写入完毕后仅执行 1 次 SMMU TLB 刷新 */
	az_smmu_tlb_flush_cb();
	return true;
}

static bool
az_out_pool_smmu_map_locked(const struct az_vdec_out_pool *p)
{
	for (uint32_t i = 0; i < p->dpb_alloc_cnt && i < AZ_VDEC_MAX_DPB_SLOTS; i++) {
		if (!az_segbuf_smmu_map_noflush_locked(&p->buf_dpb[i])) {
			az_out_pool_smmu_unmap_locked(p);
			return false;
		}
	}
	for (uint32_t i = 0; i < p->raw_alloc_cnt && i < AZ_VDEC_MAX_RAW_SLOTS; i++) {
		if (!az_segbuf_smmu_map_noflush_locked(&p->buf_raw[i])) {
			az_out_pool_smmu_unmap_locked(p);
			return false;
		}
	}
	/* 整个 out_pool（最多 28 块 DPB+RAW，含 4K P010 分段）合并为单次 SMMU TLB 刷新 */
	az_smmu_tlb_flush_cb();
	return true;
}

static uint64_t
az_in_pool_calc_sizes(uint32_t codec, uint32_t w, uint32_t h,
    uint32_t *eff_w_out, uint32_t *eff_h_out,
    uint32_t *sz_persist_out, uint32_t *sz_bin_out, uint32_t *sz_comv_out,
    uint32_t *sz_non_comv_out, uint32_t *sz_line_out, uint32_t *sz_bs_out)
{
	/* P1.3: 预分配按 64px CTU/宏块向上对齐 (3840x2160->3840x2176, 1920x1080->1920x1088) 消除 PSC 拒收 */
	return az_vdec_calc_in_pool_sizes(codec, w, h, HAKIOS_VDEC_MAX_DIM, AZ_VDEC_BS_SLOTS,
	    eff_w_out, eff_h_out, sz_persist_out, sz_bin_out, sz_comv_out,
	    sz_non_comv_out, sz_line_out, sz_bs_out);
}

static bool
az_in_pool_kalloc_unlocked(struct az_vdec_in_pool *p, uint32_t slot,
    uint64_t slot_base, uint32_t iova_blk_start, uint32_t iova_blk_cnt,
    uint32_t codec, uint32_t w, uint32_t h)
{
	uint32_t eff_w = 0u, eff_h = 0u;
	uint32_t sz_persist = 0u, sz_bin = 0u, sz_comv = 0u, sz_non_comv = 0u, sz_line = 0u, sz_bs_each = 0u;
	uint64_t total = az_in_pool_calc_sizes(codec, w, h, &eff_w, &eff_h,
	    &sz_persist, &sz_bin, &sz_comv, &sz_non_comv, &sz_line, &sz_bs_each);
	uint32_t cur = 0u;

	bzero(p, sizeof(*p));
	if (total > AZ_VDEC_SLOT_IN_CAP ||
	    total > (uint64_t)iova_blk_cnt * AZ_VDEC_IOVA_BLK_BYTES ||
	    slot_base < AZ_VDEC_IOVA_START_OFF ||
	    slot_base + total > AZ_SMMU_IOVA_POOL_BYTES) {
		az_log("AdrenoZero-VPU: vdec[%u] in_pool %llu MB exceeds cap/IOVA (%u MB, off=%#llx blks=%u, %ux%u)\n",
		    slot, (unsigned long long)(total >> 20), AZ_VDEC_SLOT_IN_CAP >> 20,
		    (unsigned long long)slot_base, iova_blk_cnt, eff_w, eff_h);
		return false;
	}

	p->codec = codec;
	p->alloc_w = eff_w;
	p->alloc_h = eff_h;
	p->sz_persist = sz_persist;
	p->sz_bin = sz_bin;
	p->sz_comv = sz_comv;
	p->sz_non_comv = sz_non_comv;
	p->sz_line = sz_line;
	p->sz_bs_each = sz_bs_each;
	p->iova_blk_start = iova_blk_start;
	p->iova_blk_cnt = iova_blk_cnt;

	if (!az_segbuf_kalloc_unlocked(&p->buf_persist, sz_persist, slot_base + cur, true)) {
		goto fail;
	}
	cur += sz_persist;
	if (!az_segbuf_kalloc_unlocked(&p->buf_bin, sz_bin, slot_base + cur, true)) {
		goto fail;
	}
	cur += sz_bin;
	if (!az_segbuf_kalloc_unlocked(&p->buf_comv, sz_comv, slot_base + cur, true)) {
		goto fail;
	}
	cur += sz_comv;
	if (!az_segbuf_kalloc_unlocked(&p->buf_non_comv, sz_non_comv, slot_base + cur, true)) {
		goto fail;
	}
	cur += sz_non_comv;
	if (!az_segbuf_kalloc_unlocked(&p->buf_line, sz_line, slot_base + cur, true)) {
		goto fail;
	}
	cur += sz_line;
	/* 码流槽每次 SUBMIT 均由 copyin 整帧覆写，免 KMA_ZERO 省 8~16 MiB 缓存冲刷 */
	for (uint32_t i = 0; i < AZ_VDEC_BS_SLOTS; i++) {
		if (!az_chunk_kalloc_unlocked(&p->buf_bs[i], sz_bs_each, slot_base + cur, false)) {
			goto fail;
		}
		cur += sz_bs_each;
	}
	p->ready = true;
	return true;

fail:
	az_log("AdrenoZero-VPU: vdec[%u] segmented alloc in_pool (%llu MB, %ux%u) failed\n",
	    slot, (unsigned long long)(total >> 20), eff_w, eff_h);
	az_in_pool_kfree_unlocked(p);
	return false;
}

static bool
az_out_pool_kalloc_unlocked(struct az_vdec_out_pool *p, uint32_t slot,
    uint64_t out_base, uint32_t iova_blk_start, uint32_t iova_blk_cnt,
    uint32_t w, uint32_t h, bool is_10bit,
    uint32_t dpb_cnt, uint32_t raw_cnt, uint32_t sz_dpb_each, uint32_t sz_raw_each)
{
	uint64_t total = (uint64_t)sz_dpb_each * dpb_cnt + (uint64_t)sz_raw_each * raw_cnt;
	uint64_t cap = is_10bit ? (uint64_t)AZ_VDEC_SLOT_OUT_CAP_10BIT : (uint64_t)AZ_VDEC_SLOT_OUT_CAP;
	uint64_t cur = 0ULL;

	bzero(p, sizeof(*p));
	if (total > cap ||
	    total > (uint64_t)iova_blk_cnt * AZ_VDEC_IOVA_BLK_BYTES ||
	    out_base < AZ_VDEC_IOVA_START_OFF ||
	    out_base + total > AZ_SMMU_IOVA_POOL_BYTES) {
		az_log("AdrenoZero-VPU: vdec[%u] out_pool %llu MB exceeds %llu MB cap/IOVA (off=%#llx blks=%u, %ux%u %s)\n",
		    slot, (unsigned long long)(total >> 20), (unsigned long long)(cap >> 20),
		    (unsigned long long)out_base, iova_blk_cnt, w, h, is_10bit ? "P010" : "NV12");
		return false;
	}
	p->is_10bit = is_10bit;
	p->alloc_w = w;
	p->alloc_h = h;
	p->sz_dpb_each = sz_dpb_each;
	p->dpb_alloc_cnt = dpb_cnt;
	p->sz_raw_each = sz_raw_each;
	p->raw_alloc_cnt = raw_cnt;
	p->iova_blk_start = iova_blk_start;
	p->iova_blk_cnt = iova_blk_cnt;

	for (uint32_t i = 0; i < dpb_cnt; i++) {
		if (!az_segbuf_kalloc_unlocked(&p->buf_dpb[i], sz_dpb_each, out_base + cur, true)) {
			goto fail;
		}
		cur += sz_dpb_each;
	}
	/* RAW 线性输出槽由硬件整帧写入后供主机读出，按 <=16 MiB 分段零碎片拼装连续 SMMU IOVA */
	for (uint32_t i = 0; i < raw_cnt; i++) {
		if (!az_segbuf_kalloc_unlocked(&p->buf_raw[i], sz_raw_each, out_base + cur, false)) {
			goto fail;
		}
		cur += sz_raw_each;
	}
	p->ready = true;
	return true;

fail:
	az_log("AdrenoZero-VPU: vdec[%u] segmented alloc out_pool (%ux%u %s dpb=%u raw=%u) failed\n",
	    slot, w, h, is_10bit ? "P010" : "NV12", dpb_cnt, raw_cnt);
	az_out_pool_kfree_unlocked(p);
	return false;
}

static void
az_vdec_detach_in_pool_locked(struct az_vdec_session *sess, struct az_vdec_in_pool *dst, bool unmap_smmu)
{
	while (sess->bs_inflight > 0u && !az_vpu_leaving) {
		uint64_t dl;
		clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
		(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&sess->wait_ev,
		    THREAD_UNINT, dl);
	}
	bzero(dst, sizeof(*dst));
	if (!sess->in_ready) {
		return;
	}
	dst->ready = true;
	dst->codec = sess->in_codec;
	dst->alloc_w = sess->in_alloc_w;
	dst->alloc_h = sess->in_alloc_h;
	dst->buf_persist = sess->buf_persist;
	dst->buf_bin = sess->buf_bin;
	dst->buf_comv = sess->buf_comv;
	dst->buf_non_comv = sess->buf_non_comv;
	dst->buf_line = sess->buf_line;
	for (uint32_t i = 0; i < AZ_VDEC_BS_SLOTS; i++) {
		dst->buf_bs[i] = sess->buf_bs[i];
	}
	dst->sz_persist = sess->sz_persist;
	dst->sz_bin = sess->sz_bin;
	dst->sz_comv = sess->sz_comv;
	dst->sz_non_comv = sess->sz_non_comv;
	dst->sz_line = sess->sz_line;
	dst->sz_bs_each = sess->sz_bs_each;
	dst->iova_blk_start = sess->in_iova_blk_start;
	dst->iova_blk_cnt = sess->in_iova_blk_cnt;

	sess->in_ready = false;
	sess->in_codec = 0u;
	sess->in_alloc_w = 0u;
	sess->in_alloc_h = 0u;
	bzero(&sess->buf_persist, sizeof(sess->buf_persist));
	bzero(&sess->buf_bin, sizeof(sess->buf_bin));
	bzero(&sess->buf_comv, sizeof(sess->buf_comv));
	bzero(&sess->buf_non_comv, sizeof(sess->buf_non_comv));
	bzero(&sess->buf_line, sizeof(sess->buf_line));
	bzero(sess->buf_bs, sizeof(sess->buf_bs));
	sess->sz_persist = 0u;
	sess->sz_bin = 0u;
	sess->sz_comv = 0u;
	sess->sz_non_comv = 0u;
	sess->sz_line = 0u;
	sess->sz_bs_each = 0u;
	sess->in_iova_blk_start = 0u;
	sess->in_iova_blk_cnt = 0u;
	sess->bs_free_mask = 0u;

	if (unmap_smmu) {
		az_in_pool_smmu_unmap_locked(dst);
	}
	if (dst->iova_blk_cnt > 0u) {
		az_vdec_iova_free_locked(dst->iova_blk_start, dst->iova_blk_cnt);
		dst->iova_blk_start = 0u;
		dst->iova_blk_cnt = 0u;
	}
}

static void
az_vdec_install_in_pool_locked(struct az_vdec_session *sess, const struct az_vdec_in_pool *src)
{
	sess->in_ready = src->ready;
	sess->in_codec = src->codec;
	sess->in_alloc_w = src->alloc_w;
	sess->in_alloc_h = src->alloc_h;
	sess->buf_persist = src->buf_persist;
	sess->buf_bin = src->buf_bin;
	sess->buf_comv = src->buf_comv;
	sess->buf_non_comv = src->buf_non_comv;
	sess->buf_line = src->buf_line;
	for (uint32_t i = 0; i < AZ_VDEC_BS_SLOTS; i++) {
		sess->buf_bs[i] = src->buf_bs[i];
	}
	sess->sz_persist = src->sz_persist;
	sess->sz_bin = src->sz_bin;
	sess->sz_comv = src->sz_comv;
	sess->sz_non_comv = src->sz_non_comv;
	sess->sz_line = src->sz_line;
	sess->sz_bs_each = src->sz_bs_each;
	sess->in_iova_blk_start = src->iova_blk_start;
	sess->in_iova_blk_cnt = src->iova_blk_cnt;
	sess->bs_free_mask = (1u << AZ_VDEC_BS_SLOTS) - 1u;
}

static void
az_vdec_detach_out_pool_locked(struct az_vdec_session *sess, struct az_vdec_out_pool *dst, bool unmap_smmu)
{
	while (sess->copyout_inflight > 0u && !az_vpu_leaving) {
		uint64_t dl;
		clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
		(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&sess->wait_ev,
		    THREAD_UNINT, dl);
	}
	bzero(dst, sizeof(*dst));
	sess->done_head = 0u;
	sess->done_tail = 0u;
	sess->done_count = 0u;
	if (!sess->out_ready) {
		sess->dpb_cnt = 0u;
		sess->raw_cnt = 0u;
		return;
	}
	dst->ready = true;
	dst->is_10bit = sess->out_is_10bit;
	dst->alloc_w = sess->out_alloc_w;
	dst->alloc_h = sess->out_alloc_h;
	dst->sz_dpb_each = sess->sz_dpb_each;
	dst->dpb_alloc_cnt = sess->dpb_alloc_cnt;
	dst->sz_raw_each = sess->sz_raw_each;
	dst->raw_alloc_cnt = sess->raw_alloc_cnt;
	dst->iova_blk_start = sess->out_iova_blk_start;
	dst->iova_blk_cnt = sess->out_iova_blk_cnt;
	for (uint32_t i = 0; i < AZ_VDEC_MAX_DPB_SLOTS; i++) {
		dst->buf_dpb[i] = sess->buf_dpb[i];
	}
	for (uint32_t i = 0; i < AZ_VDEC_MAX_RAW_SLOTS; i++) {
		dst->buf_raw[i] = sess->buf_raw[i];
	}

	sess->out_ready = false;
	sess->out_is_10bit = false;
	sess->out_alloc_w = 0u;
	sess->out_alloc_h = 0u;
	bzero(sess->buf_dpb, sizeof(sess->buf_dpb));
	bzero(sess->buf_raw, sizeof(sess->buf_raw));
	sess->sz_dpb_each = 0u;
	sess->dpb_alloc_cnt = 0u;
	sess->dpb_cnt = 0u;
	sess->sz_raw_each = 0u;
	sess->raw_alloc_cnt = 0u;
	sess->raw_cnt = 0u;
	sess->raw_need = 0u;
	sess->out_iova_blk_start = 0u;
	sess->out_iova_blk_cnt = 0u;

	if (unmap_smmu) {
		az_out_pool_smmu_unmap_locked(dst);
	}
	if (dst->iova_blk_cnt > 0u) {
		az_vdec_iova_free_locked(dst->iova_blk_start, dst->iova_blk_cnt);
		dst->iova_blk_start = 0u;
		dst->iova_blk_cnt = 0u;
	}
}

static void
az_vdec_install_out_pool_locked(struct az_vdec_session *sess, const struct az_vdec_out_pool *src,
    uint32_t dpb_use, uint32_t raw_use, uint32_t raw_need, uint32_t y_stride, uint32_t scan_y)
{
	sess->out_ready = src->ready;
	sess->out_is_10bit = src->is_10bit;
	sess->out_alloc_w = src->alloc_w;
	sess->out_alloc_h = src->alloc_h;
	sess->sz_dpb_each = src->sz_dpb_each;
	sess->dpb_alloc_cnt = src->dpb_alloc_cnt;
	sess->dpb_cnt = dpb_use;
	sess->sz_raw_each = src->sz_raw_each;
	sess->raw_alloc_cnt = src->raw_alloc_cnt;
	sess->raw_cnt = raw_use;
	sess->raw_need = raw_need;
	sess->out_iova_blk_start = src->iova_blk_start;
	sess->out_iova_blk_cnt = src->iova_blk_cnt;
	sess->y_stride = y_stride;
	sess->scan_y = scan_y;
	for (uint32_t i = 0; i < AZ_VDEC_MAX_DPB_SLOTS; i++) {
		sess->buf_dpb[i] = src->buf_dpb[i];
	}
	for (uint32_t i = 0; i < AZ_VDEC_MAX_RAW_SLOTS; i++) {
		sess->buf_raw[i] = src->buf_raw[i];
	}
}

static bool
az_vdec_in_pool_try_reuse_locked(struct az_vdec_session *sess, uint32_t codec, uint32_t w, uint32_t h)
{
	uint32_t need_persist = 0u, need_bin = 0u, need_comv = 0u;
	uint32_t need_non_comv = 0u, need_line = 0u, need_bs = 0u;

	if (!sess->in_ready || sess->in_codec != codec) {
		return false;
	}
	(void)az_in_pool_calc_sizes(codec, w, h, NULL, NULL,
	    &need_persist, &need_bin, &need_comv, &need_non_comv, &need_line, &need_bs);

	if (sess->sz_persist < need_persist || sess->sz_bin < need_bin ||
	    sess->sz_comv < need_comv || sess->sz_non_comv < need_non_comv ||
	    sess->sz_line < need_line || sess->sz_bs_each < need_bs) {
		return false;
	}
	/* 仅清零 ~400 KiB 固件持久化缓冲，彻底杜绝旧会话状态残留且耗时 <25 us */
	az_segbuf_zero_and_sync(&sess->buf_persist);
	sess->bs_free_mask = (1u << AZ_VDEC_BS_SLOTS) - 1u;
	az_vdec_in_pool_hits++;
	return true;
}

static bool
az_vdec_out_pool_try_reuse_locked(struct az_vdec_session *sess, bool is_10bit,
    uint32_t dpb_cnt, uint32_t raw_cnt,
    uint32_t sz_dpb_each, uint32_t raw_need, uint32_t sz_raw_each, uint32_t y_stride, uint32_t scan_y)
{
	if (!sess->out_ready || sess->out_is_10bit != is_10bit || sess->op_started || sess->copyout_inflight > 0u) {
		return false;
	}
	if (sess->dpb_alloc_cnt < dpb_cnt || sess->raw_alloc_cnt < raw_cnt ||
	    sess->sz_dpb_each < sz_dpb_each || sess->sz_raw_each < sz_raw_each) {
		return false;
	}
	sess->dpb_cnt = dpb_cnt;
	sess->raw_cnt = raw_cnt;
	sess->raw_need = raw_need;
	sess->y_stride = y_stride;
	sess->scan_y = scan_y;
	sess->done_head = 0u;
	sess->done_tail = 0u;
	sess->done_count = 0u;
	az_vdec_out_pool_hits++;
	return true;
}

static bool
az_vdec_has_kept_pools_locked(void)
{
	for (uint32_t i = 0; i < HAKIOS_VDEC_MAX_SESSIONS; i++) {
		if (!az_sessions[i].fd_open && !az_sessions[i].sess_active && az_sessions[i].pool_kept) {
			return true;
		}
	}
	return false;
}

static bool
az_vdec_evict_one_kept_locked(bool expired_only, uint64_t now, uint32_t exclude_slot,
    struct az_vdec_in_pool *reap_in, struct az_vdec_out_pool *reap_out, bool unmap_smmu)
{
	uint32_t victim = HAKIOS_VDEC_MAX_SESSIONS;
	uint64_t oldest = ~0ULL;

	bzero(reap_in, sizeof(*reap_in));
	bzero(reap_out, sizeof(*reap_out));
	for (uint32_t i = 0; i < HAKIOS_VDEC_MAX_SESSIONS; i++) {
		struct az_vdec_session *s = &az_sessions[i];
		if (i == exclude_slot || s->fd_open || s->sess_active || !s->pool_kept ||
		    s->open_in_progress || s->psc_in_progress) {
			continue;
		}
		if (expired_only) {
			uint64_t age_ns = 0ULL;
			if (now > s->kept_since) {
				absolutetime_to_nanoseconds(now - s->kept_since, &age_ns);
			}
			if (age_ns < AZ_VDEC_KEPT_TTL_MS * NSEC_PER_MSEC) {
				continue;
			}
		}
		if (s->kept_since < oldest) {
			oldest = s->kept_since;
			victim = i;
		}
	}
	if (victim >= HAKIOS_VDEC_MAX_SESSIONS) {
		return false;
	}
	az_sessions[victim].pool_kept = false;
	az_sessions[victim].kept_since = 0ULL;
	az_vdec_detach_out_pool_locked(&az_sessions[victim], reap_out, unmap_smmu);
	az_vdec_detach_in_pool_locked(&az_sessions[victim], reap_in, unmap_smmu);
	return true;
}

static void
az_vdec_reset_runtime_fields_locked(struct az_vdec_session *sess)
{
	sess->sess_active = false;
	sess->ip_started = false;
	sess->op_started = false;
	sess->psc_pending = false;
	sess->draining = false;
	sess->got_eos = false;
	sess->got_error = false;
	sess->err_code = 0u;
	sess->hfi_sid = 0u;
	sess->ack_open = false;
	sess->ack_start_ip = false;
	sess->ack_start_op = false;
	sess->ack_resume = false;
	sess->ack_drain = false;
	sess->ack_stop_ip = false;
	sess->ack_stop_op = false;
	sess->ack_close = false;
	sess->codec = 0u;
	sess->decode_order = false;
	sess->allow_10bit = false;
	sess->stream_is_10bit = false;
	sess->info_log_cnt = 0u;
	sess->cfg_w = 0u;
	sess->cfg_h = 0u;
	sess->det_w = 0u;
	sess->det_h = 0u;
	sess->crop_x = 0u;
	sess->crop_y = 0u;
	sess->crop_w = 0u;
	sess->crop_h = 0u;
	sess->y_stride = 0u;
	sess->scan_y = 0u;
	sess->color_range = 0u;
	sess->bs_res = 0u;
	sess->crop_lo = 0u;
	sess->crop_hi = 0u;
	sess->bit_depth = 0u;
	sess->coded_frames = 0u;
	sess->fw_min_out = 0u;
	sess->poc_type = 0u;
	sess->color_info = 0u;
	sess->profile = 0u;
	sess->level = 0u;
	sess->tier = 0u;
	sess->csd_buf = NULL;
	sess->csd_len = 0u;
	sess->csd_sent = false;
	sess->bs_free_mask = sess->in_ready ? ((1u << AZ_VDEC_BS_SLOTS) - 1u) : 0u;
	sess->bs_inflight = 0u;
	sess->copyout_inflight = 0u;
	sess->reset_gen = 0u;
	sess->cookie_seq = 0ULL;
	bzero(sess->tags, sizeof(sess->tags));
	sess->done_head = 0u;
	sess->done_tail = 0u;
	sess->done_count = 0u;
	sess->frames_submitted = 0ULL;
	sess->frames_dequeued = 0ULL;
	sess->bs_done_cnt = 0ULL;
	sess->raw_rx_cnt = 0ULL;
	sess->copy_total_ns = 0ULL;
	sess->ios_fast_frames = 0ULL;
	sess->raw_zc_frames = 0ULL;
}

static bool
az_vdec_send_input_config_and_start_locked(struct az_vdec_session *sess)
{
	uint32_t sid = sess->hfi_sid;
	uint32_t hfi_codec = (sess->codec == HAKIOS_VDEC_CODEC_HEVC) ? AZ_HFI_CODEC_DEC_HEVC : AZ_HFI_CODEC_DEC_AVC;
	/* 故意设为与真实流不同的合法探针分辨率 + min_out=1，确保首帧 IDR 100% 触发固件 PSC 回报真实裁剪与 DPB */
	uint32_t probe_w = (sess->cfg_w == 192u && sess->cfg_h == 192u) ? 256u : 192u;
	uint32_t probe_h = (sess->cfg_w == 192u && sess->cfg_h == 192u) ? 256u : 192u;
	uint32_t def_hdr = 0u;
	uint32_t crop[2] = { 0u, 0u };
	uint32_t host_max_cnt = AZ_HFI_HOST_MAX_BUFS;
	uint32_t work_stage = (sess->cfg_w * sess->cfg_h < 1280u * 720u) ? AZ_HFI_STAGE_1 : AZ_HFI_STAGE_2;
	uint32_t work_pipe = AZ_HFI_PIPE_SM8550;
	uint32_t start_rap = 1u;
	uint32_t num_comv = 0u;
	uint32_t sub_ip_prop[2] = { AZ_HFI_MODE_PROPERTY, AZ_HFI_PROP_NO_OUTPUT };

	sess->bs_res = (probe_w << 16) | probe_h;
	sess->crop_lo = 0u;
	sess->crop_hi = 0u;
	sess->bit_depth = (8u << 16) | 8u;
	sess->coded_frames = 1u;
	sess->fw_min_out = 1u;
	sess->poc_type = 0u;
	sess->color_info = AZ_HFI_COLOR_INFO_DEFAULT;
	sess->profile = (sess->codec == HAKIOS_VDEC_CODEC_HEVC) ? 0u : 4u;
	sess->level = (sess->codec == HAKIOS_VDEC_CODEC_HEVC) ? 12u : 15u;
	sess->tier = 1u;

	sess->ack_open = false;
	if (!az_hfi_send_sess_pkt(0u, AZ_HFI_CMD_OPEN, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
	    AZ_HFI_PAY_U32, AZ_HFI_PORT_NONE, &sid, 4u) ||
	    !az_vdec_wait_flag_locked(sess, &sess->ack_open, 500u)) {
		return false;
	}

	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CODEC, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
	    AZ_HFI_PORT_NONE, &hfi_codec, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_DEC_DEFAULT_HDR, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_BITSTREAM, &def_hdr, 4u);

	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_BITSTREAM, &sess->bs_res, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_HF_NONE, AZ_HFI_PAY_64_PACKED,
	    AZ_HFI_PORT_BITSTREAM, crop, 8u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BIT_DEPTH, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_BITSTREAM, &sess->bit_depth, 4u);
	if (sess->codec == HAKIOS_VDEC_CODEC_H264) {
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CODED_FRAMES, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &sess->coded_frames, 4u);
	}
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_BITSTREAM, &sess->fw_min_out, 4u);
	if (sess->codec == HAKIOS_VDEC_CODEC_H264) {
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_POC_TYPE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &sess->poc_type, 4u);
	}
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PROFILE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
	    AZ_HFI_PORT_BITSTREAM, &sess->profile, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_LEVEL, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
	    AZ_HFI_PORT_BITSTREAM, &sess->level, 4u);
	if (sess->codec == HAKIOS_VDEC_CODEC_HEVC) {
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_TIER, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
		    AZ_HFI_PORT_BITSTREAM, &sess->tier, 4u);
	}
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COLOR_INFO, AZ_HFI_HF_NONE, AZ_HFI_PAY_32_PACKED,
	    AZ_HFI_PORT_BITSTREAM, &sess->color_info, 4u);

	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_HOST_MAX_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_BITSTREAM, &host_max_cnt, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_STAGE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_NONE, &work_stage, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PIPE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_NONE, &work_pipe, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_DEC_START_RAP, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_BITSTREAM, &start_rap, 4u);
	if (sess->decode_order) {
		uint32_t dec_order = 1u;
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_DECODE_ORDER, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_BITSTREAM, &dec_order, 4u);
	}

	/* 挂入 PERSIST + BIN / COMV / NON_COMV / LINE 内部缓冲（分块 <=16MiB 经 SMMU 拼成连续 IOVA） */
	(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_NONE, AZ_HFI_BUF_PERSIST, 0u,
	    AZ_IOVA_BASE + sess->buf_persist.iova_off, sess->sz_persist, 0u, 0ULL);
	(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_BIN, 0u,
	    AZ_IOVA_BASE + sess->buf_bin.iova_off, sess->sz_bin, 0u, 0ULL);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COMV_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_BITSTREAM, &num_comv, 4u);
	(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_COMV, 0u,
	    AZ_IOVA_BASE + sess->buf_comv.iova_off, sess->sz_comv, 0u, 0ULL);
	(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_NON_COMV, 0u,
	    AZ_IOVA_BASE + sess->buf_non_comv.iova_off, sess->sz_non_comv, 0u, 0ULL);
	(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_LINE, 0u,
	    AZ_IOVA_BASE + sess->buf_line.iova_off, sess->sz_line, 0u, 0ULL);

	if (sess->codec == HAKIOS_VDEC_CODEC_HEVC) {
		uint32_t sub_psc_hevc[9] = {
			AZ_HFI_MODE_PSC,
			AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_PROP_BIT_DEPTH,
			AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_PROP_PROFILE, AZ_HFI_PROP_LEVEL,
			AZ_HFI_PROP_TIER, AZ_HFI_PROP_COLOR_INFO
		};
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_BITSTREAM, sub_psc_hevc, (uint32_t)sizeof(sub_psc_hevc));
	} else {
		uint32_t sub_psc_avc[10] = {
			AZ_HFI_MODE_PSC,
			AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_PROP_BIT_DEPTH,
			AZ_HFI_PROP_CODED_FRAMES, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_PROP_POC_TYPE,
			AZ_HFI_PROP_PROFILE, AZ_HFI_PROP_LEVEL, AZ_HFI_PROP_COLOR_INFO
		};
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_BITSTREAM, sub_psc_avc, (uint32_t)sizeof(sub_psc_avc));
	}
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
	    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_BITSTREAM, sub_ip_prop, (uint32_t)sizeof(sub_ip_prop));

	sess->ack_start_ip = false;
	if (!az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_START, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
	    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u) ||
	    !az_vdec_wait_flag_locked(sess, &sess->ack_start_ip, 500u)) {
		return false;
	}
	sess->ip_started = true;
	return true;
}

static void
az_vdec_handle_psc_locked(struct az_vdec_session *sess)
{
	uint32_t sid = sess->hfi_sid;
	uint32_t det_w = (sess->bs_res >> 16) & 0xffffu;
	uint32_t det_h = sess->bs_res & 0xffffu;
	uint32_t luma_bd = (sess->bit_depth >> 16) & 0xffffu;
	uint32_t chroma_bd = sess->bit_depth & 0xffffu;
	uint32_t c_left = (sess->crop_lo >> 16) & 0xffffu;
	uint32_t c_top = sess->crop_lo & 0xffffu;
	uint32_t c_right = (sess->crop_hi >> 16) & 0xffffu;
	uint32_t c_bot = sess->crop_hi & 0xffffu;
	uint32_t opb_en = 1u;
	uint32_t hfi_fmt = AZ_HFI_FMT_NV12;
	uint32_t work_stage, work_pipe = AZ_HFI_PIPE_SM8550;
	uint32_t resume_arg = AZ_HFI_CMD_SETTINGS_CHANGE;
	uint32_t crop_pair[2] = { sess->crop_lo, sess->crop_hi };
	uint32_t stride_packed[2];
	struct az_vdec_out_plan plan;
	struct az_vdec_pool_reap *psc_sc = NULL;
	bool is_10bit = false;
	bool pool_hit = false;

	if (sess->psc_in_progress) {
		return;
	}
	sess->psc_pending = false;
	sess->psc_in_progress = true;

	/* 分辨率与位深安全护栏：仅当会话显式开启 ALLOW_10BIT 且为 HEVC 10/10-bit 时启用 P010 硬解，其余仍优雅退回软解 */
	if (det_w < HAKIOS_VDEC_MIN_DIM || det_w > HAKIOS_VDEC_MAX_DIM ||
	    det_h < HAKIOS_VDEC_MIN_DIM || det_h > HAKIOS_VDEC_MAX_DIM ||
	    !az_vdec_bit_depth_supported(sess->codec, sess->allow_10bit, luma_bd, chroma_bd, &is_10bit)) {
		az_log("AdrenoZero-VPU: vdec[%u] PSC reject unsupported stream %ux%u bd=%u/%u allow10=%d\n",
		    sess->slot, det_w, det_h, luma_bd, chroma_bd, (int)sess->allow_10bit);
		sess->got_error = true;
		sess->err_code = 0x04000008u;
		goto out_done;
	}

	/* 若为播放中途动态分辨率切换 (DRC)，先清 op_started 防退还空帧重挂，再安全停输出口并等待在途 copyout 结束 */
	if (sess->op_started) {
		sess->op_started = false;
		sess->ack_stop_op = false;
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_STOP,
		    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
		    AZ_HFI_PAY_NONE, AZ_HFI_PORT_RAW, NULL, 0u);
		(void)az_vdec_wait_flag_locked(sess, &sess->ack_stop_op, 400u);
		while (sess->copyout_inflight > 0u && !az_vpu_leaving) {
			uint64_t dl;
			clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
			(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&sess->wait_ev,
			    THREAD_UNINT, dl);
		}
		sess->done_head = 0u;
		sess->done_tail = 0u;
		sess->done_count = 0u;
	}
	/* r883: DRC/PSC 在 op_started==false 且分配新 out_pool IOVA 前即释放旧 ZC 池，防 IOVA 耗尽与并发 bind_raw 竞态 */
	if (sess->copyout_inflight == 0u && (sess->zc_bound || sess->zc_cnt > 0u || sess->zc_iova_blk_cnt > 0u)) {
		void *zc_drops[HAKIOS_VDEC_MAX_ZC_SURFACES];
		uint32_t zc_ndrop = az_vdec_zc_unbind_locked(sess, zc_drops);
		if (zc_ndrop > 0u) {
			lck_mtx_unlock(&az_vdec_mtx);
			az_vdec_zc_drop_handles_unlocked(zc_drops, zc_ndrop);
			lck_mtx_lock(&az_vdec_mtx);
		}
	}

	/* 检查预配输入缓冲是否覆盖检测到的真实分辨率；若超出则报错让上层按真实尺寸重建会话 */
	if (det_w > sess->in_alloc_w || det_h > sess->in_alloc_h) {
		if (az_calc_bin_sz(sess->codec, det_w, det_h) > sess->sz_bin ||
		    az_calc_comv_sz(sess->codec, det_w, det_h) > sess->sz_comv ||
		    az_calc_non_comv_sz(sess->codec, det_w, det_h) > sess->sz_non_comv ||
		    az_calc_line_sz(sess->codec, det_w, det_h) > sess->sz_line) {
			az_log("AdrenoZero-VPU: vdec[%u] PSC dims %ux%u exceed pre-alloc %ux%u\n",
			    sess->slot, det_w, det_h, sess->in_alloc_w, sess->in_alloc_h);
			sess->got_error = true;
			sess->err_code = 0x04000005u;
			goto out_done;
		}
	}

	if (!az_vdec_plan_out_pool(det_w, det_h, sess->fw_min_out, is_10bit,
	    AZ_VDEC_MAX_DPB_SLOTS, AZ_VDEC_MAX_RAW_SLOTS, &plan)) {
		az_log("AdrenoZero-VPU: vdec[%u] out_pool exceeds cap (%ux%u %s min_out=%u)\n",
		    sess->slot, det_w, det_h, is_10bit ? "P010" : "NV12", sess->fw_min_out);
		sess->got_error = true;
		sess->err_code = 0x04000005u;
		goto out_done;
	}

	sess->stream_is_10bit = is_10bit;
	sess->det_w = det_w;
	sess->det_h = det_h;
	sess->crop_x = (c_left < det_w) ? c_left : 0u;
	sess->crop_y = (c_top < det_h) ? c_top : 0u;
	sess->crop_w = (det_w > sess->crop_x + c_right) ? (det_w - sess->crop_x - c_right) : det_w;
	sess->crop_h = (det_h > sess->crop_y + c_bot) ? (det_h - sess->crop_y - c_bot) : det_h;
	sess->color_range = az_vdec_pack_color_meta(sess->color_info, is_10bit, sess->allow_10bit);

	/* 优先零开销命中本槽同位深热缓存 out_pool；未命中则在锁外完成旧池释放与新池 kmem_alloc */
	if (az_vdec_out_pool_try_reuse_locked(sess, is_10bit, plan.dpb_cnt, plan.raw_cnt,
	    plan.sz_dpb_each, plan.raw_need, plan.sz_raw_each, plan.stride_bytes, plan.scan_y)) {
		pool_hit = true;
	} else {
		uint32_t slot = sess->slot;
		uint32_t enter_gen = sess->reset_gen;
		uint32_t enter_sid = sess->hfi_sid;
		uint64_t out_total = plan.total_out_bytes;
		uint32_t out_blk_start = 0u, out_blk_cnt = 0u;
		bool iova_ok = false;
		bool alloc_ok;

		/* 锁外堆分配 ~7.2 KiB 池暂存对，彻底消除 XNU 16 KiB 内核栈溢出 */
		lck_mtx_unlock(&az_vdec_mtx);
		psc_sc = (struct az_vdec_pool_reap *)kalloc_data(sizeof(*psc_sc), Z_WAITOK | Z_ZERO);
		lck_mtx_lock(&az_vdec_mtx);
		if (psc_sc == NULL) {
			sess->got_error = true;
			sess->err_code = 0x04000005u;
			goto out_done;
		}
		if (az_vpu_leaving || !sess->sess_active ||
		    sess->hfi_sid != enter_sid || sess->reset_gen != enter_gen || sess->got_error) {
			goto out_done;
		}

		az_vdec_detach_out_pool_locked(sess, &psc_sc->out, true);
		if (psc_sc->out.ready) {
			lck_mtx_unlock(&az_vdec_mtx);
			az_out_pool_kfree_unlocked(&psc_sc->out);
			lck_mtx_lock(&az_vdec_mtx);
			if (az_vpu_leaving || !sess->sess_active ||
			    sess->hfi_sid != enter_sid || sess->reset_gen != enter_gen || sess->got_error) {
				goto out_done;
			}
		}

		for (uint32_t evict_try = 0u; evict_try <= HAKIOS_VDEC_MAX_SESSIONS; evict_try++) {
			if (az_vdec_iova_alloc_locked(out_total, &out_blk_start, &out_blk_cnt)) {
				iova_ok = true;
				break;
			}
			if (!az_vdec_evict_one_kept_locked(false, 0ULL, slot, &psc_sc->in, &psc_sc->out, true)) {
				break;
			}
			lck_mtx_unlock(&az_vdec_mtx);
			az_out_pool_kfree_unlocked(&psc_sc->out);
			az_in_pool_kfree_unlocked(&psc_sc->in);
			lck_mtx_lock(&az_vdec_mtx);
			if (az_vpu_leaving || !sess->sess_active ||
			    sess->hfi_sid != enter_sid || sess->reset_gen != enter_gen || sess->got_error) {
				goto out_done;
			}
		}
		if (!iova_ok) {
			az_log("AdrenoZero-VPU: vdec[%u] SMMU IOVA pool exhausted for out_pool (%llu MB, used=%u/%u blks)\n",
			    slot, (unsigned long long)(out_total >> 20), az_vdec_iova_used_blks, AZ_VDEC_IOVA_BLK_COUNT);
			sess->got_error = true;
			sess->err_code = 0x04000005u;
			goto out_done;
		}
		lck_mtx_unlock(&az_vdec_mtx);

		alloc_ok = az_out_pool_kalloc_unlocked(&psc_sc->out, slot,
		    az_vdec_iova_blk_to_off(out_blk_start), out_blk_start, out_blk_cnt,
		    det_w, det_h, is_10bit, plan.dpb_cnt, plan.raw_cnt, plan.sz_dpb_each, plan.sz_raw_each);

		lck_mtx_lock(&az_vdec_mtx);
		if (!alloc_ok || az_vpu_leaving || !sess->sess_active ||
		    sess->hfi_sid != enter_sid || sess->reset_gen != enter_gen || sess->got_error) {
			az_vdec_iova_free_locked(out_blk_start, out_blk_cnt);
			if (alloc_ok) {
				lck_mtx_unlock(&az_vdec_mtx);
				az_out_pool_kfree_unlocked(&psc_sc->out);
				lck_mtx_lock(&az_vdec_mtx);
			}
			if (sess->sess_active && sess->hfi_sid == enter_sid && sess->reset_gen == enter_gen && !alloc_ok) {
				sess->got_error = true;
				sess->err_code = 0x04000005u;
			}
			goto out_done;
		}
		if (!az_out_pool_smmu_map_locked(&psc_sc->out)) {
			az_vdec_iova_free_locked(out_blk_start, out_blk_cnt);
			lck_mtx_unlock(&az_vdec_mtx);
			az_out_pool_kfree_unlocked(&psc_sc->out);
			lck_mtx_lock(&az_vdec_mtx);
			sess->got_error = true;
			sess->err_code = 0x04000005u;
			goto out_done;
		}
		az_vdec_install_out_pool_locked(sess, &psc_sc->out, plan.dpb_cnt, plan.raw_cnt, plan.raw_need,
		    plan.stride_bytes, plan.scan_y);
	}

	/* CRITICAL: HFI_PROP_LINEAR_STRIDE_SCANLINE 传像素步长 ALIGN(w,128)，绝非字节步长 ALIGN(w*2,256) */
	hfi_fmt = plan.hfi_color_fmt;
	az_vdec_pack_linear_stride(plan.hfi_stride_pix, plan.scan_y, stride_packed);
	work_stage = (det_w * det_h < 1280u * 720u) ? AZ_HFI_STAGE_1 : AZ_HFI_STAGE_2;

	/* 严格遵循 r414 实机全绿序：OPB/(NV12|P010)/STRIDE -> STAGE/PIPE -> RESUME(DRC) -> OPSC+START(RAW) -> 挂 DPB/RAW */
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_OPB_ENABLE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_RAW, &opb_en, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COLOR_FORMAT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32_ENUM,
	    AZ_HFI_PORT_RAW, &hfi_fmt, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_LINEAR_STRIDE, AZ_HFI_HF_NONE, AZ_HFI_PAY_64_PACKED,
	    AZ_HFI_PORT_RAW, stride_packed, 8u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_STAGE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_NONE, &work_stage, 4u);
	(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PIPE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
	    AZ_HFI_PORT_NONE, &work_pipe, 4u);

	sess->ack_resume = false;
	if (!az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_RESUME, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
	    AZ_HFI_PAY_U32, AZ_HFI_PORT_BITSTREAM, &resume_arg, 4u) ||
	    !az_vdec_wait_flag_locked(sess, &sess->ack_resume, 500u)) {
		sess->got_error = true;
		goto out_done;
	}

	if (sess->codec == HAKIOS_VDEC_CODEC_HEVC) {
		uint32_t sub_op_hevc[9] = {
			AZ_HFI_MODE_PSC,
			AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_PROP_BIT_DEPTH,
			AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_PROP_PROFILE, AZ_HFI_PROP_LEVEL,
			AZ_HFI_PROP_TIER, AZ_HFI_PROP_COLOR_INFO
		};
		uint32_t sub_prop_hevc[2] = { AZ_HFI_MODE_PROPERTY, AZ_HFI_PROP_PICTURE_TYPE };
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_RAW, sub_op_hevc, (uint32_t)sizeof(sub_op_hevc));
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->bs_res, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_HF_NONE, AZ_HFI_PAY_64_PACKED,
		    AZ_HFI_PORT_RAW, crop_pair, 8u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BIT_DEPTH, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->bit_depth, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->fw_min_out, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PROFILE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->profile, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_LEVEL, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->level, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_TIER, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->tier, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COLOR_INFO, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->color_info, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_RAW, sub_prop_hevc, (uint32_t)sizeof(sub_prop_hevc));
	} else {
		uint32_t sub_op_avc[10] = {
			AZ_HFI_MODE_PSC,
			AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_PROP_BIT_DEPTH,
			AZ_HFI_PROP_CODED_FRAMES, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_PROP_POC_TYPE,
			AZ_HFI_PROP_PROFILE, AZ_HFI_PROP_LEVEL, AZ_HFI_PROP_COLOR_INFO
		};
		uint32_t sub_prop_avc[3] = { AZ_HFI_MODE_PROPERTY, AZ_HFI_PROP_PICTURE_TYPE, AZ_HFI_PROP_CABAC_SESSION };
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_RAW, sub_op_avc, (uint32_t)sizeof(sub_op_avc));
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BS_RESOLUTION, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->bs_res, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CROP_OFFSETS, AZ_HFI_HF_NONE, AZ_HFI_PAY_64_PACKED,
		    AZ_HFI_PORT_RAW, crop_pair, 8u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_BIT_DEPTH, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->bit_depth, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_CODED_FRAMES, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->coded_frames, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_MIN_OUT_COUNT, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->fw_min_out, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_POC_TYPE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->poc_type, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_PROFILE, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->profile, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_LEVEL, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->level, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_PROP_COLOR_INFO, AZ_HFI_HF_NONE, AZ_HFI_PAY_U32,
		    AZ_HFI_PORT_RAW, &sess->color_info, 4u);
		(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_SUBSCRIBE_MODE, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
		    AZ_HFI_PAY_U32_ARRAY, AZ_HFI_PORT_RAW, sub_prop_avc, (uint32_t)sizeof(sub_prop_avc));
	}

	sess->ack_start_op = false;
	if (!az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_START, AZ_HFI_HF_RESP | AZ_HFI_HF_INTR,
	    AZ_HFI_PAY_NONE, AZ_HFI_PORT_RAW, NULL, 0u) ||
	    !az_vdec_wait_flag_locked(sess, &sess->ack_start_op, 500u)) {
		sess->got_error = true;
		goto out_done;
	}
	sess->op_started = true;

	for (uint32_t i = 0; i < sess->dpb_cnt; i++) {
		(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_RAW, AZ_HFI_BUF_DPB, i,
		    AZ_IOVA_BASE + sess->buf_dpb[i].iova_off, sess->sz_dpb_each, 0u, 0ULL);
	}
	for (uint32_t i = 0; i < sess->raw_cnt; i++) {
		sess->raw_zc_slot[i] = 0u;
		(void)az_hfi_send_buf_cmd(sid, AZ_HFI_PORT_RAW, AZ_HFI_BUF_RAW, i,
		    AZ_IOVA_BASE + sess->buf_raw[i].iova_off, sess->raw_need, 0u, 0ULL);
	}
	az_log("AdrenoZero-VPU: vdec[%u] PSC %s %ux%u crop=%ux%u(+%u,%u) fmt=%s stride=%uB(%upx) dpb=%u raw=%u range=%s ci=%#x order=%s pool=%s\n",
	    sess->slot, (sess->codec == HAKIOS_VDEC_CODEC_HEVC) ? "HEVC" : "H264",
	    det_w, det_h, sess->crop_w, sess->crop_h, sess->crop_x, sess->crop_y,
	    is_10bit ? "P010" : "NV12", sess->y_stride, plan.hfi_stride_pix,
	    sess->dpb_cnt, sess->raw_cnt, ((sess->color_range & HAKIOS_VDEC_RANGE_MASK) == HAKIOS_VDEC_RANGE_FULL) ? "full" : "video",
	    sess->color_info, sess->decode_order ? "dec" : "disp", pool_hit ? "hit" : "cold");

out_done:
	if (psc_sc != NULL) {
		lck_mtx_unlock(&az_vdec_mtx);
		kfree_data(psc_sc, sizeof(*psc_sc));
		lck_mtx_lock(&az_vdec_mtx);
		psc_sc = NULL;
	}
	sess->psc_in_progress = false;
	thread_wakeup((event_t)&sess->wait_ev);
}

static void
az_vdec_teardown_sess_locked(struct az_vdec_session *sess,
    struct az_vdec_in_pool *reap_in, struct az_vdec_out_pool *reap_out, bool allow_keep)
{
	bool had_err = sess->got_error;

	bzero(reap_in, sizeof(*reap_in));
	bzero(reap_out, sizeof(*reap_out));

	if (sess->sess_active) {
		uint32_t sid = sess->hfi_sid;
		bool was_ip = sess->ip_started;
		bool was_op = sess->op_started;
		uint32_t rem_done = sess->done_count;

		/* 发 STOP 前立即清 op_started/ip_started 并递增 reset_gen，彻底杜绝退还 RAW 重挂 port=2 报 0x4000004 */
		sess->ip_started = false;
		sess->op_started = false;
		sess->got_error = false;
		sess->reset_gen++;
		thread_wakeup((event_t)&sess->wait_ev);

		/* 等待任何正在锁外分配 out_pool 的并发 PSC 安全退出，杜绝 teardown 与 PSC 竞态 */
		while (sess->psc_in_progress && !az_vpu_leaving) {
			uint64_t dl;
			clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
			(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&sess->wait_ev,
			    THREAD_UNINT, dl);
		}

		if (az_hfi_ready && !az_vpu_power_collapsed && sid != 0u) {
			if (was_ip) {
				sess->ack_stop_ip = false;
				(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_STOP,
				    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
				    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u);
				(void)az_vdec_wait_flag_locked(sess, &sess->ack_stop_ip, 250u);
			}
			if (was_op) {
				sess->ack_stop_op = false;
				(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_STOP,
				    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
				    AZ_HFI_PAY_NONE, AZ_HFI_PORT_RAW, NULL, 0u);
				(void)az_vdec_wait_flag_locked(sess, &sess->ack_stop_op, 250u);
			}
			sess->ack_close = false;
			(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_CLOSE,
			    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
			    AZ_HFI_PAY_NONE, AZ_HFI_PORT_NONE, NULL, 0u);
			(void)az_vdec_wait_flag_locked(sess, &sess->ack_close, 250u);
		}
		uint64_t copy_avg_us = (sess->frames_dequeued > 0ULL) ?
		    ((sess->copy_total_ns / sess->frames_dequeued) / 1000ULL) : 0ULL;
		az_log("AdrenoZero-VPU: vdec[%u] closed (%s %ux%u sub=%llu bs_rx=%llu raw_rx=%llu deq=%llu done_q=%u copy_us=%llu ios_fast=%llu raw_zc=%llu coh=%d err=%d)\n",
		    sess->slot, (sess->codec == HAKIOS_VDEC_CODEC_HEVC) ? "HEVC" : "H264",
		    sess->det_w ? sess->det_w : sess->cfg_w, sess->det_h ? sess->det_h : sess->cfg_h,
		    (unsigned long long)sess->frames_submitted, (unsigned long long)sess->bs_done_cnt,
		    (unsigned long long)sess->raw_rx_cnt, (unsigned long long)sess->frames_dequeued,
		    rem_done, (unsigned long long)copy_avg_us, (unsigned long long)sess->ios_fast_frames,
		    (unsigned long long)sess->raw_zc_frames, (int)az_vpu_dma_coherent, (int)had_err);
		sess->sess_active = false;
		if (az_vdec_active_cnt > 0u) {
			az_vdec_active_cnt--;
		}
	}
	sess->ip_started = false;
	sess->op_started = false;
	sess->psc_pending = false;
	sess->draining = false;
	sess->got_eos = false;
	sess->got_error = false;
	sess->hfi_sid = 0u;
	sess->done_head = 0u;
	sess->done_tail = 0u;
	sess->done_count = 0u;

	/* 等在途 copyin / copyout 全部归零后再决定热保留或摘出释放 */
	while ((sess->bs_inflight > 0u || sess->copyout_inflight > 0u) && !az_vpu_leaving) {
		uint64_t dl;
		clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
		(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&sess->wait_ev,
		    THREAD_UNINT, dl);
	}
	if (sess->copyout_inflight == 0u) {
		void *zc_drops[HAKIOS_VDEC_MAX_ZC_SURFACES];
		uint32_t zc_ndrop = az_vdec_zc_unbind_locked(sess, zc_drops);
		if (zc_ndrop > 0u) {
			lck_mtx_unlock(&az_vdec_mtx);
			az_vdec_zc_drop_handles_unlocked(zc_drops, zc_ndrop);
			lck_mtx_lock(&az_vdec_mtx);
		}
	}

	uint64_t in_pix = (uint64_t)sess->in_alloc_w * (uint64_t)sess->in_alloc_h;
	uint64_t out_pix = (uint64_t)sess->out_alloc_w * (uint64_t)sess->out_alloc_h;
	bool can_keep = allow_keep && !had_err && !az_vpu_leaving && sess->in_ready &&
	    in_pix <= AZ_VDEC_KEPT_MAX_PIXELS && (!sess->out_ready || out_pix <= AZ_VDEC_KEPT_MAX_PIXELS);

	if (can_keep) {
		uint32_t kept_cnt = 0u;
		for (uint32_t i = 0; i < HAKIOS_VDEC_MAX_SESSIONS; i++) {
			if (i != sess->slot && !az_sessions[i].fd_open && !az_sessions[i].sess_active &&
			    az_sessions[i].pool_kept) {
				kept_cnt++;
			}
		}
		if (kept_cnt >= AZ_VDEC_KEPT_MAX_SLOTS) {
			(void)az_vdec_evict_one_kept_locked(false, 0ULL, sess->slot, reap_in, reap_out, true);
		}
		sess->pool_kept = true;
		sess->kept_since = mach_absolute_time();
	} else {
		sess->pool_kept = false;
		sess->kept_since = 0ULL;
		az_vdec_detach_out_pool_locked(sess, reap_out, true);
		az_vdec_detach_in_pool_locked(sess, reap_in, true);
	}

	if (sess->csd_buf != NULL) {
		uint8_t *p = sess->csd_buf;
		uint32_t n = sess->csd_len;
		sess->csd_buf = NULL;
		sess->csd_len = 0u;
		kfree_data(p, n);
	}
	sess->csd_sent = false;
	thread_wakeup((event_t)&sess->wait_ev);
	thread_wakeup((event_t)&az_vdec_rx_wake);
}

/* ---- 0% 空闲唤醒 HFI 收包分派线程（硬中断瞬醒 + 空闲 2s 深度折叠 0 mW + 5s 热池自动回收） --------- */

static void
az_vdec_rx_thread(void *arg __unused, wait_result_t wr __unused)
{
	const uint32_t all_bs_free = (1u << AZ_VDEC_BS_SLOTS) - 1u;
	uint64_t idle_since = 0ULL;
	uint64_t last_busy = mach_absolute_time();

	lck_mtx_lock(&az_vdec_mtx);
	while (!az_vpu_leaving) {
		if (hakios_is_quiescing()) {
			uint32_t stopped_vdec = 0u, stopped_venc = 0u;
			for (uint32_t qi = 0; qi < HAKIOS_VDEC_MAX_SESSIONS; qi++) {
				struct az_vdec_session *qs = &az_sessions[qi];
				if (qs->sess_active && qs->hfi_sid != 0u) {
					uint32_t qsid = qs->hfi_sid;
					bool qip = qs->ip_started, qop = qs->op_started;
					qs->ip_started = false;
					qs->op_started = false;
					qs->got_error = true;
					qs->reset_gen++;
					thread_wakeup((event_t)&qs->wait_ev);
					if (az_hfi_ready && !az_vpu_power_collapsed) {
						uint64_t qdl, qstep;
						if (qip) {
							qs->ack_stop_ip = false;
							(void)az_hfi_send_sess_pkt(qsid, AZ_HFI_CMD_STOP,
							    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
							    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u);
							clock_interval_to_deadline(120u, NSEC_PER_MSEC, &qdl);
							while (!qs->ack_stop_ip && mach_absolute_time() < qdl) {
								if (az_vdec_pump_locked()) continue;
								clock_interval_to_deadline(2u, NSEC_PER_MSEC, &qstep);
								(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&qs->wait_ev, THREAD_UNINT, qstep);
							}
						}
						if (qop) {
							qs->ack_stop_op = false;
							(void)az_hfi_send_sess_pkt(qsid, AZ_HFI_CMD_STOP,
							    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
							    AZ_HFI_PAY_NONE, AZ_HFI_PORT_RAW, NULL, 0u);
							clock_interval_to_deadline(120u, NSEC_PER_MSEC, &qdl);
							while (!qs->ack_stop_op && mach_absolute_time() < qdl) {
								if (az_vdec_pump_locked()) continue;
								clock_interval_to_deadline(2u, NSEC_PER_MSEC, &qstep);
								(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&qs->wait_ev, THREAD_UNINT, qstep);
							}
						}
						qs->ack_close = false;
						(void)az_hfi_send_sess_pkt(qsid, AZ_HFI_CMD_CLOSE,
						    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
						    AZ_HFI_PAY_NONE, AZ_HFI_PORT_NONE, NULL, 0u);
						clock_interval_to_deadline(150u, NSEC_PER_MSEC, &qdl);
						while (!qs->ack_close && mach_absolute_time() < qdl) {
							if (az_vdec_pump_locked()) continue;
							clock_interval_to_deadline(2u, NSEC_PER_MSEC, &qstep);
							(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&qs->wait_ev, THREAD_UNINT, qstep);
						}
					}
					qs->sess_active = false;
					qs->hfi_sid = 0u;
					if (az_vdec_active_cnt > 0u) az_vdec_active_cnt--;
					stopped_vdec++;
				} else if (qs->fd_open) {
					qs->got_error = true;
					thread_wakeup((event_t)&qs->wait_ev);
				}
			}
			stopped_venc = az_venc_quiesce_stop_active_locked();
			az_vpu_leaving = true;
			az_venc_quiesce_active_locked();
			az_log("AdrenoZero-VPU: pre-quiesce stopped %u active vdec + %u active venc sessions\n", stopped_vdec, stopped_venc);
			if (az_hfi_ready && !az_vpu_power_collapsed) {
				az_vpu_suspend_locked();
				az_log("AdrenoZero-VPU: pre-quiesce idle-suspend complete (multi-core)\n");
			}
			break;
		}
		if (az_vdec_active_cnt == 0u) {
			uint64_t now = mach_absolute_time();

			/* 优先锁外回收已超过 5 秒 TTL 的空闲热池，使用单线程静态 BSS 槽彻底零内核栈占用 */
			bzero(&az_vdec_rx_reap_buf, sizeof(az_vdec_rx_reap_buf));
			if (az_vdec_evict_one_kept_locked(true, now, HAKIOS_VDEC_MAX_SESSIONS,
			    &az_vdec_rx_reap_buf.in, &az_vdec_rx_reap_buf.out, true)) {
				lck_mtx_unlock(&az_vdec_mtx);
				az_out_pool_kfree_unlocked(&az_vdec_rx_reap_buf.out);
				az_in_pool_kfree_unlocked(&az_vdec_rx_reap_buf.in);
				lck_mtx_lock(&az_vdec_mtx);
				continue;
			}

			if (az_hfi_ready && !az_vpu_power_collapsed) {
				if (idle_since == 0ULL) {
					idle_since = now;
				}
				uint64_t idle_ns = 0ULL;
				absolutetime_to_nanoseconds(now - idle_since, &idle_ns);
				if (idle_ns >= AZ_VDEC_IDLE_SUSPEND_MS * NSEC_PER_MSEC) {
					az_vpu_suspend_locked();
					idle_since = 0ULL;
					continue;
				}
				uint64_t dl;
				clock_interval_to_deadline(100u, NSEC_PER_MSEC, &dl);
				(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
				    (event_t)&az_vdec_rx_wake, THREAD_UNINT, dl);
			} else if (az_vdec_has_kept_pools_locked()) {
				idle_since = 0ULL;
				uint64_t dl;
				clock_interval_to_deadline(500u, NSEC_PER_MSEC, &dl);
				(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
				    (event_t)&az_vdec_rx_wake, THREAD_UNINT, dl);
			} else {
				idle_since = 0ULL;
				(void)lck_mtx_sleep(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
				    (event_t)&az_vdec_rx_wake, THREAD_UNINT);
			}
			last_busy = mach_absolute_time();
			continue;
		}

		idle_since = 0ULL;
		uint32_t seq_before = __atomic_load_n(&az_vpu_irq_seq, __ATOMIC_ACQUIRE);
		bool busy = az_vdec_pump_locked() || (az_venc_active_cnt > 0u);
		for (uint32_t i = 0; i < HAKIOS_VDEC_MAX_SESSIONS; i++) {
			struct az_vdec_session *s = &az_sessions[i];
			if (!s->sess_active) {
				continue;
			}
			if (s->psc_pending && !s->got_error && !s->psc_in_progress) {
				az_vdec_handle_psc_locked(s);
				busy = true;
			}
			if (!s->sess_active) {
				continue;
			}
			if (!s->got_error && (s->bs_free_mask != all_bs_free || s->psc_pending || s->draining)) {
				busy = true;
			}
		}

		/*
		 * GIC INTID 206 硬中断主路径：防 lost-wakeup 比对 irq_seq，无新中断时退至 25ms (40Hz) 安全兜底，
		 * 硬件解码完成由 ISR 0us 瞬醒派发；若回退至轮询模式仍保持在途自适应 500us / 20ms 退避。
		 */
		if (az_vpu_irq_active()) {
			if (__atomic_load_n(&az_vpu_irq_seq, __ATOMIC_ACQUIRE) != seq_before) {
				continue;
			}
			uint64_t dl;
			clock_interval_to_deadline(25u, NSEC_PER_MSEC, &dl);
			(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
			    (event_t)&az_vdec_rx_wake, THREAD_UNINT, dl);
			continue;
		}

		uint64_t now = mach_absolute_time();
		if (busy) {
			last_busy = now;
		}
		uint64_t quiet_ns = 0ULL;
		if (now > last_busy) {
			absolutetime_to_nanoseconds(now - last_busy, &quiet_ns);
		}
		uint64_t dl;
		if (busy || quiet_ns < 20ULL * NSEC_PER_MSEC) {
			clock_interval_to_deadline(500u, NSEC_PER_USEC, &dl);
		} else {
			clock_interval_to_deadline(20u, NSEC_PER_MSEC, &dl);
		}
		(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
		    (event_t)&az_vdec_rx_wake, THREAD_UNINT, dl);
	}
	lck_mtx_unlock(&az_vdec_mtx);
	thread_terminate(current_thread());
}

/* ---- /dev/hakios-vdec 克隆字符设备回调（1 fd = 1 独立会话，优先命中热池槽，close 自动热保留） ------- */

static int
az_vdec_dev_clone(__unused dev_t dev, int action)
{
	int minor_out = (int)HAKIOS_VDEC_MAX_SESSIONS;

	if (action == DEVFS_CLONE_FREE) {
		return 0;
	}
	if (action != DEVFS_CLONE_ALLOC) {
		return -1;
	}
	/* 严禁在此标记占用（stat/access 不会调 open/close），亦严禁返回 -1 防 devfs 挂起 */
	lck_mtx_lock(&az_vdec_mtx);
	/* 第一优先级：挑选最新热保留槽 (MRU)，切视频直接零分配复用 90 MiB SMMU 池 */
	uint64_t newest = 0ULL;
	for (uint32_t i = 0; i < HAKIOS_VDEC_MAX_SESSIONS; i++) {
		struct az_vdec_session *s = &az_sessions[i];
		if (!s->fd_open && !s->sess_active && s->pool_kept && !s->open_in_progress && !s->psc_in_progress) {
			if (minor_out == (int)HAKIOS_VDEC_MAX_SESSIONS || s->kept_since >= newest) {
				newest = s->kept_since;
				minor_out = (int)i;
			}
		}
	}
	if (minor_out == (int)HAKIOS_VDEC_MAX_SESSIONS) {
		for (uint32_t k = 0; k < HAKIOS_VDEC_MAX_SESSIONS; k++) {
			uint32_t idx = (az_vdec_clone_rr + k) % HAKIOS_VDEC_MAX_SESSIONS;
			if (!az_sessions[idx].fd_open && !az_sessions[idx].open_in_progress &&
			    !az_sessions[idx].psc_in_progress) {
				minor_out = (int)idx;
				az_vdec_clone_rr = (idx + 1u) % HAKIOS_VDEC_MAX_SESSIONS;
				break;
			}
		}
	}
	lck_mtx_unlock(&az_vdec_mtx);
	return minor_out;
}

static int
az_vdec_dev_open(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int m = minor(dev);

	if (az_vpu_leaving || hakios_is_quiescing() || az_vpu_state < AZ_VPU_M2_PASS) {
		return ENODEV;
	}
	if (m < 0 || (uint32_t)m >= HAKIOS_VDEC_MAX_SESSIONS) {
		return EBUSY;
	}
	lck_mtx_lock(&az_vdec_mtx);
	if (az_sessions[m].fd_open || az_sessions[m].open_in_progress || az_sessions[m].psc_in_progress) {
		lck_mtx_unlock(&az_vdec_mtx);
		return EBUSY;
	}
	/* 绝不整块 bzero 抹除热保留的 in_pool/out_pool，只重置运行态字段 */
	az_sessions[m].slot = (uint32_t)m;
	az_sessions[m].pool_kept = false;
	az_sessions[m].kept_since = 0ULL;
	az_sessions[m].fd_open = true;
	az_vdec_reset_runtime_fields_locked(&az_sessions[m]);
	lck_mtx_unlock(&az_vdec_mtx);
	return 0;
}

static int
az_vdec_dev_close(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int m = minor(dev);
	struct az_vdec_pool_reap *reap = NULL;
	bool used_fallback = false;

	if (m < 0 || (uint32_t)m >= HAKIOS_VDEC_MAX_SESSIONS) {
		return 0;
	}
	reap = (struct az_vdec_pool_reap *)kalloc_data(sizeof(*reap), Z_WAITOK | Z_ZERO);
	lck_mtx_lock(&az_vdec_mtx);
	if (reap == NULL) {
		while (az_vdec_close_fallback_busy) {
			uint64_t dl;
			clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
			(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
			    (event_t)&az_vdec_close_fallback_busy, THREAD_UNINT, dl);
		}
		az_vdec_close_fallback_busy = true;
		used_fallback = true;
		reap = &az_vdec_close_fallback_buf;
		bzero(reap, sizeof(*reap));
	}
	while ((az_sessions[m].open_in_progress || az_sessions[m].psc_in_progress) && !az_vpu_leaving) {
		uint64_t dl;
		clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
		(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&az_sessions[m].wait_ev,
		    THREAD_UNINT, dl);
	}
	if (az_sessions[m].fd_open) {
		az_vdec_teardown_sess_locked(&az_sessions[m], &reap->in, &reap->out, true);
		az_sessions[m].fd_open = false;
	}
	lck_mtx_unlock(&az_vdec_mtx);

	az_out_pool_kfree_unlocked(&reap->out);
	az_in_pool_kfree_unlocked(&reap->in);
	if (used_fallback) {
		lck_mtx_lock(&az_vdec_mtx);
		az_vdec_close_fallback_busy = false;
		thread_wakeup((event_t)&az_vdec_close_fallback_busy);
		lck_mtx_unlock(&az_vdec_mtx);
	} else {
		kfree_data(reap, sizeof(*reap));
	}
	return 0;
}

static int
az_vdec_ioc_open(struct az_vdec_session *sess, struct hakios_vdec_open *req)
{
	uint8_t *csd_tmp = NULL;
	uint32_t csd_len = req->csd_len;
	uint32_t sy = 0u, sc = 0u, uv_off = 0u, max_frm;
	struct az_vdec_pool_reap *open_sc = NULL;
	int err = 0;

	if (req->abi_version != 0u && req->abi_version != HAKIOS_VDEC_ABI_VERSION) {
		return EINVAL;
	}
	if ((req->codec != HAKIOS_VDEC_CODEC_H264 && req->codec != HAKIOS_VDEC_CODEC_HEVC) ||
	    req->width < HAKIOS_VDEC_MIN_DIM || req->width > HAKIOS_VDEC_MAX_DIM ||
	    req->height < HAKIOS_VDEC_MIN_DIM || req->height > HAKIOS_VDEC_MAX_DIM ||
	    csd_len > HAKIOS_VDEC_MAX_CSD_BYTES) {
		return EINVAL;
	}
	if (csd_len > 0u) {
		if (req->csd_ptr == 0ULL) {
			return EINVAL;
		}
		csd_tmp = kalloc_data(csd_len, Z_WAITOK);
		if (csd_tmp == NULL) {
			return ENOMEM;
		}
		if (copyin((user_addr_t)req->csd_ptr, csd_tmp, csd_len) != 0) {
			kfree_data(csd_tmp, csd_len);
			return EFAULT;
		}
	}

	open_sc = (struct az_vdec_pool_reap *)kalloc_data(sizeof(*open_sc), Z_WAITOK | Z_ZERO);
	if (open_sc == NULL) {
		if (csd_tmp != NULL) {
			kfree_data(csd_tmp, csd_len);
		}
		return ENOMEM;
	}
	lck_mtx_lock(&az_vdec_mtx);
	if (az_vpu_leaving || !sess->fd_open) {
		lck_mtx_unlock(&az_vdec_mtx);
		kfree_data(open_sc, sizeof(*open_sc));
		if (csd_tmp != NULL) {
			kfree_data(csd_tmp, csd_len);
		}
		return ENODEV;
	}
	if (sess->open_in_progress || sess->psc_in_progress) {
		lck_mtx_unlock(&az_vdec_mtx);
		kfree_data(open_sc, sizeof(*open_sc));
		if (csd_tmp != NULL) {
			kfree_data(csd_tmp, csd_len);
		}
		return EBUSY;
	}
	sess->open_in_progress = true;
	sess->pool_kept = false;
	sess->kept_since = 0ULL;

	if (sess->sess_active) {
		az_vdec_teardown_sess_locked(sess, &open_sc->in, &open_sc->out, false);
		if (open_sc->in.ready || open_sc->out.ready) {
			lck_mtx_unlock(&az_vdec_mtx);
			az_out_pool_kfree_unlocked(&open_sc->out);
			az_in_pool_kfree_unlocked(&open_sc->in);
			lck_mtx_lock(&az_vdec_mtx);
		}
		if (az_vpu_leaving || !sess->fd_open) {
			err = ENODEV;
			goto fail_unlock;
		}
	}

	/* 优先零开销命中本槽热缓存 in_pool；未命中时在锁外完成释放与 kmem_alloc，重锁后先唤醒硬件再做 SMMU 映射 */
	if (az_vdec_in_pool_try_reuse_locked(sess, req->codec, req->width, req->height)) {
		if (!az_vpu_resume_locked()) {
			err = EIO;
			goto fail_unlock;
		}
	} else {
		uint32_t slot = sess->slot;
		uint64_t in_total = az_in_pool_calc_sizes(req->codec, req->width, req->height,
		    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
		uint32_t in_blk_start = 0u, in_blk_cnt = 0u;
		bool iova_ok = false;
		bool alloc_ok;

		if (in_total > AZ_VDEC_SLOT_IN_CAP) {
			az_log("AdrenoZero-VPU: vdec[%u] in_pool %llu MB exceeds %u MB cap (%ux%u)\n",
			    slot, (unsigned long long)(in_total >> 20), AZ_VDEC_SLOT_IN_CAP >> 20, req->width, req->height);
			err = ENOMEM;
			goto fail_unlock;
		}

		az_vdec_detach_in_pool_locked(sess, &open_sc->in, true);
		if (open_sc->in.ready) {
			lck_mtx_unlock(&az_vdec_mtx);
			az_in_pool_kfree_unlocked(&open_sc->in);
			lck_mtx_lock(&az_vdec_mtx);
			if (az_vpu_leaving || !sess->fd_open) {
				err = ENODEV;
				goto fail_unlock;
			}
		}

		for (uint32_t evict_try = 0u; evict_try <= HAKIOS_VDEC_MAX_SESSIONS; evict_try++) {
			if (az_vdec_iova_alloc_locked(in_total, &in_blk_start, &in_blk_cnt)) {
				iova_ok = true;
				break;
			}
			if (!az_vdec_evict_one_kept_locked(false, 0ULL, slot, &open_sc->in, &open_sc->out, true)) {
				break;
			}
			lck_mtx_unlock(&az_vdec_mtx);
			az_out_pool_kfree_unlocked(&open_sc->out);
			az_in_pool_kfree_unlocked(&open_sc->in);
			lck_mtx_lock(&az_vdec_mtx);
			if (az_vpu_leaving || !sess->fd_open) {
				err = ENODEV;
				goto fail_unlock;
			}
		}
		if (!iova_ok) {
			az_log("AdrenoZero-VPU: vdec[%u] SMMU IOVA pool exhausted for in_pool (%llu MB, used=%u/%u blks)\n",
			    slot, (unsigned long long)(in_total >> 20), az_vdec_iova_used_blks, AZ_VDEC_IOVA_BLK_COUNT);
			err = ENOMEM;
			goto fail_unlock;
		}
		lck_mtx_unlock(&az_vdec_mtx);

		alloc_ok = az_in_pool_kalloc_unlocked(&open_sc->in, slot,
		    az_vdec_iova_blk_to_off(in_blk_start), in_blk_start, in_blk_cnt,
		    req->codec, req->width, req->height);

		lck_mtx_lock(&az_vdec_mtx);
		if (!alloc_ok || az_vpu_leaving || !sess->fd_open) {
			az_vdec_iova_free_locked(in_blk_start, in_blk_cnt);
			if (alloc_ok) {
				lck_mtx_unlock(&az_vdec_mtx);
				az_in_pool_kfree_unlocked(&open_sc->in);
				lck_mtx_lock(&az_vdec_mtx);
			}
			err = alloc_ok ? ENODEV : ENOMEM;
			goto fail_unlock;
		}
		if (!az_vpu_resume_locked()) {
			az_vdec_iova_free_locked(in_blk_start, in_blk_cnt);
			lck_mtx_unlock(&az_vdec_mtx);
			az_in_pool_kfree_unlocked(&open_sc->in);
			lck_mtx_lock(&az_vdec_mtx);
			err = EIO;
			goto fail_unlock;
		}
		if (!az_in_pool_smmu_map_locked(&open_sc->in)) {
			az_vdec_iova_free_locked(in_blk_start, in_blk_cnt);
			lck_mtx_unlock(&az_vdec_mtx);
			az_in_pool_kfree_unlocked(&open_sc->in);
			lck_mtx_lock(&az_vdec_mtx);
			err = ENOMEM;
			goto fail_unlock;
		}
		az_vdec_install_in_pool_locked(sess, &open_sc->in);
	}

	sess->codec = req->codec;
	sess->decode_order = ((req->flags & HAKIOS_VDEC_OPEN_DECODE_ORDER) != 0u);
	sess->allow_10bit = ((req->flags & HAKIOS_VDEC_OPEN_ALLOW_10BIT) != 0u) && (req->codec == HAKIOS_VDEC_CODEC_HEVC);
	sess->stream_is_10bit = false;
	sess->info_log_cnt = 0u;
	sess->cfg_w = req->width;
	sess->cfg_h = req->height;
	sess->det_w = req->width;
	sess->det_h = req->height;
	sess->crop_x = 0u;
	sess->crop_y = 0u;
	sess->crop_w = req->width;
	sess->crop_h = req->height;
	sess->color_range = HAKIOS_VDEC_RANGE_VIDEO;
	if (sess->csd_buf != NULL) {
		kfree_data(sess->csd_buf, sess->csd_len);
	}
	sess->csd_buf = csd_tmp;
	sess->csd_len = csd_len;
	csd_tmp = NULL;
	sess->csd_sent = false;
	sess->cookie_seq = 0ULL;
	bzero(sess->tags, sizeof(sess->tags));
	sess->done_head = 0u;
	sess->done_tail = 0u;
	sess->done_count = 0u;
	sess->frames_submitted = 0ULL;
	sess->frames_dequeued = 0ULL;
	sess->bs_done_cnt = 0ULL;
	sess->raw_rx_cnt = 0ULL;
	sess->copy_total_ns = 0ULL;
	sess->ios_fast_frames = 0ULL;
	sess->raw_zc_frames = 0ULL;
	sess->got_error = false;
	sess->got_eos = false;
	sess->draining = false;
	sess->psc_pending = false;

	sess->hfi_sid = az_vdec_sid_gen++;
	if (sess->hfi_sid == 0u) {
		sess->hfi_sid = az_vdec_sid_gen++;
	}
	sess->sess_active = true;
	az_vdec_active_cnt++;
	thread_wakeup((event_t)&az_vdec_rx_wake);

	if (!az_vdec_send_input_config_and_start_locked(sess)) {
		az_vdec_teardown_sess_locked(sess, &open_sc->in, &open_sc->out, false);
		sess->open_in_progress = false;
		thread_wakeup((event_t)&sess->wait_ev);
		lck_mtx_unlock(&az_vdec_mtx);
		az_out_pool_kfree_unlocked(&open_sc->out);
		az_in_pool_kfree_unlocked(&open_sc->in);
		kfree_data(open_sc, sizeof(*open_sc));
		return EIO;
	}

	if (sess->allow_10bit) {
		uint32_t spix = 0u;
		max_frm = az_vdec_calc_raw_p010_sz(req->width, req->height, &sy, &spix, &sc, &uv_off);
		req->out_width = spix;
	} else {
		max_frm = az_calc_raw_nv12_sz(req->width, req->height, &sy, &sc, &uv_off);
		req->out_width = sy;
	}
	req->out_height = sc;
	req->crop_w = req->width;
	req->crop_h = req->height;
	req->y_stride = sy;
	req->uv_stride = sy;
	req->uv_offset = uv_off;
	req->max_frame_bytes = max_frm;
	sess->open_in_progress = false;
	thread_wakeup((event_t)&sess->wait_ev);
	lck_mtx_unlock(&az_vdec_mtx);
	kfree_data(open_sc, sizeof(*open_sc));
	return 0;

fail_unlock:
	sess->open_in_progress = false;
	thread_wakeup((event_t)&sess->wait_ev);
	lck_mtx_unlock(&az_vdec_mtx);
	kfree_data(open_sc, sizeof(*open_sc));
	if (csd_tmp != NULL) {
		kfree_data(csd_tmp, csd_len);
	}
	return err;
}

static int
az_vdec_ioc_submit(struct az_vdec_session *sess, const struct hakios_vdec_submit *req)
{
	uint32_t timeout_ms = (req->timeout_ms > 0u && req->timeout_ms <= 2000u) ? req->timeout_ms : 50u;
	uint32_t in_len = req->in_len;
	int err = 0;

	if (in_len > HAKIOS_VDEC_MAX_SUBMIT_BYTES) {
		return EINVAL;
	}
	if (in_len > 0u && req->in_ptr == 0ULL) {
		return EINVAL;
	}

	lck_mtx_lock(&az_vdec_mtx);
	if (!sess->sess_active || !sess->ip_started || sess->got_error || az_vpu_leaving) {
		err = sess->got_error ? EIO : EINVAL;
		goto out_unlock;
	}
	if (in_len == 0u) {
		if ((req->flags & HAKIOS_VDEC_SUBMIT_EOS) != 0u) {
			sess->draining = true;
			if (sess->op_started) {
				(void)az_hfi_send_sess_pkt(sess->hfi_sid, AZ_HFI_CMD_DRAIN,
				    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
				    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u);
				thread_wakeup((event_t)&az_vdec_rx_wake);
			} else {
				sess->got_eos = true;
				thread_wakeup((event_t)&sess->wait_ev);
			}
		}
		goto out_unlock;
	}

	/* 等待空闲 BS 码流槽 */
	{
		uint64_t end_abs;
		clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &end_abs);
		while (sess->bs_free_mask == 0u && sess->sess_active && !sess->got_error && !az_vpu_leaving) {
			(void)az_vdec_pump_locked();
			if (sess->psc_pending && !sess->got_error && !sess->psc_in_progress) {
				az_vdec_handle_psc_locked(sess);
			}
			if (sess->bs_free_mask != 0u || !sess->sess_active) {
				break;
			}
			if (mach_absolute_time() >= end_abs) {
				err = EAGAIN;
				goto out_unlock;
			}
			uint64_t step_dl;
			clock_interval_to_deadline(az_vpu_irq_active() ? 5u : 2u, NSEC_PER_MSEC, &step_dl);
			if (step_dl > end_abs) {
				step_dl = end_abs;
			}
			wait_result_t wr = lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
			    (event_t)&sess->wait_ev, THREAD_ABORTSAFE, step_dl);
			if (wr == THREAD_INTERRUPTED) {
				err = EINTR;
				goto out_unlock;
			}
		}
	}
	if (!sess->sess_active || sess->got_error || az_vpu_leaving) {
		err = EIO;
		goto out_unlock;
	}

	{
		uint32_t bs_idx = 0u;
		while (bs_idx < AZ_VDEC_BS_SLOTS && (sess->bs_free_mask & (1u << bs_idx)) == 0u) {
			bs_idx++;
		}
		uint32_t prefix_len = 0u;
		bool did_prefix = false;
		if ((req->flags & HAKIOS_VDEC_SUBMIT_CSD) != 0u) {
			/* 用户态已自行打包 CSD，避免重复拼接第二份参数集 */
			sess->csd_sent = true;
		} else if (!sess->csd_sent && sess->csd_buf != NULL && sess->csd_len > 0u) {
			prefix_len = sess->csd_len;
			did_prefix = true;
		}
		uint32_t total_len = prefix_len + in_len;

		if (bs_idx >= AZ_VDEC_BS_SLOTS || !sess->in_ready || sess->buf_bs[bs_idx].va == 0 ||
		    total_len > sess->sz_bs_each) {
			err = (total_len > sess->sz_bs_each) ? EFBIG : EAGAIN;
			goto out_unlock;
		}

		/*
		 * 零中转直写 DMA 码流槽：持锁预占 bs_idx + bs_inflight++ 后释放全局锁，
		 * 直接 copyin 进已 SMMU 映射的 DMA 槽，彻底消除每帧 kalloc_data + 二次 memcpy 与锁竞争。
		 */
		vm_offset_t dst_va = sess->buf_bs[bs_idx].va;
		uint64_t bs_iova = AZ_IOVA_BASE + sess->buf_bs[bs_idx].iova_off;
		uint32_t sz_bs_each = sess->sz_bs_each;
		uint32_t enter_gen = sess->reset_gen;
		if (did_prefix) {
			memcpy((void *)dst_va, sess->csd_buf, prefix_len);
			sess->csd_sent = true;
		}
		sess->bs_free_mask &= ~(1u << bs_idx);
		sess->bs_inflight++;
		lck_mtx_unlock(&az_vdec_mtx);

		int cp_err = copyin((user_addr_t)req->in_ptr, (void *)(dst_va + prefix_len), in_len);
		if (cp_err == 0) {
			az_dma_sync_for_dev(dst_va, total_len);
		}

		lck_mtx_lock(&az_vdec_mtx);
		if (sess->bs_inflight > 0u) {
			sess->bs_inflight--;
		}
		if (cp_err != 0 || !sess->sess_active || !sess->ip_started || sess->got_error ||
		    az_vpu_leaving || sess->reset_gen != enter_gen) {
			sess->bs_free_mask |= (1u << bs_idx);
			if (did_prefix && sess->reset_gen == enter_gen) {
				sess->csd_sent = false;
			}
			thread_wakeup((event_t)&sess->wait_ev);
			err = (cp_err != 0) ? EFAULT : EIO;
			goto out_unlock;
		}

		uint64_t cookie = ++sess->cookie_seq;
		if (cookie == 0ULL) {
			cookie = ++sess->cookie_seq;
		}
		struct az_vdec_tag_entry *te = &sess->tags[cookie & (AZ_VDEC_TAG_SLOTS - 1u)];
		te->cookie = cookie;
		te->pts_us = req->pts_us;
		te->user_tag = req->user_tag;

		if (!az_hfi_send_buf_cmd(sess->hfi_sid, AZ_HFI_PORT_BITSTREAM, AZ_HFI_BUF_BITSTREAM,
		    bs_idx, bs_iova, sz_bs_each, total_len, cookie)) {
			sess->bs_free_mask |= (1u << bs_idx);
			if (did_prefix) {
				sess->csd_sent = false;
			}
			thread_wakeup((event_t)&sess->wait_ev);
			err = EIO;
			goto out_unlock;
		}
		sess->frames_submitted++;
		if ((req->flags & HAKIOS_VDEC_SUBMIT_EOS) != 0u) {
			sess->draining = true;
			(void)az_hfi_send_sess_pkt(sess->hfi_sid, AZ_HFI_CMD_DRAIN,
			    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
			    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u);
		}
		if (sess->bs_inflight == 0u) {
			thread_wakeup((event_t)&sess->wait_ev);
		}
		thread_wakeup((event_t)&az_vdec_rx_wake);
	}

out_unlock:
	lck_mtx_unlock(&az_vdec_mtx);
	return err;
}

static int
az_vdec_ioc_dequeue(struct az_vdec_session *sess, struct hakios_vdec_dequeue *req)
{
	uint32_t timeout_ms = (req->timeout_ms <= 5000u) ? req->timeout_ms : 5000u;
	uint64_t end_abs;
	struct az_vdec_done_frame df;
	struct az_vdec_segbuf raw_sb;
	uint32_t raw_need = 0u;
	int err = 0;

	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &end_abs);
	lck_mtx_lock(&az_vdec_mtx);

	if (!sess->sess_active || az_vpu_leaving) {
		req->status = HAKIOS_VDEC_STATUS_ERROR;
		lck_mtx_unlock(&az_vdec_mtx);
		return 0;
	}
	uint32_t enter_gen = sess->reset_gen;
	uint64_t fast_until_abs;
	clock_interval_to_deadline(6u, NSEC_PER_MSEC, &fast_until_abs);

	while (sess->done_count == 0u && !sess->got_eos && !sess->got_error && !az_vpu_leaving &&
	    sess->reset_gen == enter_gen) {
		(void)az_vdec_pump_locked();
		if (sess->psc_pending && !sess->got_error && !sess->psc_in_progress) {
			az_vdec_handle_psc_locked(sess);
		}
		if (sess->done_count > 0u || sess->got_eos || sess->got_error || sess->reset_gen != enter_gen) {
			break;
		}
		uint64_t now_abs = mach_absolute_time();
		if (timeout_ms == 0u || now_abs >= end_abs) {
			req->status = HAKIOS_VDEC_STATUS_AGAIN;
			lck_mtx_unlock(&az_vdec_mtx);
			return 0;
		}
		uint64_t step_dl;
		if (az_vpu_irq_active()) {
			/* GIC INTID 206 硬中断主路径：由 ISR -> rx_thread 0us 瞬醒 wait_ev，仅设 5ms 兜底消灭 4000Hz 忙轮询 */
			clock_interval_to_deadline(5u, NSEC_PER_MSEC, &step_dl);
		} else if (now_abs < fast_until_abs) {
			clock_interval_to_deadline(250u, NSEC_PER_USEC, &step_dl);
		} else {
			clock_interval_to_deadline(1u, NSEC_PER_MSEC, &step_dl);
		}
		if (step_dl > end_abs) {
			step_dl = end_abs;
		}
		wait_result_t wr = lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
		    (event_t)&sess->wait_ev, THREAD_ABORTSAFE, step_dl);
		if (wr == THREAD_INTERRUPTED) {
			lck_mtx_unlock(&az_vdec_mtx);
			return EINTR;
		}
	}

	if (sess->done_count == 0u) {
		if (!sess->sess_active || sess->got_eos) {
			req->status = HAKIOS_VDEC_STATUS_EOS;
		} else if (sess->got_error) {
			req->status = HAKIOS_VDEC_STATUS_ERROR;
		} else {
			req->status = HAKIOS_VDEC_STATUS_AGAIN;
		}
		lck_mtx_unlock(&az_vdec_mtx);
		return 0;
	}

	/* 先检视队头帧元信息；若用户态目标缓冲不足，保留该帧不消费并返回 RES_CHANGE */
	df = sess->done_q[sess->done_head];
	req->width = df.width;
	req->height = df.height;
	req->crop_x = df.crop_x;
	req->crop_y = df.crop_y;
	req->crop_w = df.crop_w;
	req->crop_h = df.crop_h;
	req->color_range = df.color_range;
	req->pts_us = df.pts_us;
	req->user_tag = df.user_tag;
	req->y_stride = df.y_stride;
	req->uv_stride = df.y_stride;

	if (!az_vdec_dequeue_dst_fits(req->out_y_ptr, req->out_uv_ptr,
	    req->out_y_stride, req->out_y_cap, req->out_uv_stride, req->out_uv_cap,
	    df.crop_w, df.crop_h, df.is_10bit)) {
		req->status = HAKIOS_VDEC_STATUS_RES_CHANGE;
		lck_mtx_unlock(&az_vdec_mtx);
		return 0;
	}

	/* 弹出队头并加严格越界断言 + copyout_inflight 保护，释放全局锁后执行整平面/精确裁剪 copyout */
	sess->done_head = (sess->done_head + 1u) % AZ_VDEC_DONE_SLOTS;
	sess->done_count--;
	if (!sess->out_ready || df.raw_idx >= sess->raw_cnt || sess->buf_raw[df.raw_idx].total_bytes == 0u ||
	    df.data_off > sess->sz_raw_each || sess->raw_need > sess->sz_raw_each - df.data_off ||
	    !az_vdec_dequeue_src_valid(df.crop_x, df.crop_y, df.crop_w, df.crop_h, df.y_stride, df.scan_y, df.is_10bit)) {
		req->status = HAKIOS_VDEC_STATUS_ERROR;
		lck_mtx_unlock(&az_vdec_mtx);
		return 0;
	}
	bool used_raw_zc = false;
	bool zc_bad_frame = false;
	uint32_t zc_out_sid = 0u;
	uint8_t *zc_out_kva = NULL;
	void *zc_out_handle = NULL;
	if (df.zc_slot > 0u) {
		uint32_t zi = (uint32_t)df.zc_slot - 1u;
		/* Note: do NOT require sess->zc_bound here; a frame already DMA'd into zc_pool[zi] before
		 * bind_raw(0)->AGAIN is still valid in zc_pool[zi] and was never written to buf_raw! */
		if (zi < sess->zc_cnt && sess->zc_pool[zi].kva != NULL &&
		    df.data_off == 0u && df.crop_x == 0u && df.crop_y == 0u) {
			used_raw_zc = true;
			zc_out_sid = sess->zc_pool[zi].sid;
			zc_out_kva = sess->zc_pool[zi].kva;
			zc_out_handle = sess->zc_pool[zi].handle;
			sess->zc_pool[zi].state = AZ_VDEC_ZC_USER;
		} else {
			if (zi < sess->zc_cnt) {
				sess->zc_pool[zi].state = AZ_VDEC_ZC_FREE;
			}
			zc_bad_frame = true;
		}
	}
	raw_sb = sess->buf_raw[df.raw_idx];
	raw_need = sess->raw_need;
	sess->copyout_inflight++;
	lck_mtx_unlock(&az_vdec_mtx);

	uint64_t t_copy0 = mach_absolute_time(), copy_dt_ns = 0ULL;
	bool used_ios_fast = false;
	if (used_raw_zc) {
		/* r883 Tier 3: Iris3 VPU DMA 已直接写入 MiniIOSurface，0 拷贝直交用户态并原子递增 seed */
		if (zc_out_kva != NULL) {
			az_dma_sync_for_cpu((vm_offset_t)zc_out_kva, (size_t)raw_need);
		}
		if (zc_out_handle != NULL) {
			hakios_iosurface_bump_seed(zc_out_handle);
		}
		req->out_iosurface_id = zc_out_sid;
		req->color_range |= HAKIOS_VDEC_DEQ_ZERO_COPY;
	} else if (zc_bad_frame) {
		err = EFAULT;
	} else {
		az_segbuf_sync_for_cpu(&raw_sb, df.data_off, raw_need);
	{
		uint32_t bpc = df.is_10bit ? 2u : 1u;
		uint32_t y_base_off = df.data_off;
		uint32_t uv_base_off = df.data_off + df.y_stride * df.scan_y;
		uint32_t y_x_bytes = df.crop_x * bpc;
		uint32_t y_w_bytes = df.crop_w * bpc;
		uint32_t uv_x_bytes = (df.crop_x & ~1u) * bpc;
		uint32_t uv_y = df.crop_y / 2u;
		uint32_t uv_w_bytes = ((df.crop_w + 1u) & ~1u) * bpc;
		uint32_t uv_h = df.crop_h / 2u;
		uint64_t est_bytes = (uint64_t)y_w_bytes * df.crop_h + (uint64_t)uv_w_bytes * uv_h;

		/* r882 K20B: >=2 MiB biplanar frames with out_iosurface_id -> 4-core stripe-parallel bcopy.s (ldnp/stnp) */
		if (az_vdec_ios_fast != 0u && req->out_iosurface_id != 0u && est_bytes >= AZ_VDEC_IOS_FAST_MIN_BYTES) {
			uint8_t *dst_y = NULL, *dst_uv = NULL;
			uint32_t dy_stride = 0u, dy_sz = 0u, duv_stride = 0u, duv_sz = 0u;
			void *surf_h = NULL;
			if (hakios_iosurface_pin_biplanar_kva(req->out_iosurface_id,
			    req->out_y_stride, req->out_y_cap, req->out_uv_stride, req->out_uv_cap,
			    &dst_y, &dy_stride, &dy_sz, &dst_uv, &duv_stride, &duv_sz, &surf_h)) {
				if ((uint64_t)dy_stride * df.crop_h <= dy_sz &&
				    (uint64_t)duv_stride * uv_h <= duv_sz &&
				    y_w_bytes <= dy_stride && uv_w_bytes <= duv_stride) {
					struct az_vdec_copy_job job;
					job.sb = &raw_sb;
					job.dst_y = dst_y;
					job.dst_uv = dst_uv;
					job.y_base_off = y_base_off;
					job.uv_base_off = uv_base_off;
					job.src_stride = df.y_stride;
					job.y_x_bytes = y_x_bytes;
					job.crop_y = df.crop_y;
					job.y_w_bytes = y_w_bytes;
					job.crop_h = df.crop_h;
					job.dst_y_stride = dy_stride;
					job.uv_x_bytes = uv_x_bytes;
					job.uv_y = uv_y;
					job.uv_w_bytes = uv_w_bytes;
					job.uv_h = uv_h;
					job.dst_uv_stride = duv_stride;
					job.nworkers = 1u;
					job.err = 0;
					err = az_vdec_copy_iosurface_parallel(&job);
					__asm__ volatile ("dsb ishst" ::: "memory");
					used_ios_fast = true;
				}
				hakios_iosurface_unpin(surf_h);
			}
		}
		if (!used_ios_fast) {
			/* 极速整平面 copyout（r882 K20A >=64KiB 自动走 64B ldnp/stnp 非临时流式写出） */
			if (df.crop_x == 0u && df.crop_y == 0u && req->out_y_stride == df.y_stride) {
				err = az_segbuf_copyout(&raw_sb, y_base_off, (user_addr_t)req->out_y_ptr, df.y_stride * df.crop_h);
			} else {
				for (uint32_t r = 0; r < df.crop_h && err == 0; r++) {
					err = az_segbuf_copyout(&raw_sb, y_base_off + (df.crop_y + r) * df.y_stride + y_x_bytes,
					    (user_addr_t)(req->out_y_ptr + (uint64_t)r * req->out_y_stride), y_w_bytes);
				}
			}
			if (err == 0) {
				if (uv_x_bytes == 0u && uv_y == 0u && req->out_uv_stride == df.y_stride) {
					err = az_segbuf_copyout(&raw_sb, uv_base_off, (user_addr_t)req->out_uv_ptr, df.y_stride * uv_h);
				} else {
					for (uint32_t r = 0; r < uv_h && err == 0; r++) {
						err = az_segbuf_copyout(&raw_sb, uv_base_off + (uv_y + r) * df.y_stride + uv_x_bytes,
						    (user_addr_t)(req->out_uv_ptr + (uint64_t)r * req->out_uv_stride), uv_w_bytes);
					}
				}
			}
		}
	}
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t_copy0, &copy_dt_ns);

	/* 拷贝完毕：归还该 RAW 槽至硬件继续流水解码 */
	lck_mtx_lock(&az_vdec_mtx);
	if (sess->copyout_inflight > 0u) {
		sess->copyout_inflight--;
	}
	if (sess->sess_active && sess->op_started && sess->out_ready &&
	    df.raw_idx < sess->raw_cnt && sess->buf_raw[df.raw_idx].total_bytes > 0u && !sess->got_error) {
		uint8_t next_slot = az_vdec_zc_pick_free_locked(sess);
		uint64_t raw_iova;
		if (next_slot > 0u) {
			uint32_t nzi = (uint32_t)next_slot - 1u;
			sess->raw_zc_slot[df.raw_idx] = next_slot;
			az_dma_sync_for_dev((vm_offset_t)sess->zc_pool[nzi].kva, (size_t)sess->raw_need);
			raw_iova = AZ_IOVA_BASE + sess->zc_pool[nzi].iova_off;
		} else {
			sess->raw_zc_slot[df.raw_idx] = 0u;
			raw_iova = AZ_IOVA_BASE + sess->buf_raw[df.raw_idx].iova_off;
		}
		(void)az_hfi_send_buf_cmd(sess->hfi_sid, AZ_HFI_PORT_RAW, AZ_HFI_BUF_RAW,
		    df.raw_idx, raw_iova, sess->raw_need, 0u, 0ULL);
	}
	if (err == 0) {
		sess->frames_dequeued++;
		sess->copy_total_ns += copy_dt_ns;
		if (used_raw_zc) {
			sess->raw_zc_frames++;
		} else if (used_ios_fast) {
			sess->ios_fast_frames++;
		}
		req->status = HAKIOS_VDEC_STATUS_OK;
	}
	thread_wakeup((event_t)&sess->wait_ev);
	lck_mtx_unlock(&az_vdec_mtx);
	return (err != 0) ? EFAULT : 0;
}

static int
az_vdec_ioc_flush(struct az_vdec_session *sess, struct hakios_vdec_flush *req)
{
	uint32_t timeout_ms = (req->timeout_ms > 0u && req->timeout_ms <= 2000u) ? req->timeout_ms : 500u;

	if (req->mode != HAKIOS_VDEC_FLUSH_DRAIN && req->mode != HAKIOS_VDEC_FLUSH_RESET) {
		return EINVAL;
	}
	lck_mtx_lock(&az_vdec_mtx);
	if (!sess->sess_active || az_vpu_leaving) {
		req->status = HAKIOS_VDEC_STATUS_ERROR;
		lck_mtx_unlock(&az_vdec_mtx);
		return 0;
	}

	if (req->mode == HAKIOS_VDEC_FLUSH_DRAIN) {
		sess->draining = true;
		if (!sess->op_started) {
			sess->got_eos = true;
			req->status = HAKIOS_VDEC_STATUS_EOS;
			lck_mtx_unlock(&az_vdec_mtx);
			return 0;
		}
		sess->ack_drain = false;
		if (!az_hfi_send_sess_pkt(sess->hfi_sid, AZ_HFI_CMD_DRAIN,
		    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
		    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u)) {
			req->status = HAKIOS_VDEC_STATUS_ERROR;
		} else {
			thread_wakeup((event_t)&az_vdec_rx_wake);
			if (!az_vdec_wait_flag_locked(sess, &sess->ack_drain, timeout_ms)) {
				req->status = sess->got_error ? HAKIOS_VDEC_STATUS_ERROR : HAKIOS_VDEC_STATUS_AGAIN;
			} else {
				req->status = HAKIOS_VDEC_STATUS_OK;
			}
		}
		lck_mtx_unlock(&az_vdec_mtx);
		return 0;
	}

	/* FLUSH_RESET：安全停旧 HFI 会话并原地重建干净会话，并即时唤醒阻塞中的 DEQUEUE 线程 */
	{
		uint32_t old_sid = sess->hfi_sid;
		bool was_ip = sess->ip_started;
		bool was_op = sess->op_started;

		sess->ip_started = false;
		sess->op_started = false;
		sess->got_error = false;
		sess->reset_gen++;
		thread_wakeup((event_t)&sess->wait_ev);

		if (was_ip) {
			sess->ack_stop_ip = false;
			(void)az_hfi_send_sess_pkt(old_sid, AZ_HFI_CMD_STOP,
			    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
			    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u);
			(void)az_vdec_wait_flag_locked(sess, &sess->ack_stop_ip, 300u);
		}
		if (was_op) {
			sess->ack_stop_op = false;
			(void)az_hfi_send_sess_pkt(old_sid, AZ_HFI_CMD_STOP,
			    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
			    AZ_HFI_PAY_NONE, AZ_HFI_PORT_RAW, NULL, 0u);
			(void)az_vdec_wait_flag_locked(sess, &sess->ack_stop_op, 300u);
		}
		sess->ack_close = false;
		(void)az_hfi_send_sess_pkt(old_sid, AZ_HFI_CMD_CLOSE,
		    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
		    AZ_HFI_PAY_NONE, AZ_HFI_PORT_NONE, NULL, 0u);
		(void)az_vdec_wait_flag_locked(sess, &sess->ack_close, 300u);

		/* 等待并发 PSC 与在途 copyin/copyout 结束，原地保留已映射 out_pool 供下次 PSC 零分配热复用 */
		while ((sess->psc_in_progress || sess->copyout_inflight > 0u || sess->bs_inflight > 0u) &&
		    !az_vpu_leaving) {
			uint64_t dl;
			clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
			(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&sess->wait_ev,
			    THREAD_UNINT, dl);
		}
		if (sess->copyout_inflight == 0u) {
			void *zc_drops[HAKIOS_VDEC_MAX_ZC_SURFACES];
			uint32_t zc_ndrop = az_vdec_zc_unbind_locked(sess, zc_drops);
			if (zc_ndrop > 0u) {
				lck_mtx_unlock(&az_vdec_mtx);
				az_vdec_zc_drop_handles_unlocked(zc_drops, zc_ndrop);
				lck_mtx_lock(&az_vdec_mtx);
			}
		}
		if (sess->in_ready) {
			az_segbuf_zero_and_sync(&sess->buf_persist);
		}
		sess->done_head = 0u;
		sess->done_tail = 0u;
		sess->done_count = 0u;
		sess->bs_free_mask = (1u << AZ_VDEC_BS_SLOTS) - 1u;
		sess->draining = false;
		sess->got_eos = false;
		sess->got_error = false;
		sess->psc_pending = false;
		sess->csd_sent = false;
		bzero(sess->tags, sizeof(sess->tags));
		sess->hfi_sid = az_vdec_sid_gen++;
		if (sess->hfi_sid == 0u) {
			sess->hfi_sid = az_vdec_sid_gen++;
		}
		if (!az_vdec_send_input_config_and_start_locked(sess)) {
			sess->got_error = true;
			req->status = HAKIOS_VDEC_STATUS_ERROR;
		} else {
			req->status = HAKIOS_VDEC_STATUS_OK;
		}
	}
	lck_mtx_unlock(&az_vdec_mtx);
	return 0;
}

static int
az_vdec_ioc_bind_raw(struct az_vdec_session *sess, struct hakios_vdec_bind_raw *req)
{
	void *old_drops[HAKIOS_VDEC_MAX_ZC_SURFACES];
	void *new_handles[HAKIOS_VDEC_MAX_ZC_SURFACES];
	uint8_t *new_kvas[HAKIOS_VDEC_MAX_ZC_SURFACES];
	uint32_t new_sids[HAKIOS_VDEC_MAX_ZC_SURFACES];
	uint32_t old_ndrop = 0u, pinned = 0u;
	uint32_t count = req->count;

	req->bound_count = 0u;
	req->status = HAKIOS_VDEC_STATUS_ERROR;

	if (count == 0u) {
		lck_mtx_lock(&az_vdec_mtx);
		/* Wait for any active dequeue copyout before tearing down ZC SMMU mappings */
		bool busy_hw = false;
		for (uint32_t i = 0u; i < AZ_VDEC_MAX_RAW_SLOTS; i++) {
			if (sess->raw_zc_slot[i] > 0u) {
				busy_hw = true;
				break;
			}
		}
		for (uint32_t k = 0u; !busy_hw && k < sess->done_count && k < AZ_VDEC_DONE_SLOTS; k++) {
			uint32_t qi = (sess->done_head + k) % AZ_VDEC_DONE_SLOTS;
			if (sess->done_q[qi].zc_slot > 0u) {
				busy_hw = true;
			}
		}
		if (!busy_hw && sess->copyout_inflight == 0u) {
			old_ndrop = az_vdec_zc_unbind_locked(sess, old_drops);
			req->status = HAKIOS_VDEC_STATUS_OK;
		} else {
			/* Still in flight on HW: disarm new picks; teardown/PSC/flush will unmap safely */
			sess->zc_bound = false;
			req->status = HAKIOS_VDEC_STATUS_AGAIN;
		}
		lck_mtx_unlock(&az_vdec_mtx);
		az_vdec_zc_drop_handles_unlocked(old_drops, old_ndrop);
		return 0;
	}

	if (az_vdec_raw_zc == 0u || count > HAKIOS_VDEC_MAX_ZC_SURFACES) {
		return 0;
	}
	/* Reject duplicate SIDs upfront */
	for (uint32_t i = 0u; i < count; i++) {
		if (req->sids[i] == 0u) {
			return 0;
		}
		for (uint32_t j = 0u; j < i; j++) {
			if (req->sids[i] == req->sids[j]) {
				return 0;
			}
		}
		new_sids[i] = req->sids[i];
	}

	lck_mtx_lock(&az_vdec_mtx);
	if (!sess->sess_active || !sess->out_ready || !sess->op_started || az_vpu_leaving ||
	    sess->crop_x != 0u || sess->crop_y != 0u || sess->y_stride == 0u ||
	    sess->scan_y == 0u || sess->raw_need == 0u ||
	    sess->zc_bound || sess->zc_cnt != 0u || sess->zc_iova_blk_cnt != 0u) {
		req->stride_bytes = sess->y_stride;
		req->scan_y = sess->scan_y;
		req->raw_need = sess->raw_need;
		lck_mtx_unlock(&az_vdec_mtx);
		return 0;
	}
	uint32_t exp_stride = sess->y_stride;
	uint32_t exp_scan_y = sess->scan_y;
	uint32_t exp_need = sess->raw_need;
	uint32_t sz_each = (exp_need + 0xfffu) & ~0xfffu;
	uint32_t enter_gen = sess->reset_gen;
	uint32_t enter_sid = sess->hfi_sid;
	req->stride_bytes = exp_stride;
	req->scan_y = exp_scan_y;
	req->raw_need = exp_need;
	lck_mtx_unlock(&az_vdec_mtx);

	/* Pin and validate all MiniIOSurfaces outside az_vdec_mtx */
	for (uint32_t i = 0u; i < count; i++) {
		new_kvas[i] = NULL;
		new_handles[i] = NULL;
		if (!hakios_iosurface_pin_raw_vdec(new_sids[i], exp_stride, exp_scan_y, exp_need,
		    &new_kvas[i], &new_handles[i])) {
			az_vdec_zc_drop_handles_unlocked(new_handles, pinned);
			return 0;
		}
		pinned++;
	}

	lck_mtx_lock(&az_vdec_mtx);
	if (az_vpu_leaving || !sess->sess_active || !sess->out_ready || !sess->op_started ||
	    sess->hfi_sid != enter_sid || sess->reset_gen != enter_gen ||
	    sess->zc_bound || sess->zc_cnt != 0u || sess->zc_iova_blk_cnt != 0u ||
	    sess->y_stride != exp_stride || sess->scan_y != exp_scan_y || sess->raw_need != exp_need) {
		lck_mtx_unlock(&az_vdec_mtx);
		az_vdec_zc_drop_handles_unlocked(new_handles, pinned);
		return 0;
	}

	uint32_t blk_start = 0u, blk_cnt = 0u;
	uint64_t total_bytes = (uint64_t)count * (uint64_t)sz_each;
	if (!az_vdec_iova_alloc_locked(total_bytes, &blk_start, &blk_cnt)) {
		lck_mtx_unlock(&az_vdec_mtx);
		az_vdec_zc_drop_handles_unlocked(new_handles, pinned);
		return 0;
	}

	uint64_t base_off = az_vdec_iova_blk_to_off(blk_start);
	bool map_ok = true;
	for (uint32_t i = 0u; i < count; i++) {
		uint64_t iova_off = base_off + (uint64_t)i * (uint64_t)sz_each;
		if (!az_smmu_map_range_ex((vm_offset_t)new_kvas[i], sz_each, iova_off, false)) {
			for (uint32_t j = 0u; j < i; j++) {
				az_smmu_unmap_range_ex(sz_each, base_off + (uint64_t)j * (uint64_t)sz_each, false);
			}
			map_ok = false;
			break;
		}
	}
	if (!map_ok) {
		az_smmu_tlb_flush_cb();
		az_vdec_iova_free_locked(blk_start, blk_cnt);
		lck_mtx_unlock(&az_vdec_mtx);
		az_vdec_zc_drop_handles_unlocked(new_handles, pinned);
		return 0;
	}
	/* Single batched SMMU TLB invalidation for the entire zero-copy MiniIOSurface pool */
	az_smmu_tlb_flush_cb();

	sess->zc_iova_blk_start = blk_start;
	sess->zc_iova_blk_cnt = blk_cnt;
	sess->zc_sz_each = sz_each;
	sess->zc_stride = exp_stride;
	sess->zc_scan_y = exp_scan_y;
	sess->zc_cnt = count;
	for (uint32_t i = 0u; i < count; i++) {
		sess->zc_pool[i].sid = new_sids[i];
		sess->zc_pool[i].state = AZ_VDEC_ZC_FREE;
		sess->zc_pool[i].iova_off = base_off + (uint64_t)i * (uint64_t)sz_each;
		sess->zc_pool[i].kva = new_kvas[i];
		sess->zc_pool[i].handle = new_handles[i];
	}
	sess->zc_bound = true;
	req->bound_count = count;
	req->status = HAKIOS_VDEC_STATUS_OK;
	lck_mtx_unlock(&az_vdec_mtx);
	return 0;
}

static int
az_vdec_ioc_release_raw(struct az_vdec_session *sess, uint32_t sid)
{
	if (sid == 0u) {
		return 0;
	}
	lck_mtx_lock(&az_vdec_mtx);
	if (sess->zc_bound) {
		for (uint32_t i = 0u; i < sess->zc_cnt && i < HAKIOS_VDEC_MAX_ZC_SURFACES; i++) {
			if (sess->zc_pool[i].sid == sid && sess->zc_pool[i].state == AZ_VDEC_ZC_USER) {
				sess->zc_pool[i].state = AZ_VDEC_ZC_FREE;
				break;
			}
		}
	}
	lck_mtx_unlock(&az_vdec_mtx);
	return 0;
}

static int
az_vdec_dev_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flags, __unused struct proc *p)
{
	int m = minor(dev);

	if (m < 0 || (uint32_t)m >= HAKIOS_VDEC_MAX_SESSIONS || az_vpu_leaving || hakios_is_quiescing()) {
		return ENODEV;
	}
	switch (cmd) {
	case VDEC_IOC_OPEN:
		return az_vdec_ioc_open(&az_sessions[m], (struct hakios_vdec_open *)data);
	case VDEC_IOC_SUBMIT:
		return az_vdec_ioc_submit(&az_sessions[m], (const struct hakios_vdec_submit *)data);
	case VDEC_IOC_DEQUEUE:
		return az_vdec_ioc_dequeue(&az_sessions[m], (struct hakios_vdec_dequeue *)data);
	case VDEC_IOC_FLUSH:
		return az_vdec_ioc_flush(&az_sessions[m], (struct hakios_vdec_flush *)data);
	case VDEC_IOC_BIND_RAW_SURFACES:
		return az_vdec_ioc_bind_raw(&az_sessions[m], (struct hakios_vdec_bind_raw *)data);
	case VDEC_IOC_RELEASE_RAW_SURFACE:
		return az_vdec_ioc_release_raw(&az_sessions[m], *(const uint32_t *)data);
	default:
		return ENOTTY;
	}
}

static const struct cdevsw az_vdec_cdevsw = {
	.d_open = az_vdec_dev_open,
	.d_close = az_vdec_dev_close,
	.d_read = eno_rdwrt,
	.d_write = eno_rdwrt,
	.d_ioctl = az_vdec_dev_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0
};

static bool
az_vdec_register_cdev(void)
{
	thread_t rx_th = THREAD_NULL;
	int major;

	if (az_vdec_cdev_ready) {
		return true;
	}
	az_vpu_irq_arm_once();
	kern_return_t kr = kernel_thread_start_priority(az_vdec_rx_thread, NULL, AZ_VPU_RX_THREAD_PRI, &rx_th);
	int used_pri = AZ_VPU_RX_THREAD_PRI;
	if (kr != KERN_SUCCESS) {
		used_pri = 31;
		kr = kernel_thread_start(az_vdec_rx_thread, NULL, &rx_th);
	}
	if (kr == KERN_SUCCESS) {
		thread_deallocate(rx_th);
	} else {
		az_vpu_irq_detach_all();
		az_log("AdrenoZero-VPU: M2-B FAIL: spawn rx dispatch thread failed\n");
		return false;
	}
	major = cdevsw_add(-1, &az_vdec_cdevsw);
	if (major < 0 ||
	    devfs_make_node_clone(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666,
	        az_vdec_dev_clone, "hakios-vdec") == NULL) {
		az_log("AdrenoZero-VPU: M2-B FAIL: register /dev/hakios-vdec failed (major=%d)\n", major);
		return false;
	}
	(void)PE_parse_boot_argn("vdec_ios_fast", &az_vdec_ios_fast, sizeof(az_vdec_ios_fast));
	(void)PE_parse_boot_argn("vdec_raw_zc", &az_vdec_raw_zc, sizeof(az_vdec_raw_zc));
	az_log("AdrenoZero-VPU: r888 ZC16 pool max_zc=%u raw_zc=%u\n",
	    (unsigned)HAKIOS_VDEC_MAX_ZC_SURFACES, az_vdec_raw_zc);
	az_vdec_cdev_ready = true;
	az_log("AdrenoZero-VPU: M2-B READY: /dev/hakios-vdec (0666, max_sessions=%u, irq=%d intid=%u pri=%d, 2GB SMMU pool, H264+HEVC 4K)\n",
	    HAKIOS_VDEC_MAX_SESSIONS, (int)az_vpu_irq_attached, AZ_VPU_GIC_INTID, used_pri);
	return true;
}

#include "hakios.fuxi_venc_bind.inc"

/* ---- 异步 M1 引导线程与自注册/关机入口 ------------------------------------------------------------- */

static bool
az_is_fuxi_board(void)
{
	DTEntry entry;
	const void *prop = NULL;
	unsigned int prop_len = 0;

	if (SecureDTLookupEntry(NULL, "/arm-io", &entry) == kSuccess &&
	    SecureDTGetProperty(entry, "device_type", &prop, &prop_len) == kSuccess &&
	    prop != NULL && prop_len >= 4) {
		if (strncmp((const char *)prop, "fuxi", 4) == 0) {
			return true;
		}
	}
	return false;
}

static void
az_vpu_boot_thread(void *arg __unused, wait_result_t wr __unused)
{
	struct az_vpu_fw_blob fw;

	az_vpu_state = AZ_VPU_PROBING;
	az_log("AdrenoZero-VPU: M1 bring-up thread started (waiting for rootvnode...)\n");

	/* 等待 bsd_init() 完成根文件系统挂载 (rootvnode != NULLVP)，最多 60s */
	for (unsigned waited = 0; waited < 300u && rootvnode == NULLVP && !az_vpu_leaving; waited++) {
		az_sleep_ms(200u);
	}
	if (az_vpu_leaving || rootvnode == NULLVP) {
		az_log("AdrenoZero-VPU: step0 FAIL: rootvnode not ready (leaving=%d)\n", (int)az_vpu_leaving);
		az_vpu_state = AZ_VPU_FAULT;
		goto done;
	}
	/* 礼让早期 Wi-Fi / ADSP / MPSS / DPU 完成核心并发初始化 1.5s，零抢 TrustZone/RPMh/SMMU 锁且提前就绪 */
	for (unsigned w = 0; w < 6u && !az_vpu_leaving; w++) {
		az_sleep_ms(250u);
	}
	if (az_vpu_leaving) {
		az_vpu_state = AZ_VPU_OFF;
		goto done;
	}
	az_log("AdrenoZero-VPU: rootvnode ready, starting SM8550 Iris v3 PAS 9 sequence\n");

	if (!az_io_map_aligned(AZ_GCC_VIDEO_WIN_PHYS, AZ_GCC_VIDEO_WIN_SIZE, &win_gcc) ||
	    !az_io_map_aligned(AZ_VIDEOCC_PHYS, AZ_VIDEOCC_SIZE, &win_vcc) ||
	    !az_io_map_aligned(AZ_IRIS_PHYS, AZ_IRIS_SIZE, &win_iris)) {
		az_log("AdrenoZero-VPU: FAIL: 16KB-aligned MMIO map failed\n");
		az_vpu_state = AZ_VPU_FAULT;
		goto done;
	}

	if (!az_fw_load_and_parse(&fw)) {
		az_vpu_state = AZ_VPU_FAULT;
		goto done;
	}
	az_vpu_state = AZ_VPU_FW_LOADED;

	az_vpu_hw_touched = true;
	if (!az_clocks_and_power_up()) {
		az_fw_release(&fw);
		az_vpu3_power_down_all();
		az_vpu_state = AZ_VPU_FAULT;
		goto done;
	}
	az_vpu_state = AZ_VPU_CLOCKS_ON;

	if (!az_smmu_map_uc_region()) {
		az_fw_release(&fw);
		az_vpu3_power_down_all();
		az_vpu_state = AZ_VPU_FAULT;
		goto done;
	}
	az_hfi_queues_setup();
	az_vpu_state = AZ_VPU_SMMU_READY;

	if (!az_fw_write_reserved_ram(&fw) || !az_pas_auth_and_start(&fw)) {
		az_fw_release(&fw);
		az_vpu3_power_down_all();
		az_vpu_state = AZ_VPU_FAULT;
		goto done;
	}
	az_fw_release(&fw);
	az_vpu_state = AZ_VPU_PAS_BOOTED;

	if (!az_vpu3_boot_xtensa()) {
		az_vpu3_power_down_all();
		az_vpu_state = AZ_VPU_FAULT;
		goto done;
	}
	az_vpu_state = AZ_VPU_CTRL_READY;

	if (!az_hfi_sys_init_handshake()) {
		az_vpu3_power_down_all();
		az_vpu_state = AZ_VPU_FAULT;
		goto done;
	}

	az_vpu_state = AZ_VPU_HFI_READY;
	az_log("AdrenoZero-VPU: M1 ALL GREEN (state=%d, fw=\"%s\")\n", az_vpu_state, az_vpu_fw_ver);

	/* 先尝试 SM8550 硬件 dma-coherent 像素自证（免 dc civac）；若未全中自动安全回退 NC + dc civac */
	bool m2_ok = az_vpu_m2_selftest(true);
	if (!m2_ok && !az_vpu_leaving) {
		az_log("AdrenoZero-VPU: M2-A coherent self-proof missed, falling back to NC + dc civac\n");
		m2_ok = az_vpu_m2_selftest(false);
	}
	if (m2_ok) {
		az_vpu_state = AZ_VPU_M2_PASS;
		az_log("AdrenoZero-VPU: M2-A ALL GREEN (state=%d, coh=%d)\n",
		    az_vpu_state, (int)az_vpu_dma_coherent);
		/* 先注册 /dev/hakios-vdec 与 GIC SPI 174 RX 线程，再跑 M2-ENC 硬件编码自检并注册 /dev/hakios-venc */
		if (az_vdec_register_cdev()) {
			(void)az_venc_m2_selftest();
			(void)az_venc_register_cdev();
		}
		/* 开机实机闭环验证 深度折叠 -> 热唤醒 -> 深度折叠（严格仅在零活跃会话且未退场时执行） */
		lck_mtx_lock(&az_vdec_mtx);
		if (az_vdec_active_cnt == 0u && !az_vpu_leaving && !hakios_is_quiescing()) {
			az_vpu_suspend_locked();
			if (az_vdec_active_cnt == 0u && !az_vpu_leaving && !hakios_is_quiescing() && az_vpu_resume_locked()) {
				if (az_vdec_active_cnt == 0u && !az_vpu_leaving && !hakios_is_quiescing()) {
					az_vpu_suspend_locked();
				}
			}
		}
		lck_mtx_unlock(&az_vdec_mtx);
	} else {
		/* 无活跃解码会话时立即进入深度低功耗折叠态，死守 ~663 mA 史低静默功耗 */
		lck_mtx_lock(&az_vdec_mtx);
		az_vpu_suspend_locked();
		lck_mtx_unlock(&az_vdec_mtx);
	}

done:
	thread_terminate(current_thread());
}

void
hakios_fuxi_vdec_quiesce(void)
{
	/*
	 * loader_return() 在 psci_smp_stop_others() 停掉其余 CPU 后的单核关中断态调用本函数：
	 * 严禁调用 thread_wakeup / lck_mtx_lock / kmem_free（防止调度锁/VM 锁/跨核 TLB shootdown 永久锁死）；
	 * 仅无锁有界执行硬件断电、PAS 9 SHUTDOWN 与 SMMU 解绑（随后 loader_jump(0,0) 即交还整机 RAM）。
	 */
	az_vpu_leaving = true;
	if (!az_vpu_hw_touched) {
		az_log("AdrenoZero-VPU: quiesce skipped (idle/disabled, 0 MMIO, 0 SMC)\n");
		return;
	}
	az_log("AdrenoZero-VPU: quiesce shutting down Iris v3 (state=%d pas=%d ctrl=%d hfi=%d pc=%d irq=%u spur=%u fb=%d kept_hit=%u/%u)\n",
	    az_vpu_state, (int)az_pas_active, (int)az_ctrl_booted, (int)az_hfi_ready, (int)az_vpu_power_collapsed,
	    __atomic_load_n(&az_vpu_irq_count, __ATOMIC_RELAXED),
	    __atomic_load_n(&az_vpu_irq_spurious, __ATOMIC_RELAXED),
	    (int)__atomic_load_n(&az_vpu_irq_fallback, __ATOMIC_RELAXED),
	    az_vdec_in_pool_hits, az_vdec_out_pool_hits);
	az_vpu3_power_down_all();
	az_vpu_hw_touched = false;
	az_vpu_state = AZ_VPU_OFF;
	az_log("AdrenoZero-VPU: venc summary selftest=%u ready=%u opens=%llu subs=%llu frames=%llu bytes=%llu errs=%llu quar=%u\n",
	    az_venc_selftest_passed, (unsigned)az_venc_cdev_ready,
	    (unsigned long long)az_venc_stat_opens, (unsigned long long)az_venc_stat_subs,
	    (unsigned long long)az_venc_stat_frames, (unsigned long long)az_venc_stat_bytes,
	    (unsigned long long)az_venc_stat_errs, az_venc_quarantine_cnt);
	az_log("AdrenoZero-VPU: quiesce complete (safe)\n");
}

__startup_func
static void
fuxi_vdec_startup(void)
{
	thread_t th = THREAD_NULL;

	if (!az_is_fuxi_board()) {
		return;
	}
	(void)PE_parse_boot_argn("fuxi_vdec", &az_vpu_enable_arg, sizeof(az_vpu_enable_arg));
	if (az_vpu_enable_arg == 0u) {
		az_log("AdrenoZero-VPU: standby (pass fuxi_vdec=1 to enable SM8550 Iris v3 M1)\n");
		return;
	}
	if (kernel_thread_start(az_vpu_boot_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		az_log("AdrenoZero-VPU: failed to spawn bring-up thread\n");
		az_vpu_state = AZ_VPU_FAULT;
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, fuxi_vdec_startup);
