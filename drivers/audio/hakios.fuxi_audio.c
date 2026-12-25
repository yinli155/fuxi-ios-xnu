/*
 * Xiaomi 13 (fuxi, SM8550) speaker audio driver:
 *   - apps_smmu pass-through for AudioReach streams (0x1001, 0x1081, 0x1061)
 *   - 64 KiB low-4G DMA period buffer (from loader's fuxi_low_pa + 0x4000)
 *   - TLMM pinmux (Secondary MI2S gpio121..124, QUP2 SE0 I2C gpio0/1,
 *     Top speaker RCV switch gpio68, CS35L41 resets gpio182/183)
 *   - GCC QUP2 clock votes & GENI I2C engine (0x00880000) at 400 kHz
 *   - Dual Cirrus Logic CS35L41 amplifiers (0x42 Top/Left slot 0, 0x40 Bottom/Right slot 1)
 *     with OTP trim unpack, revision errata, internal boost config, direct ASP->DAC path
 *   - SM8550 AudioReach GPR playback graph (Secondary I2S SD1, 48 kHz 16-bit stereo)
 *   - /dev/hakios-audio sink integration + optional boot test tone (fuxi_audio=2)
 *
 * Boot arguments:
 *   fuxi_audio=0  off (default)
 *   fuxi_audio=1  bring up hardware & serve /dev/hakios-audio
 *   fuxi_audio=2  play a short stereo verification tone, then serve /dev/hakios-audio
 *   fuxi_audio_atten=N  extra digital attenuation in dB (default 0)
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/hakios.audio.h>
#include "hakios_r930_bg_freeze.h"
#include "hakios_r931_bg_freeze_v2.h"
#include "hakios_r939_k50_smooth_freeze.h"
#include "hakios_r947_k55_fusion.h"
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/memory_types.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern kern_return_t thread_terminate(thread_t thread);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);

/* ---- SM8550 fuxi hardware map ----------------------------------------------------------------------- */

#define FUXI_SMMU_BASE          0x15000000ULL
#define FUXI_SMMU_SIZE          0x000d0000ULL
#define FUXI_TLMM_BASE          0x0f100000ULL
#define FUXI_GCC_BASE           0x00100000ULL
#define FUXI_QUP2_SE0_BASE      0x00880000ULL
#define FUXI_QUP2_SE0_SIZE      0x00004000ULL

#define GCC_GPLL0_MODE          0x00000u
#define GCC_GPLL0_ENABLE        0x52018u
#define GCC_QUP2_VOTE_REG       0x52010u
#define GCC_QUP2_VOTE_BITS      0x0001fu
#define GCC_QUP2_S0_RCG         0x1e010u
#define GCC_CBCR_CLK_OFF        (1u << 31)

#define GPIO_I2C_SDA            0u      /* QUP2 SE0 I2C SDA (mirb func 2) */
#define GPIO_I2C_SCL            1u      /* QUP2 SE0 I2C SCL (mirb func 2) */
#define GPIO_RCV_SWITCH         68u     /* low = speaker mode on Top amp */
#define GPIO_AMP_TOP_IRQ        98u     /* cs35l41@42 active-low INT */
#define GPIO_AMP_BOT_IRQ        99u     /* cs35l41@40 active-low INT */
#define GPIO_AMP_TOP_RST        182u    /* cs35l41@42 (Top / Left) */
#define GPIO_AMP_BOT_RST        183u    /* cs35l41@40 (Bottom / Right) */

/* GENI I2C register offsets */
#define GENI_CLK_CFG            0x048u
#define GENI_HW_PARAM_0         0x050u
#define GENI_IF_DISABLE         0x064u
#define GENI_FW_REVISION        0x068u
#define GENI_BYTE_GRAN          0x254u
#define GENI_DMA_MODE           0x258u
#define GENI_TX_PACK0           0x260u
#define GENI_TX_PACK1           0x264u
#define GENI_TX_LEN             0x26cu
#define GENI_RX_LEN             0x270u
#define GENI_SCL_COUNTERS       0x278u
#define GENI_RX_PACK0           0x284u
#define GENI_RX_PACK1           0x288u
#define GENI_M_CMD0             0x600u
#define GENI_M_CMD_CTRL         0x604u
#define GENI_M_IRQ_STATUS       0x610u
#define GENI_M_IRQ_EN           0x614u
#define GENI_M_IRQ_CLEAR        0x618u
#define GENI_TX_FIFO            0x700u
#define GENI_RX_FIFO            0x780u
#define GENI_RX_FIFO_STATUS     0x804u
#define GENI_TX_WATERMARK       0x80cu
#define GENI_RX_WATERMARK       0x810u
#define GENI_RX_RFR_WATERMARK   0x814u
#define GENI_SE_IRQ_EN          0xe1cu

#define GENI_M_CMD_DONE         (1u << 0)
#define GENI_M_CMD_OVERRUN      (1u << 1)
#define GENI_M_ILLEGAL_CMD      (1u << 2)
#define GENI_M_CMD_FAILURE      (1u << 3)
#define GENI_M_CMD_CANCEL       (1u << 4)
#define GENI_M_CMD_ABORT        (1u << 5)
#define GENI_M_GP_IRQ           (0x3fu << 9)
#define GENI_M_TX_WATERMARK     (1u << 30)
#define GENI_M_ERRORS           (GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_CMD_FAILURE | GENI_M_GP_IRQ)
#define GENI_M_IRQ_WANTED       (GENI_M_CMD_DONE | GENI_M_ERRORS | GENI_M_CMD_CANCEL | GENI_M_CMD_ABORT | GENI_M_TX_WATERMARK)
#define GENI_SE_M_IRQ_EN        (1u << 2)
#define GENI_CMD_CTRL_ABORT     (1u << 1)
#define GENI_CMD_CTRL_CANCEL    (1u << 2)
#define GENI_PROTO_I2C          3u
#define GENI_OP_WRITE           1u
#define GENI_OP_READ            2u
#define GENI_STOP_STRETCH       (1u << 2)

/* Clock divider/SCL timings from fuxi i2c-msm-geni.ko geni_i2c_clk_map (19.2 MHz DFS level) */
#define GENI_I2C_CLK_CFG_400K   ((2u << 4) | 1u)
#define GENI_I2C_SCL_400K       ((7u << 20) | (10u << 10) | 24u)
#define GENI_I2C_CLK_CFG_100K   ((7u << 4) | 1u)
#define GENI_I2C_SCL_100K       ((10u << 20) | (11u << 10) | 26u)

/* ---- Cirrus Logic CS35L41 registers ----------------------------------------------------------------- */

#define CS35L41_DEVID                   0x00000000u
#define CS35L41_REVID                   0x00000004u
#define CS35L41_OTPID                   0x00000010u
#define CS35L41_TEST_KEY_CTL            0x00000040u
#define CS35L41_OTP_MEM0                0x00000400u
#define CS35L41_PWR_CTRL1               0x00002014u
#define CS35L41_PWR_CTRL2               0x00002018u
#define CS35L41_PWR_CTRL3               0x0000201Cu
#define CS35L41_GPIO_PAD_CONTROL        0x0000242Cu
#define CS35L41_PLL_CLK_CTRL            0x00002C04u
#define CS35L41_GLOBAL_CLK_CTRL         0x00002C0Cu
#define CS35L41_TST_FS_MON0             0x00002D10u
#define CS35L41_BSTCVRT_VCTRL1          0x00003800u
#define CS35L41_BSTCVRT_VCTRL2          0x00003804u
#define CS35L41_BSTCVRT_PEAK_CUR        0x00003808u
#define CS35L41_BSTCVRT_COEFF           0x00003810u
#define CS35L41_BSTCVRT_SLOPE_LBST      0x00003814u
#define CS35L41_BSTCVRT_DCM_CTRL        0x0000381Cu
#define CS35L41_VIMON_SPKMON_RESYNC     0x00004100u
#define CS35L41_VPVBST_FS_SEL           0x00004400u
#define CS35L41_SP_ENABLES              0x00004800u
#define CS35L41_SP_FORMAT               0x00004808u
#define CS35L41_SP_HIZ_CTRL             0x0000480Cu
#define CS35L41_SP_FRAME_RX_SLOT        0x00004820u
#define CS35L41_SP_RX_WL                0x00004840u
#define CS35L41_DAC_PCM1_SRC            0x00004C00u
#define CS35L41_ASP_TX3_SRC             0x00004C28u
#define CS35L41_ASP_TX4_SRC             0x00004C2Cu
#define CS35L41_AMP_DIG_VOL_CTRL        0x00006000u
#define CS35L41_AMP_GAIN_CTRL           0x00006C04u
#define CS35L41_OTP_TRIM_30             0x00007418u
#define CS35L41_IRQ1_STATUS1            0x00010010u
#define CS35L41_IRQ1_STATUS2            0x00010014u
#define CS35L41_IRQ1_STATUS3            0x00010018u
#define CS35L41_IRQ1_STATUS4            0x0001001Cu
#define CS35L41_IRQ1_RAW_STATUS3        0x00010098u
#define CS35L41_IRQ1_MASK1              0x00010110u
#define CS35L41_IRQ1_DB3                0x00010318u
#define CS35L41_IRQ2_DB3                0x00010B18u
#define CS35L41_GPIO2_CTRL1             0x0001100Cu
#define CS35L41_DSP1_CCM_CORE_CTRL      0x02BC1000u
#define CS35L41_DSP1_XM_ACCEL_PL0_PRI   0x02BC2020u
#define CS35L41_DSP1_YM_ACCEL_PL0_PRI   0x02BC20E0u

#define CS35L41_CHIP_ID                 0x35a40u
#define CS35L41R_CHIP_ID                0x35b40u
#define CS35L41_REVID_A0                0xA0u
#define CS35L41_REVID_B0                0xB0u
#define CS35L41_REVID_B2                0xB2u

#define CS35L41_OTP_BOOT_DONE           0x02u
#define CS35L41_OTP_BOOT_ERR            0x80000000u
#define CS35L41_PUP_DONE_MASK           0x01000000u
#define CS35L41_PDN_DONE_MASK           0x00800000u
#define CS35L41_PLL_LOCK_BIT            (1u << 1)
#define CS35L41_IRQ1_ERR_MASK           0x800281C0u /* AMP_SHORT | TEMP_ERR | TEMP_WARN | BST_SHORT | BST_UVP | BST_OVP */
#define CS35L41_AMP_PCM_VOL_MUTE        0x4CFu
#define CS35L41_OTP_SIZE_WORDS          32u

/* ---- GPR & AudioReach constants --------------------------------------------------------------------- */

#define GPR_HEADER_BYTES                24u
#define GPR_VERSION                     0u
#define GPR_DOMAIN_ADSP                 2u
#define GPR_DOMAIN_APPS                 3u
#define GPR_PORT_APM                    1u
#define GPR_CLIENT_PORT                 0x2001u
#define GPR_MAX_PACKET                  512u

#define GPR_OP_BASIC_RESULT             0x02001005u
#define GPR_OP_APM_GET_SPF_STATE        0x01001021u
#define GPR_OP_APM_SPF_STATE            0x02001007u

/* Q6PRM (Power Resource Manager) constants from Linux v6.12 q6prm.c / q6prm.h */
#define AR_PRM_IID                      2u
#define PRM_OP_REQ_HW_RSC               0x0100100Fu
#define PRM_OP_RSP_REQ_HW_RSC           0x02001002u
#define PRM_OP_REL_HW_RSC               0x01001010u
#define PRM_OP_RSP_REL_HW_RSC           0x02001003u
#define PARAM_PRM_HW_CORE               0x08001032u
#define PARAM_PRM_AUDIO_HW_CLK          0x0800102Cu
#define PRM_HW_CORE_LPASS               1u
#define PRM_HW_CORE_DCODEC              2u
#define PRM_CLK_VA_CORE_MCLK            0x307u
#define PRM_CLK_VA_CORE_2X_MCLK         0x308u
#define PRM_CLK_TX_CORE_MCLK            0x30cu
#define PRM_CLK_TX_CORE_NPL_MCLK        0x30du
#define PRM_CLK_ATTR_COUPLE_NO          1u
#define PRM_CLK_ROOT_DEFAULT            0u
#define PRM_CLK_19P2_MHZ                19200000u

#define AR_APM_IID                      1u
#define AR_VCPM_IID                     4u
#define AR_OP_GRAPH_OPEN                0x01001000u
#define AR_OP_GRAPH_PREPARE             0x01001001u
#define AR_OP_GRAPH_START               0x01001002u
#define AR_OP_GRAPH_STOP                0x01001003u
#define AR_OP_GRAPH_CLOSE               0x01001004u
#define AR_OP_SET_CFG                   0x01001006u
#define AR_OP_GET_CFG                   0x01001007u
#define AR_OP_RSP_GET_CFG               0x02001000u
#define AR_OP_MEM_MAP                   0x0100100Cu
#define AR_OP_MEM_UNMAP                 0x0100100Du
#define AR_OP_MEM_MAP_DONE              0x02001001u
#define AR_OP_WRITE                     0x0400100Au
#define AR_OP_WRITE_DONE                0x05001004u
#define AR_OP_READ                      0x0400100Bu
#define AR_OP_READ_DONE                 0x05001005u

#define AR_MOD_WR_SHMEM                 0x07001000u
#define AR_MOD_RD_SHMEM                 0x07001001u
#define AR_MOD_PCM_CNV                  0x07001003u
#define AR_MOD_PCM_ENC                  0x07001004u
#define AR_MOD_PCM_DEC                  0x07001005u
#define AR_MOD_PH_ENC                   0x07001008u
#define AR_MOD_PH_DEC                   0x07001009u
#define AR_MOD_I2S_SINK                 0x0700100Au
#define AR_MOD_SPLITTER                 0x07001011u
#define AR_MOD_MFC                      0x07001015u
#define AR_MOD_CODEC_DMA_SRC            0x07001024u
#define AR_MOD_SAMPLE_SLIP              0x07001035u
#define AR_MOD_SMART_SYNC               0x0700103Cu
#define AR_MOD_MAILBOX_TX               0x07001056u
#define AR_MOD_MAILBOX_RX               0x07001057u
#define AR_MOD_TRM                      0x07001087u

#define AR_SG_PLAY                      0x4001u
#define AR_SG_MIC_FE                    0x4002u
#define AR_SG_SPEAKER                   0x4005u
#define AR_SG_MIC_BE                    0x4006u
#define AR_SG_VOICE_RX                  0x4010u
#define AR_SG_VOICE_TX                  0x4011u
#define AR_SG_VOICE_TX_SS               0x4012u
#define AR_SG_VOICE_RX_TRM              0x4013u
#define AR_SG_VOICE_RX_PP               0x4014u
#define AR_SG_VOICE_RX_TAP              0x4015u
#define AR_SG_VOICE_TX_TAP              0x4016u
#define AR_CONT_VOICE_SPK_BE            0xE005u
#define AR_CONT_VOICE_MIC_BE            0xE006u
#define AR_CONT_VOICE_RX                0xE010u
#define AR_CONT_VOICE_TX                0xE011u
#define AR_CONT_VOICE_TX_SS             0xE012u
#define AR_CONT_VOICE_RX_TRM            0xE013u
#define AR_CONT_VOICE_RX_PP             0xE014u
#define AR_CONT_VOICE_RX_TAP            0xE015u
#define AR_CONT_VOICE_TX_TAP            0xE016u
#define AR_IID_PLAY_SHMEM               0x6001u
#define AR_IID_PLAY_DEC                 0x6002u
#define AR_IID_PLAY_CNV                 0x6003u
#define AR_IID_MIC_CNV                  0x6021u
#define AR_IID_MIC_ENC                  0x6022u
#define AR_IID_MIC_SHMEM                0x6023u
#define AR_IID_SPEAKER_I2S              0x6051u
#define AR_IID_MIC_DMA                  0x6061u
#define AR_IID_VOICE_RX_MBOX            0x6101u
#define AR_IID_VOICE_DEC                0x6102u
#define AR_IID_VOICE_TRM                0x6103u
#define AR_IID_VOICE_RX_MFC             0x6104u
#define AR_IID_VOICE_RX_CNV             0x6105u
#define AR_IID_VOICE_RX_SPLIT           0x6106u
#define AR_IID_VOICE_RX_TAP_ENC         0x6107u
#define AR_IID_VOICE_RX_TAP_SHM         0x6108u
#define AR_IID_VOICE_RX_SLIP            0x6109u
#define AR_IID_VOICE_TX_MFC             0x6111u
#define AR_IID_VOICE_ENC                0x6112u
#define AR_IID_VOICE_TX_MBOX            0x6113u
#define AR_IID_VOICE_TX_SS              0x6114u
#define AR_IID_VOICE_TX_CNV             0x6115u
#define AR_IID_VOICE_TX_SLIP            0x6116u
#define AR_IID_VOICE_TX_SPLIT           0x6117u
#define AR_IID_VOICE_TX_TAP_ENC         0x6118u
#define AR_IID_VOICE_TX_TAP_SHM         0x6119u

#define PARAM_HEADER                    16u
#define CMD_HEADER                      16u
#define PARAM_CONTAINER_CONFIG          0x08001000u
#define PARAM_SG_CONFIG                 0x08001001u
#define PARAM_MODULE_LIST               0x08001002u
#define PARAM_MODULE_PROP               0x08001003u
#define PARAM_MODULE_CONN               0x08001004u
#define PARAM_SG_LIST                   0x08001005u
#define PARAM_RD_SHMEM_CFG              0x08001007u
#define PARAM_PCM_OUTPUT                0x08001008u
#define PARAM_MEDIA_FORMAT              0x0800100Cu
#define PROP_SG_PERF                    0x0800100Eu
#define PROP_SG_DIRECTION               0x0800100Fu
#define PROP_SG_SCENARIO                0x08001010u
#define PROP_CONT_CAPS                  0x08001011u
#define PROP_CONT_POS                   0x08001012u
#define PROP_CONT_STACK                 0x08001013u
#define PROP_CONT_DOMAIN                0x08001014u
#define PROP_PORT_INFO                  0x08001015u
#define PARAM_HW_EP_MF                  0x08001017u
#define PARAM_FRAME_SIZE_FACTOR         0x08001018u
#define PARAM_I2S_INTF                  0x08001019u
#define PARAM_MFC_CHMIXER_COEFF         0x0800101Fu
#define PARAM_MFC_OUTPUT_MF             0x08001024u
#define PARAM_MODULE_ENABLE             0x08001026u
#define PARAM_MODULE_CTRL_LINK_CFG      0x08001061u
#define PROP_CTRL_LINK_INTENT_LIST      0x08001062u
#define PARAM_CODEC_DMA_INTF            0x08001063u
#define INTENT_ID_MODULE_INSTANCE_INFO  0x08001089u
#define INTENT_ID_TIMER_DRIFT_INFO      0x080010C2u
#define PROP_CONT_PARENT                0x080010CBu
#define PROP_SG_VSID                    0x080010CCu
#define PARAM_REAL_MODULE_ID            0x0800100Bu
#define PARAM_MAILBOX_CFG               0x080010DFu
#define PROP_CTRL_LINK_PEER_DOMAIN      0x0800136Fu
#define PARAM_VCPM_VOICE_CFG            0x08001162u
#define VCPM_CAL_KEY_VOLUME_LEVEL       0x08001166u
#define VCPM_CAL_KEY_BWE                0x08001167u
#define VCPM_CAL_KEY_VOL_BOOST          0x080011B6u
#define PARAM_VCPM_CAL_KEYS             0x0800116Bu
#define PARAM_VCPM_NUM_VOL_STEPS        0x0800116Cu
#define PARAM_VCPM_CLK_CTRL             0x080011AEu
#define PARAM_VCPM_VSID                 0x080011BCu
#define PARAM_VCPM_ACTIVE_CAL_KEYS      0x080011C1u
#define PARAM_VCPM_TX_CH_INFO           0x08001310u
#define PROP_CONT_HEAP_ID               0x08001174u
#define PARAM_HW_EP_POWER_MODE          0x08001176u
#define PROP_CONT_PEER_HEAP_ID          0x0800124Du
#define VCPM_PROP_TAG_INFO              0x080011B2u
#define VCPM_TAG_ENCODER                0x08001177u
#define VCPM_TAG_TX_MAILBOX             0x08001178u
#define VCPM_TAG_DECODER                0x0800117Bu
#define VCPM_TAG_RX_MAILBOX             0x0800117Cu
#define VCPM_TAG_RX_TRM                 0x080011ACu
#define VCPM_TAG_TX_SMART_SYNC          0x080011ADu
#define VSID_SUB1                       0x11C05000u

#define CONTAINER_SC                    0x0B001000u
#define CONTAINER_GC                    0x0B001001u
#define POS_STR_DEV                     3u
#define POS_DEVICE                      4u
#define MEDIA_PCM                       0x09001000u
#define PERF_LOW_POWER                  1u
#define PERF_LOW_LATENCY                2u
#define DIR_TX                          1u
#define DIR_RX                          2u
#define SCENARIO_PLAYBACK               1u
#define SCENARIO_RECORD                 2u
#define SCENARIO_VOICE_CALL             3u
#define SCENARIO_DONT_CARE              0xFFFFFFFFu
#define LPAIF_CODEC_RXTX                1u
#define CODEC_DMA_IDX_TX3               4u /* TX0=1, TX1=2, TX2=3, TX3=4 */

/* SM8550 fuxi microphone hardware map (verified from sm8550-xiaomi-fuxi.dts) */
#define FUXI_VA_MACRO_BASE              0x06d44000ULL
#define FUXI_VA_MACRO_SIZE              0x00001000ULL
#define FUXI_VA_SWR_BASE                0x06d30000ULL
#define FUXI_VA_SWR_SIZE                0x00006000ULL
#define FUXI_TX_MACRO_BASE              0x06ae0000ULL
#define FUXI_TX_MACRO_SIZE              0x00001000ULL
#define FUXI_LPI_TLMM_BASE              0x06e80000ULL
#define FUXI_LPI_TLMM_SIZE              0x00010000ULL
#define FUXI_LPI_SLEW_BASE              0x0725a000ULL
#define FUXI_LPI_SLEW_SIZE              0x00001000ULL
#define GPIO_WCD_RST                    108u

/* Capture geometry: 48 kHz, 16-bit mono, 20 ms periods in upper 32 KiB of fa.dma_va */
#define FA_MIC_PERIOD_FRAMES            960u
#define FA_MIC_PERIOD_BYTES             (FA_MIC_PERIOD_FRAMES * 2u) /* 1920 bytes */
#define FA_MIC_DMA_BASE_OFF             0x8000u
#define FA_MIC_DMA_SLOT_STRIDE          4096u
#define FA_MIC_DMA_SLOTS                8u
#define FA_MIC_IN_FLIGHT                4u
#define FA_MIC_RING_FRAMES              16384u
#define FA_MIC_RING_KEEP                1920u
#define FA_MIC_RING_MOST                4800u
#define POS_STREAM                      1u
#define DOMAIN_ADSP                     2u
#define STACK_BYTES                     8192u
#define OUT_PORT                        1u
#define IN_PORT                         2u
#define LPAIF_MAIN                      0u
#define I2S_SECONDARY                   1u
#define I2S_SD1                         2u
#define WS_INTERNAL                     1u
#define INTERLEAVED                     1u
#define DEINTERLEAVED_UNPACKED          3u

/* Playback geometry: 48 kHz, 16-bit stereo, 10 ms periods */
#define FA_RATE                         48000u
#define FA_CHANNELS                     2u
#define FA_PERIOD_FRAMES                480u
#define FA_PERIOD_BYTES                 (FA_PERIOD_FRAMES * FA_CHANNELS * 2u) /* 1920 bytes */
#define FA_DMA_SLOTS                    16u
#define FA_DMA_BYTES                    (64u * 1024u)
#define FA_DMA_OFFSET                   0x4000u /* after 16 KiB ADSP PAS header in fuxi_low_pa */
#define FA_IN_FLIGHT                    6u      /* 60 ms ADSP 在途预缓冲 + 纯 1:1 零重采样 + 二阶 260Hz HPF + 平滑包络限幅 */
#define FA_AUDIO_THREAD_PRI             64      /* 高于视频渲染/Touch(47)/SpringBoard(45)，严格低于 DPU(92) */
#define FA_RING_FRAMES                  32768u  /* 682 ms 环形缓冲 (128 KiB) */
#define FA_RING_MASK                    (FA_RING_FRAMES - 1u)
#define FA_TAP_FRAMES                   16384u  /* 341 ms 系统内录环回缓冲 (/dev/hakios-audio-tap, 64 KiB) */
#define FA_TAP_MASK                     (FA_TAP_FRAMES - 1u)
#include "hakios_audio_pacing.h"
#include <machine/machine_routines.h>
#include "hakios_r954_k57_io_display.h"
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
static uint32_t fa_k57_idle_sleep_en = 1u;
#define FA_IDLE_STOP_MS                 4000u
#define FA_MEDIA_HEADROOM_EIGHTHS       16u     /* 媒体/通知默认 -2.000 dB，配合 120Hz 自然高通 + 24000 透明限幅 + 增益 15/16 饱满清晰 */
#define FA_GPR_RING_SIZE                32u
#define FA_GPR_MSG_MAX                  128u

/* ---- helpers ---------------------------------------------------------------------------------------- */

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

static uint64_t
now_ms(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static uint32_t __attribute__((noinline))
mmio_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v;
	vm_offset_t addr = base + off;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (v) : "r" (addr) : "memory");
	return v;
}

static void __attribute__((noinline))
mmio_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	vm_offset_t addr = base + off;

	/* General register store + barrier for Qualcomm firmware-emulated SMMU and MMIO */
	__asm__ volatile ("str %w0, [%1]\n\tdsb sy" :: "r" (v), "r" (addr) : "memory");
}

static void
dcache_clean(const void *p, size_t len)
{
	uint64_t ctr;
	__asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
	size_t line = 4u << ((ctr >> 16) & 15u);
	uintptr_t end = (uintptr_t)p + len;

	for (uintptr_t a = (uintptr_t)p & ~(line - 1u); a < end; a += line) {
		__asm__ volatile ("dc cvac, %0" :: "r" (a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
dcache_inval(void *p, size_t len)
{
	uint64_t ctr;
	__asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
	size_t line = 4u << ((ctr >> 16) & 15u);
	uintptr_t end = (uintptr_t)p + len;

	for (uintptr_t a = (uintptr_t)p & ~(line - 1u); a < end; a += line) {
		__asm__ volatile ("dc ivac, %0" :: "r" (a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

struct fa_mmio {
	vm_offset_t map_va;
	vm_size_t map_sz;
	vm_offset_t va;
};

static bool
fa_mmio_map(uint64_t phys, uint64_t size, struct fa_mmio *out)
{
	uint64_t base = phys & ~(uint64_t)PAGE_MASK;
	uint64_t off = phys - base;
	vm_size_t sz = (vm_size_t)((off + size + PAGE_MASK) & ~(uint64_t)PAGE_MASK);
	vm_offset_t m = ml_io_map_unmappable((vm_offset_t)base, sz, VM_WIMG_IO);

	if (m == 0) {
		bzero(out, sizeof(*out));
		return false;
	}
	out->map_va = m;
	out->map_sz = sz;
	out->va = m + (vm_offset_t)off;
	return true;
}

static void
fa_mmio_unmap(struct fa_mmio *m)
{
	if (m->map_va != 0) {
		ml_io_unmap(m->map_va, m->map_sz);
		bzero(m, sizeof(*m));
	}
}

/* ---- driver state ----------------------------------------------------------------------------------- */

static LCK_GRP_DECLARE(fa_lck_grp, "hakios-fuxi-audio");
static LCK_MTX_DECLARE(fa_gpr_lock, &fa_lck_grp);
static LCK_MTX_DECLARE(fa_ring_lock, &fa_lck_grp);
static LCK_MTX_DECLARE(fa_tap_lock, &fa_lck_grp);

/* System audio loopback tap (/dev/hakios-audio-tap) for ReplayKit screen recording (48 kHz stereo S16LE) */
static int16_t *fa_tap_ring = NULL;
static uint64_t fa_tap_rd = 0;
static uint64_t fa_tap_wr = 0;
static uint32_t fa_tap_open_cnt = 0;
static uint64_t fa_tap_reads = 0;
static uint64_t fa_tap_frames_out = 0;
static bool fa_tap_dev_registered = false;

static void
fa_tap_push_raw(const int16_t *frames, uint32_t count)
{
	if (count == 0u || __atomic_load_n(&fa_tap_open_cnt, __ATOMIC_ACQUIRE) == 0u) {
		return;
	}
	lck_mtx_lock(&fa_tap_lock);
	if (fa_tap_ring != NULL && fa_tap_open_cnt > 0u) {
		uint32_t take = count;
		if (take > FA_TAP_FRAMES) {
			frames += (take - FA_TAP_FRAMES) * FA_CHANNELS;
			take = FA_TAP_FRAMES;
		}
		uint64_t used = fa_tap_wr - fa_tap_rd;
		if (used + take > FA_TAP_FRAMES) {
			fa_tap_rd = fa_tap_wr + take - FA_TAP_FRAMES;
		}
		uint32_t at = (uint32_t)(fa_tap_wr & FA_TAP_MASK);
		uint32_t head = (FA_TAP_FRAMES - at < take) ? (FA_TAP_FRAMES - at) : take;
		memcpy(&fa_tap_ring[at * FA_CHANNELS], frames, head * FA_CHANNELS * sizeof(int16_t));
		if (head < take) {
			memcpy(fa_tap_ring, &frames[head * FA_CHANNELS], (take - head) * FA_CHANNELS * sizeof(int16_t));
		}
		fa_tap_wr += take;
	}
	lck_mtx_unlock(&fa_tap_lock);
}

static int
fa_tap_dev_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&fa_tap_lock);
	if (fa_tap_open_cnt == 0u) {
		fa_tap_rd = fa_tap_wr;
	}
	__atomic_add_fetch(&fa_tap_open_cnt, 1u, __ATOMIC_RELEASE);
	lck_mtx_unlock(&fa_tap_lock);
	return 0;
}

static int
fa_tap_dev_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&fa_tap_lock);
	if (fa_tap_open_cnt > 0u) {
		__atomic_sub_fetch(&fa_tap_open_cnt, 1u, __ATOMIC_RELEASE);
	}
	lck_mtx_unlock(&fa_tap_lock);
	return 0;
}

static int
fa_tap_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	const uint32_t frame_bytes = FA_CHANNELS * sizeof(int16_t);
	int16_t tmp[256u * FA_CHANNELS]; /* 1024 B stack-safe chunk */
	user_ssize_t resid = uio_resid(uio);

	if (resid < (user_ssize_t)frame_bytes) {
		return 0;
	}
	uint32_t remain = (uint32_t)(resid / (user_ssize_t)frame_bytes);
	if (remain > 960u) {
		remain = 960u;
	}

	while (remain > 0u) {
		uint32_t chunk = (remain > 256u) ? 256u : remain;
		uint32_t got = 0u;

		lck_mtx_lock(&fa_tap_lock);
		if (fa_tap_ring != NULL) {
			uint64_t avail = fa_tap_wr - fa_tap_rd;
			/* Keep latency fresh if consumer lagged > 250 ms */
			if (avail > 12000u) {
				fa_tap_rd = fa_tap_wr - 4800u;
				avail = 4800u;
			}
			got = (avail < chunk) ? (uint32_t)avail : chunk;
			if (got > 0u) {
				uint32_t at = (uint32_t)(fa_tap_rd & FA_TAP_MASK);
				uint32_t head = (FA_TAP_FRAMES - at < got) ? (FA_TAP_FRAMES - at) : got;
				memcpy(tmp, &fa_tap_ring[at * FA_CHANNELS], head * frame_bytes);
				if (head < got) {
					memcpy(&tmp[head * FA_CHANNELS], fa_tap_ring, (got - head) * frame_bytes);
				}
				fa_tap_rd += got;
				fa_tap_reads++;
				fa_tap_frames_out += got;
			}
		}
		lck_mtx_unlock(&fa_tap_lock);

		if (got == 0u) {
			break;
		}
		int err = uiomove((caddr_t)tmp, (int)(got * frame_bytes), uio);
		if (err != 0) {
			return err;
		}
		remain -= got;
		if (got < chunk) {
			break;
		}
	}
	return 0;
}

static const struct cdevsw fa_tap_cdevsw = {
	.d_open = fa_tap_dev_open, .d_close = fa_tap_dev_close,
	.d_read = fa_tap_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
fa_tap_register_dev(void)
{
	if (fa_tap_dev_registered) {
		return;
	}
	int major = cdevsw_add(-1, &fa_tap_cdevsw);
	if (major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-audio-tap") != NULL) {
		fa_tap_dev_registered = true;
		printf("fuxi-audio: /dev/hakios-audio-tap ready (48 kHz stereo S16LE loopback for screen recording)\n");
	} else {
		printf("fuxi-audio: failed to register /dev/hakios-audio-tap\n");
	}
}

struct fa_amp {
	const char *name;
	uint8_t addr;
	uint8_t slot;
	bool present;
	bool powered;
	uint32_t devid;
	uint32_t revid;
	uint32_t otpid;
};

struct fa_gpr_msg {
	uint32_t length;
	uint8_t data[FA_GPR_MSG_MAX];
};

static struct {
	uint32_t mode;
	uint32_t atten_db;
	volatile bool wanted;
	volatile bool running_thread;
	volatile bool hw_ready;
	volatile bool stream_active;
	volatile bool graphs_open;

	/* MMIO windows kept mapped while active (all 16 KiB page-aligned) */
	struct fa_mmio smmu;
	/* r894 K33B-Audio-SMMU-Symmetry: saved SMR/S2CR for owned (!reuse) slots */
	uint32_t smmu_slot[3];
	uint32_t smmu_saved_smr[3];
	uint32_t smmu_saved_s2cr[3];
	uint32_t smmu_armed_mask;
	uint32_t smmu_bank;
	bool smmu_restore_enabled;
	struct fa_mmio se;
	struct fa_mmio i2c_sda;
	struct fa_mmio i2c_scl;
	struct fa_mmio rst_top;
	struct fa_mmio rst_bot;

	/* Low-4G DMA buffer */
	uint64_t dma_pa;
	uint64_t dsp_addr;
	vm_offset_t dma_map_va;
	vm_size_t dma_map_sz;
	uint8_t *dma_va;
	uint32_t mem_handle;

	/* Dual CS35L41 amplifiers */
	struct fa_amp amps[2];
	uint32_t i2c_failures;
	uint32_t i2c_khz;
	bool use_bitbang;
	bool quiet_probe;
	uint32_t vol_generation;
	uint32_t vol_below_eighths;
	bool vol_muted;

	/* GPR answer ring */
	struct fa_gpr_msg gpr_ring[FA_GPR_RING_SIZE];
	uint32_t gpr_head;
	uint32_t gpr_count;
	uint32_t gpr_token;
	uint32_t gpr_answers;
	uint32_t last_status;

	/* Playback stream & /dev/hakios-audio ring */
	int16_t *pcm_ring;
	struct fa_pacing_state pacing;
	uint64_t sink_writes;
	uint64_t sink_frames;
	uint64_t sink_dropped;
	uint32_t in_flight;
	uint64_t periods_sent;
	uint64_t periods_done;
	uint64_t run_first;
	bool amp_status_logged;
	/* r791 Audio X-Ray telemetry: ADSP WRITE_DONE inter-arrival histogram & min active in_flight */
	uint64_t wd_last_ms;
	uint32_t wd_hist[5];         /* <8 / 8..12 / 12..16 / 16..25 / >25 ms */
	uint32_t min_inflight_active;
	uint64_t xray_last_log_ms;
} fa = {
	.amps = {
		{ .name = "Top/L", .addr = 0x42, .slot = 0 },
		{ .name = "Bot/R", .addr = 0x40, .slot = 1 },
	},
};

/* ---- 1. apps_smmu pass-through (0x1001, 0x1081, 0x1061) --------------------------------------------- */

static unsigned
smmu_bits(unsigned code)
{
	switch (code) {
	case 0: return 32;
	case 1: return 36;
	case 2: return 40;
	case 3: return 42;
	case 4: return 44;
	case 5: return 48;
	default: return 0;
	}
}

static bool
fa_setup_smmu(void)
{
	static const uint16_t streams[3] = { 0x1001, 0x1081, 0x1061 };
	uint32_t idr0, idr1, idr2, groups, banks, pages, bank;
	uint32_t ok_mask = 0;

	uint32_t smmu_restore_arg = 1u;
	(void)PE_parse_boot_argn("fuxi_audio_smmu_restore", &smmu_restore_arg, sizeof(smmu_restore_arg));
	fa.smmu_restore_enabled = (smmu_restore_arg != 0u);
	__atomic_store_n(&fa.smmu_armed_mask, 0u, __ATOMIC_RELEASE);
	for (unsigned i = 0; i < 3u; i++) {
		fa.smmu_slot[i] = 0xffffffffu;
		fa.smmu_saved_smr[i] = 0u;
		fa.smmu_saved_s2cr[i] = 0u;
	}
	if (!fa_mmio_map(FUXI_SMMU_BASE, FUXI_SMMU_SIZE, &fa.smmu)) {
		printf("fuxi-audio: failed to map apps_smmu\n");
		return false;
	}
	vm_offset_t smmu_va = fa.smmu.va;
	idr0 = mmio_rd(smmu_va, 0x20);
	idr1 = mmio_rd(smmu_va, 0x24);
	idr2 = mmio_rd(smmu_va, 0x28);
	groups = idr0 & 255u;
	banks = idr1 & 255u;
	pages = 1u << (((idr1 >> 28) & 7u) + 1u);

	if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || (idr1 >> 31) ||
	    groups == 0 || banks < 2 || banks > 128 || pages > 128 ||
	    (pages + banks) * 4096u > FUXI_SMMU_SIZE) {
		printf("fuxi-audio: unsupported apps_smmu geometry IDR0=%#x IDR1=%#x IDR2=%#x\n", idr0, idr1, idr2);
		return false;
	}
	for (unsigned shift = 0; shift <= 8; shift += 4) {
		unsigned bits = smmu_bits((idr2 >> shift) & 15u);
		if (bits == 0 || fa.dma_pa >= (1ULL << bits) || FA_DMA_BYTES > (1ULL << bits) - fa.dma_pa) {
			printf("fuxi-audio: DMA pa %#llx exceeds SMMU width (%u bits)\n", fa.dma_pa, bits);
			return false;
		}
	}
	if (groups > 128) {
		groups = 128;
	}
	bank = banks - 1u;
	uint32_t cb_off = (pages + bank) * 4096u;
	uint32_t cbar_off = 0x1000u + 4u * bank;
	uint32_t cba2r_off = 0x1800u + 4u * bank;

	for (unsigned s = 0; s < 3; s++) {
		uint16_t sid = streams[s];
		uint32_t slot = 0xffffffffu;
		bool reuse = false, conflict = false;
		uint32_t matches = 0, sharing = 0;

		for (uint32_t i = 0; i < groups; i++) {
			uint32_t smr = mmio_rd(smmu_va, 0x800u + 4u * i);
			if (!(smr & 0x80000000u)) {
				if (slot == 0xffffffffu) {
					slot = i;
				}
				continue;
			}
			uint32_t s2cr = mmio_rd(smmu_va, 0xc00u + 4u * i);
			uint32_t mask = (smr >> 16) & 0x7fffu;
			bool our_bank = (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 255u) == bank);

			if (((smr ^ sid) & 0xffffu & ~mask) == 0) {
				if (++matches > 1 || mask != 0 || !our_bank) {
					conflict = true;
					break;
				}
				reuse = true;
				slot = i;
			} else if (our_bank) {
				sharing++;
			}
		}
		if (conflict || slot == 0xffffffffu) {
			printf("fuxi-audio: SMMU stream %#x skipped (%s)\n", sid, conflict ? "conflict" : "no slot");
			continue;
		}
		uint32_t sctlr = mmio_rd(smmu_va, cb_off);
		uint32_t cbar = mmio_rd(smmu_va, cbar_off);
		uint32_t cba2r = mmio_rd(smmu_va, cba2r_off);
		bool bank_ready = (sctlr == 0 && cbar == 0x10000u && cba2r == 1u);

		if ((sctlr & 1u) || ((sharing || reuse) && !bank_ready)) {
			printf("fuxi-audio: SMMU bypass bank %u busy (sctlr=%#x cbar=%#x cba2r=%#x)\n",
			    bank, sctlr, cbar, cba2r);
			return false;
		}
		if (!bank_ready) {
			mmio_wr(smmu_va, cb_off, 0u);
			mmio_wr(smmu_va, cba2r_off, 1u);
			mmio_wr(smmu_va, cbar_off, 0x10000u);
		}
		if (mmio_rd(smmu_va, cb_off) != 0u || mmio_rd(smmu_va, cba2r_off) != 1u ||
		    mmio_rd(smmu_va, cbar_off) != 0x10000u) {
			printf("fuxi-audio: SMMU bypass bank %u readback mismatch\n", bank);
			return false;
		}
		uint32_t orig_smr = 0u, orig_s2cr = 0u;
		if (!reuse) {
			orig_smr = mmio_rd(smmu_va, 0x800u + 4u * slot);
			orig_s2cr = mmio_rd(smmu_va, 0xc00u + 4u * slot);
			/* S2CR TYPE=TRANSLATE to bypass bank BEFORE SMR valid bit */
			mmio_wr(smmu_va, 0xc00u + 4u * slot, bank);
			if (mmio_rd(smmu_va, 0xc00u + 4u * slot) != bank) {
				mmio_wr(smmu_va, 0xc00u + 4u * slot, orig_s2cr);
				printf("fuxi-audio: SMMU S2CR[%u] readback mismatch for %#x\n", slot, sid);
				continue;
			}
			mmio_wr(smmu_va, 0x800u + 4u * slot, 0x80000000u | sid);
		}
		if (mmio_rd(smmu_va, 0x800u + 4u * slot) == (0x80000000u | sid) &&
		    mmio_rd(smmu_va, 0xc00u + 4u * slot) == bank) {
			ok_mask |= (1u << s);
			if (!reuse) {
				fa.smmu_slot[s] = slot;
				fa.smmu_saved_smr[s] = orig_smr;
				fa.smmu_saved_s2cr[s] = orig_s2cr;
				fa.smmu_bank = bank;
				__atomic_fetch_or(&fa.smmu_armed_mask, (1u << s), __ATOMIC_RELEASE);
			}
		} else if (!reuse) {
			/* Roll back partial write if SMR readback failed */
			mmio_wr(smmu_va, 0x800u + 4u * slot, orig_smr);
			mmio_wr(smmu_va, 0xc00u + 4u * slot, orig_s2cr);
		}
	}
	printf("fuxi-audio: apps_smmu bypass bank=%u streams_ok=%#x (k33_armed=%#x restore=%u)\n",
	    bank, ok_mask, __atomic_load_n(&fa.smmu_armed_mask, __ATOMIC_ACQUIRE),
	    fa.smmu_restore_enabled ? 1u : 0u);
	return (ok_mask & 1u) != 0;
}

/*
 * r894 K33B: Lock-free, idempotent APPS_SMMU SMR/S2CR teardown.
 * Clears SMR valid bit BEFORE restoring S2CR in reverse slot order so UEFI
 * UsbSmmuRoute.c sees bank 69 cleanly unreferenced. Safe in both normal
 * fa_thread exit (before fa_mmio_unmap) and single-core IRQ-off quiesce.
 */
static uint32_t
fa_teardown_smmu(bool is_quiesce)
{
	uint32_t mask = __atomic_exchange_n(&fa.smmu_armed_mask, 0u, __ATOMIC_ACQ_REL);
	vm_offset_t smmu_va = fa.smmu.va;
	uint32_t restored = 0u;

	if (mask == 0u || !fa.smmu_restore_enabled || smmu_va == 0) {
		return 0u;
	}
	for (int s = 2; s >= 0; s--) {
		if ((mask & (1u << s)) == 0u) {
			continue;
		}
		uint32_t slot = fa.smmu_slot[s];
		if (slot >= 128u) {
			continue;
		}
		/* Disable stream match FIRST, then restore original S2CR */
		mmio_wr(smmu_va, 0x800u + 4u * slot, fa.smmu_saved_smr[s]);
		mmio_wr(smmu_va, 0xc00u + 4u * slot, fa.smmu_saved_s2cr[s]);
		if (mmio_rd(smmu_va, 0x800u + 4u * slot) == fa.smmu_saved_smr[s] &&
		    mmio_rd(smmu_va, 0xc00u + 4u * slot) == fa.smmu_saved_s2cr[s]) {
			restored++;
		}
	}
	if (!is_quiesce) {
		printf("fuxi-audio: r894 K33B apps_smmu restored %u slots (mask=%#x, bank=%u released)\n",
		    restored, mask, fa.smmu_bank);
	}
	return restored;
}

/* ---- 2. Low-4G DMA buffer --------------------------------------------------------------------------- */

static bool
fa_setup_buffer(void)
{
	uint64_t low_pa = 0;

	if (!PE_parse_boot_argn("fuxi_low_pa", &low_pa, sizeof(low_pa)) || low_pa == 0) {
		printf("fuxi-audio: missing fuxi_low_pa boot-arg\n");
		return false;
	}
	fa.dma_pa = low_pa + FA_DMA_OFFSET;
	if ((fa.dma_pa & 4095ULL) != 0 || fa.dma_pa + FA_DMA_BYTES > 0x100000000ULL) {
		printf("fuxi-audio: invalid low-4G DMA range pa=%#llx\n", fa.dma_pa);
		return false;
	}
	uint64_t base = fa.dma_pa & ~(uint64_t)PAGE_MASK;
	uint64_t off = fa.dma_pa - base;
	vm_size_t map_sz = (vm_size_t)((off + FA_DMA_BYTES + PAGE_MASK) & ~(uint64_t)PAGE_MASK);

	fa.dma_map_va = ml_io_map_unmappable((vm_offset_t)base, map_sz, VM_WIMG_WCOMB);
	if (fa.dma_map_va == 0) {
		printf("fuxi-audio: failed to map low-4G DMA buffer at %#llx\n", fa.dma_pa);
		return false;
	}
	fa.dma_map_sz = map_sz;
	fa.dma_va = (uint8_t *)(fa.dma_map_va + off);
	fa.dsp_addr = fa.dma_pa | (1ULL << 32);
	bzero(fa.dma_va, FA_DMA_BYTES);
	dcache_clean(fa.dma_va, FA_DMA_BYTES);
	printf("fuxi-audio: low-4G DMA buffer pa=%#llx dsp_addr=%#llx size=%u\n",
	    fa.dma_pa, fa.dsp_addr, FA_DMA_BYTES);
	return true;
}

/* ---- 3. TLMM pins, GCC QUP2 clocks & GENI I2C engine ------------------------------------------------ */

static inline uint32_t
fa_tlmm_cfg(uint32_t cur, uint32_t ctl_val)
{
	/* SM8550 island-capable GPIOs (egpio_present bit 11) require egpio_enable bit 12 set for APPS TLMM */
	if (cur & (1u << 11)) {
		ctl_val |= (1u << 12);
	}
	return ctl_val;
}

static bool
fa_set_pin(unsigned gpio, uint32_t ctl_val)
{
	struct fa_mmio m;

	if (!fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)gpio * 0x1000ULL, 0x1000, &m)) {
		return false;
	}
	mmio_wr(m.va, 0, fa_tlmm_cfg(mmio_rd(m.va, 0), ctl_val));
	fa_mmio_unmap(&m);
	return true;
}

static void
fa_read_pin(unsigned gpio, uint32_t *cfg, uint32_t *io)
{
	struct fa_mmio m;

	if (!fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)gpio * 0x1000ULL, 0x1000, &m)) {
		*cfg = 0xdeadbeefu;
		*io = 0xdeadbeefu;
		return;
	}
	*cfg = mmio_rd(m.va, 0);
	*io = mmio_rd(m.va, 4);
	fa_mmio_unmap(&m);
}

static void
fa_log_pin_state(const char *tag)
{
	uint32_t c0 = 0, i0 = 0, c1 = 0, i1 = 0, c68 = 0, i68 = 0;
	uint32_t c98 = 0, i98 = 0, c99 = 0, i99 = 0, c121 = 0, i121 = 0;
	uint32_t c182 = 0, i182 = 0, c183 = 0, i183 = 0, c184 = 0, i184 = 0;

	fa_read_pin(GPIO_I2C_SDA, &c0, &i0);
	fa_read_pin(GPIO_I2C_SCL, &c1, &i1);
	fa_read_pin(GPIO_RCV_SWITCH, &c68, &i68);
	fa_read_pin(GPIO_AMP_TOP_IRQ, &c98, &i98);
	fa_read_pin(GPIO_AMP_BOT_IRQ, &c99, &i99);
	fa_read_pin(121u, &c121, &i121);
	fa_read_pin(GPIO_AMP_TOP_RST, &c182, &i182);
	fa_read_pin(GPIO_AMP_BOT_RST, &c183, &i183);
	fa_read_pin(184u, &c184, &i184);
	printf("fuxi-audio: pins %s sda(%#x/%#x) scl(%#x/%#x) rcv(%#x/%#x) irq(%#x/%#x,%#x/%#x) i2s(%#x/%#x) rst(%#x/%#x,%#x/%#x) p184(%#x/%#x)\n",
	    tag, c0, i0, c1, i1, c68, i68, c98, i98, c99, i99, c121, i121, c182, i182, c183, i183, c184, i184);
}

static void
fa_pulse_resets(uint32_t low_ms, uint32_t settle_ms)
{
	uint32_t tcfg, bcfg;

	if (fa.rst_top.va == 0 || fa.rst_bot.va == 0) {
		return;
	}
	tcfg = fa_tlmm_cfg(mmio_rd(fa.rst_top.va, 0), (7u << 6) | (1u << 9));
	bcfg = fa_tlmm_cfg(mmio_rd(fa.rst_bot.va, 0), (7u << 6) | (1u << 9));
	mmio_wr(fa.rst_top.va, 4, 0u);
	mmio_wr(fa.rst_bot.va, 4, 0u);
	mmio_wr(fa.rst_top.va, 0, tcfg);
	mmio_wr(fa.rst_bot.va, 0, bcfg);
	sleep_ms(low_ms);
	mmio_wr(fa.rst_top.va, 4, 1u << 1);
	mmio_wr(fa.rst_bot.va, 4, 1u << 1);
	sleep_ms(settle_ms);
}

static bool
fa_setup_pins(void)
{
	static const unsigned i2s_pins[4] = { 121, 122, 123, 124 };

	fa_log_pin_state("pre");
	for (unsigned i = 0; i < 4; i++) {
		/* Secondary MI2S: function 1, 8 mA, no pull */
		if (!fa_set_pin(i2s_pins[i], (1u << 2) | (3u << 6))) {
			return false;
		}
	}
	if (!fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)GPIO_I2C_SDA * 0x1000ULL, 0x1000, &fa.i2c_sda) ||
	    !fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)GPIO_I2C_SCL * 0x1000ULL, 0x1000, &fa.i2c_scl)) {
		return false;
	}
	/* QUP2 SE0 I2C: function 2 (mirb), 2 mA, pull-up */
	mmio_wr(fa.i2c_sda.va, 0, (2u << 2) | (0u << 6) | 3u);
	mmio_wr(fa.i2c_scl.va, 0, (2u << 2) | (0u << 6) | 3u);
	fa.use_bitbang = false;

	/* CS35L41 active-low INT inputs: function 0, 2 mA, pull-up */
	if (!fa_set_pin(GPIO_AMP_TOP_IRQ, 3u) || !fa_set_pin(GPIO_AMP_BOT_IRQ, 3u)) {
		return false;
	}
	/* Top speaker / earpiece switch GPIO68 -> output low (speaker mode) */
	{
		struct fa_mmio rcv;
		if (!fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)GPIO_RCV_SWITCH * 0x1000ULL, 0x1000, &rcv)) {
			return false;
		}
		mmio_wr(rcv.va, 4, 0u);
		mmio_wr(rcv.va, 0, 1u << 9);
		fa_mmio_unmap(&rcv);
	}
	/* CS35L41 reset pins: GPIO182 (Top @0x42) and GPIO183 (Bot @0x40), 16 mA output, low 3 ms then high 15 ms */
	if (!fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)GPIO_AMP_TOP_RST * 0x1000ULL, 0x1000, &fa.rst_top) ||
	    !fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)GPIO_AMP_BOT_RST * 0x1000ULL, 0x1000, &fa.rst_bot)) {
		return false;
	}
	fa_pulse_resets(3u, 15u);
	fa_log_pin_state("post");
	return true;
}

static uint64_t
dfs_level_hz(uint32_t cfg, uint32_t mreg, uint32_t nreg)
{
	unsigned src = (cfg >> 8) & 7u;
	unsigned mode = (cfg >> 12) & 3u;
	unsigned hid = cfg & 0x1fu;
	uint64_t prate = (src == 0) ? 19200000ULL : (src == 1) ? 600000000ULL : (src == 6) ? 300000000ULL : 0ULL;

	if (prate == 0) {
		return 0;
	}
	if (hid != 0) {
		prate = (prate * 2ULL) / (hid + 1u);
	}
	if (mode != 0) {
		uint32_t m = mreg & 0xffffu;
		uint32_t n = ((~nreg) & 0xffffu) + m;
		if (n != 0) {
			prate = (prate * m) / n;
		}
	}
	return prate;
}

static bool
fa_set_geni_i2c_rate(unsigned khz)
{
	uint32_t clk_cfg = (khz == 100u) ? GENI_I2C_CLK_CFG_100K : GENI_I2C_CLK_CFG_400K;
	uint32_t scl = (khz == 100u) ? GENI_I2C_SCL_100K : GENI_I2C_SCL_400K;
	vm_offset_t se_va = fa.se.va;

	if (se_va == 0) {
		return false;
	}
	mmio_wr(se_va, GENI_CLK_CFG, clk_cfg);
	mmio_wr(se_va, GENI_SCL_COUNTERS, scl);
	fa.i2c_khz = (khz == 100u) ? 100u : 400u;
	return (mmio_rd(se_va, GENI_CLK_CFG) & 1u) != 0;
}

static bool
fa_setup_clocks_and_i2c(void)
{
	static const uint32_t halts[5] = { 0x233ccu, 0x233d0u, 0x233d4u, 0x23004u, 0x1e004u };
	struct fa_mmio gcc_low = {0}, gcc_1e = {0}, gcc_23 = {0}, gcc_vote = {0};
	bool ok = false;

	if (!fa_mmio_map(FUXI_GCC_BASE, 0x1000, &gcc_low) ||
	    !fa_mmio_map(FUXI_GCC_BASE + 0x1e000ULL, 0x1000, &gcc_1e) ||
	    !fa_mmio_map(FUXI_GCC_BASE + 0x23000ULL, 0x1000, &gcc_23) ||
	    !fa_mmio_map(FUXI_GCC_BASE + 0x52000ULL, 0x1000, &gcc_vote)) {
		goto out;
	}
	/* Enable GPLL0 and QUP2 SE0 branch clocks */
	mmio_wr(gcc_vote.va, GCC_GPLL0_ENABLE & 0xfffu, mmio_rd(gcc_vote.va, GCC_GPLL0_ENABLE & 0xfffu) | 1u);
	for (unsigned i = 0; i < 10000 && !(mmio_rd(gcc_low.va, GCC_GPLL0_MODE) & (1u << 31)); i++) {
		delay(10);
	}
	mmio_wr(gcc_vote.va, GCC_QUP2_VOTE_REG & 0xfffu, mmio_rd(gcc_vote.va, GCC_QUP2_VOTE_REG & 0xfffu) | GCC_QUP2_VOTE_BITS);
	for (unsigned i = 0; i < 2000 && !ok; i++) {
		ok = true;
		for (unsigned h = 0; h < 5; h++) {
			vm_offset_t pg = ((halts[h] >> 12) == 0x1e) ? gcc_1e.va : gcc_23.va;
			uint32_t v = mmio_rd(pg, halts[h] & 0xfffu);
			if ((v & GCC_CBCR_CLK_OFF) && !(v & 2u)) {
				ok = false;
			}
		}
		if (!ok) {
			delay(10);
		}
	}
	if (!ok) {
		printf("fuxi-audio: QUP2 SE0 clocks did not unhalt\n");
		goto out;
	}

	if (!fa_mmio_map(FUXI_QUP2_SE0_BASE, FUXI_QUP2_SE0_SIZE, &fa.se)) {
		ok = false;
		goto out;
	}
	vm_offset_t se_va = fa.se.va;
	uint32_t pre_fw = mmio_rd(se_va, GENI_FW_REVISION);
	uint32_t pre_hw0 = mmio_rd(se_va, GENI_HW_PARAM_0);
	uint32_t pre_if = mmio_rd(se_va, GENI_IF_DISABLE);
	uint32_t pre_sel = mmio_rd(se_va, 0x7cu);
	uint32_t pre_cfg = mmio_rd(se_va, GENI_CLK_CFG);
	uint32_t pre_scl = mmio_rd(se_va, GENI_SCL_COUNTERS);
	uint32_t pre_ios = mmio_rd(se_va, 0x908u);
	uint32_t pre_dma = mmio_rd(se_va, GENI_DMA_MODE);
	uint32_t proto = (pre_fw >> 8) & 0xffu;
	uint32_t fifo_depth = (pre_hw0 >> 16) & 0x3fu;
	if (fifo_depth < 4u) {
		fifo_depth = 16u;
	}
	printf("fuxi-audio: QUP2 SE0 pre fw=%#x hw0=%#x(fifo=%u) if=%#x sel=%#x cfg=%#x scl=%#x dma=%#x ios=%#x\n",
	    pre_fw, pre_hw0, fifo_depth, pre_if, pre_sel, pre_cfg, pre_scl, pre_dma, pre_ios);
	if (proto != GENI_PROTO_I2C) {
		printf("fuxi-audio: QUP2 SE0 proto=%u (expected I2C=3)\n", proto);
		ok = false;
		goto out;
	}
	/* Unconditionally reset SE to CPU FIFO mode (ABL/TZ may leave GSI/DMA or pre-set clk_cfg) */
	if (mmio_rd(se_va, 0x40u) & 1u) {
		mmio_wr(se_va, GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
		for (unsigned i = 0; i < 500; i++) {
			uint32_t st = mmio_rd(se_va, GENI_M_IRQ_STATUS);
			if (st) {
				mmio_wr(se_va, GENI_M_IRQ_CLEAR, st);
			}
			if ((st & GENI_M_CMD_ABORT) || !(mmio_rd(se_va, 0x40u) & 1u)) {
				break;
			}
			delay(20);
		}
	}
	mmio_wr(se_va, GENI_M_IRQ_CLEAR, 0xffffffffu);
	mmio_wr(se_va, 0x648u, 0xffffffffu); /* SE_GENI_S_IRQ_CLEAR */
	mmio_wr(se_va, 0xc44u, 0xffffffffu); /* SE_DMA_TX_IRQ_CLR */
	mmio_wr(se_va, 0xd44u, 0xffffffffu); /* SE_DMA_RX_IRQ_CLR */
	{
		unsigned level = 0xff;
		vm_offset_t rcg = gcc_1e.va + (GCC_QUP2_S0_RCG & 0xfffu);

		for (unsigned l = 0; l < 8 && level == 0xff; l++) {
			uint64_t hz = dfs_level_hz(mmio_rd(rcg, 0x1cu + 4u * l),
			    mmio_rd(rcg, 0x5cu + 4u * l), mmio_rd(rcg, 0x9cu + 4u * l));
			if (hz == 19200000ULL) {
				level = l;
			}
		}
		if (level == 0xff) {
			printf("fuxi-audio: no 19.2 MHz DFS level on QUP2 SE0 RCG\n");
			ok = false;
			goto out;
		}
		mmio_wr(se_va, 0x28u, mmio_rd(se_va, 0x28u) | 0x7fu);  /* SE_GENI_CGC_CTRL */
		mmio_wr(se_va, 0xe30u, mmio_rd(se_va, 0xe30u) | 0xfu); /* SE_DMA_GENERAL_CFG */
		mmio_wr(se_va, 0x24u, 0x7fu);                          /* GENI_OUTPUT_CTRL */
		mmio_wr(se_va, 0x20u, 1u);                             /* GENI_FORCE_DEFAULT */
		mmio_wr(se_va, 0xe18u, 0u);                            /* SE_GSI_EVENT_EN = 0 */
		mmio_wr(se_va, 0x7cu, level);                          /* SE_GENI_CLK_SEL */
		(void)fa_set_geni_i2c_rate(400u);
	}
	if ((mmio_rd(se_va, GENI_IF_DISABLE) & 1u) || !(mmio_rd(se_va, GENI_CLK_CFG) & 1u)) {
		printf("fuxi-audio: QUP2 SE0 disabled or unclocked\n");
		ok = false;
		goto out;
	}
	/* FIFO mode, 8-bit words, 4 per FIFO word */
	mmio_wr(se_va, GENI_DMA_MODE, 0u);
	mmio_wr(se_va, 0x644u, 0u);          /* SE_GENI_S_IRQ_EN */
	mmio_wr(se_va, GENI_SE_IRQ_EN, 0u);  /* poll mode: keep SE GIC IRQ masked */
	mmio_wr(se_va, GENI_TX_PACK0, 0x7f8feu);
	mmio_wr(se_va, GENI_TX_PACK1, 0xffefeu);
	mmio_wr(se_va, GENI_RX_PACK0, 0x7f8feu);
	mmio_wr(se_va, GENI_RX_PACK1, 0xffefeu);
	mmio_wr(se_va, GENI_BYTE_GRAN, 0u);
	mmio_wr(se_va, GENI_RX_WATERMARK, fifo_depth - 3u);
	mmio_wr(se_va, GENI_RX_RFR_WATERMARK, fifo_depth - 2u);
	mmio_wr(se_va, GENI_TX_WATERMARK, 0u);
	mmio_wr(se_va, GENI_M_IRQ_CLEAR, 0xffffffffu);
	mmio_wr(se_va, GENI_M_IRQ_EN, GENI_M_IRQ_WANTED);
	printf("fuxi-audio: QUP2 SE0 I2C ready (%u kHz clk_cfg=%#x scl=%#x status=%#x gsi=%#x ios=%#x out=%#x)\n",
	    fa.i2c_khz, mmio_rd(se_va, GENI_CLK_CFG), mmio_rd(se_va, GENI_SCL_COUNTERS),
	    mmio_rd(se_va, 0x40u), mmio_rd(se_va, 0xe18u), mmio_rd(se_va, 0x908u), mmio_rd(se_va, 0x24u));
	ok = true;

out:
	fa_mmio_unmap(&gcc_low);
	fa_mmio_unmap(&gcc_1e);
	fa_mmio_unmap(&gcc_23);
	fa_mmio_unmap(&gcc_vote);
	return ok;
}

static void
geni_recover(void)
{
	bool idle = false;

	mmio_wr(fa.se.va, GENI_TX_WATERMARK, 0u);
	if (mmio_rd(fa.se.va, 0x40u) & 1u) {
		mmio_wr(fa.se.va, GENI_M_CMD_CTRL, GENI_CMD_CTRL_CANCEL);
		for (unsigned i = 0; i < 1000; i++) {
			uint32_t st = mmio_rd(fa.se.va, GENI_M_IRQ_STATUS);
			if (st) {
				mmio_wr(fa.se.va, GENI_M_IRQ_CLEAR, st);
			}
			if ((st & GENI_M_CMD_CANCEL) && !(mmio_rd(fa.se.va, 0x40u) & 1u)) {
				idle = true;
				break;
			}
			delay(20);
		}
		if (!idle && (mmio_rd(fa.se.va, 0x40u) & 1u)) {
			mmio_wr(fa.se.va, GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
			for (unsigned i = 0; i < 1000; i++) {
				uint32_t st = mmio_rd(fa.se.va, GENI_M_IRQ_STATUS);
				if (st) {
					mmio_wr(fa.se.va, GENI_M_IRQ_CLEAR, st);
				}
				if ((st & GENI_M_CMD_ABORT) && !(mmio_rd(fa.se.va, 0x40u) & 1u)) {
					break;
				}
				delay(20);
			}
		}
	}
	for (unsigned i = 0; i < 64u && (mmio_rd(fa.se.va, GENI_RX_FIFO_STATUS) & 0x1ffffffu); i++) {
		(void)mmio_rd(fa.se.va, GENI_RX_FIFO);
	}
	mmio_wr(fa.se.va, GENI_M_IRQ_CLEAR, 0xffffffffu);
	mmio_wr(fa.se.va, 0x648u, 0xffffffffu);
}

/* Open-drain bit-bang I2C fallback on GPIO 0 (SDA) / GPIO 1 (SCL) */
static inline void bb_delay(void) { delay(5); }

static inline void
bb_sda_rel(void)
{
	mmio_wr(fa.i2c_sda.va, 0, 3u);
}

static inline void
bb_sda_low(void)
{
	mmio_wr(fa.i2c_sda.va, 4, 0u);
	mmio_wr(fa.i2c_sda.va, 0, (1u << 9) | 3u);
}

static inline uint32_t
bb_sda_in(void)
{
	return mmio_rd(fa.i2c_sda.va, 4) & 1u;
}

static inline void
bb_scl_rel(void)
{
	mmio_wr(fa.i2c_scl.va, 0, 3u);
	for (unsigned i = 0; i < 200u; i++) {
		if (mmio_rd(fa.i2c_scl.va, 4) & 1u) {
			break;
		}
		delay(2);
	}
}

static inline void
bb_scl_low(void)
{
	mmio_wr(fa.i2c_scl.va, 4, 0u);
	mmio_wr(fa.i2c_scl.va, 0, (1u << 9) | 3u);
}

static inline uint32_t
bb_scl_in(void)
{
	return mmio_rd(fa.i2c_scl.va, 4) & 1u;
}

static void
bb_start(void)
{
	bb_sda_rel();
	bb_scl_rel();
	bb_delay();
	bb_sda_low();
	bb_delay();
	bb_scl_low();
	bb_delay();
}

static void
bb_stop(void)
{
	bb_sda_low();
	bb_delay();
	bb_scl_rel();
	bb_delay();
	bb_sda_rel();
	bb_delay();
}

static bool
bb_write_byte(uint8_t byte)
{
	for (int b = 7; b >= 0; b--) {
		if ((byte >> b) & 1u) {
			bb_sda_rel();
		} else {
			bb_sda_low();
		}
		bb_delay();
		bb_scl_rel();
		bb_delay();
		bb_scl_low();
	}
	bb_sda_rel();
	bb_delay();
	bb_scl_rel();
	bb_delay();
	uint32_t nack = bb_sda_in();
	bb_scl_low();
	bb_delay();
	return nack == 0;
}

static uint8_t
bb_read_byte(bool ack)
{
	uint8_t val = 0;

	bb_sda_rel();
	for (int b = 7; b >= 0; b--) {
		bb_delay();
		bb_scl_rel();
		bb_delay();
		if (bb_sda_in()) {
			val |= (uint8_t)(1u << b);
		}
		bb_scl_low();
	}
	if (ack) {
		bb_sda_low();
	} else {
		bb_sda_rel();
	}
	bb_delay();
	bb_scl_rel();
	bb_delay();
	bb_scl_low();
	bb_sda_rel();
	return val;
}

static bool
bb_i2c_xfer(uint8_t addr, const uint8_t *tx, uint32_t tx_len, uint32_t *rx_word, uint32_t rx_len)
{
	if (fa.i2c_sda.va == 0 || fa.i2c_scl.va == 0 || rx_len > 4u) {
		return false;
	}
	bb_start();
	if (!bb_write_byte((uint8_t)(addr << 1))) {
		bb_stop();
		fa.i2c_failures++;
		return false;
	}
	for (uint32_t i = 0; i < tx_len; i++) {
		if (!bb_write_byte(tx[i])) {
			bb_stop();
			fa.i2c_failures++;
			return false;
		}
	}
	if (rx_len > 0) {
		uint32_t raw = 0;
		bb_start();
		if (!bb_write_byte((uint8_t)((addr << 1) | 1u))) {
			bb_stop();
			fa.i2c_failures++;
			return false;
		}
		for (uint32_t i = 0; i < rx_len; i++) {
			uint8_t b = bb_read_byte(i + 1u < rx_len);
			raw |= (uint32_t)b << (8u * i);
		}
		if (rx_word != NULL) {
			*rx_word = raw;
		}
	}
	bb_stop();
	return true;
}

static void
bb_i2c_bus_check_and_scan(void)
{
	uint32_t sda_rel, sda_low, scl_rel, scl_low;
	uint32_t hits[16];
	unsigned n_hits = 0;

	bb_sda_rel();
	bb_scl_rel();
	bb_delay();
	sda_rel = bb_sda_in();
	scl_rel = bb_scl_in();
	bb_sda_low();
	bb_scl_low();
	bb_delay();
	sda_low = bb_sda_in();
	scl_low = bb_scl_in();
	bb_sda_rel();
	bb_scl_rel();
	bb_delay();
	/* 9 recovery clocks + STOP in case a slave held SDA low */
	for (unsigned i = 0; i < 9u; i++) {
		bb_scl_low();
		bb_delay();
		bb_scl_rel();
		bb_delay();
	}
	bb_stop();
	printf("fuxi-audio: bitbang line test sda(low=%u rel=%u) scl(low=%u rel=%u)\n",
	    sda_low, sda_rel, scl_low, scl_rel);

	for (uint8_t a = 0x08u; a <= 0x77u; a++) {
		bb_start();
		bool ack = bb_write_byte((uint8_t)(a << 1));
		bb_stop();
		if (ack && n_hits < 16u) {
			hits[n_hits++] = a;
		}
	}
	printf("fuxi-audio: bitbang scan found %u device(s)", n_hits);
	for (unsigned i = 0; i < n_hits; i++) {
		printf("%s%#x", i == 0 ? ": " : ", ", hits[i]);
	}
	printf("\n");
}

static bool
geni_i2c_xfer(uint8_t addr, const uint8_t *tx, uint32_t tx_len, uint32_t *rx_word, uint32_t rx_len)
{
	if (fa.use_bitbang) {
		return bb_i2c_xfer(addr, tx, tx_len, rx_word, rx_len);
	}
	uint32_t tx_buf[2] = { 0, 0 };
	uint32_t tx_words = (tx_len + 3u) / 4u;
	bool tx_pushed = false, write_done = false;

	if (fa.se.va == 0 || tx_len == 0 || tx_len > 8 || rx_len > 4) {
		return false;
	}
	for (uint32_t i = 0; i < tx_len; i++) {
		tx_buf[i / 4u] |= (uint32_t)tx[i] << (8u * (i % 4u));
	}
	if (mmio_rd(fa.se.va, 0x40u) & 1u) {
		geni_recover();
	}
	mmio_wr(fa.se.va, GENI_M_IRQ_CLEAR, 0xffffffffu);
	mmio_wr(fa.se.va, GENI_TX_LEN, tx_len);
	mmio_wr(fa.se.va, GENI_M_CMD0, (GENI_OP_WRITE << 27) | ((uint32_t)addr << 9) | (rx_len ? GENI_STOP_STRETCH : 0u));
	mmio_wr(fa.se.va, GENI_TX_WATERMARK, 1u);

	for (unsigned i = 0; i < 1500; i++) {
		uint32_t st = mmio_rd(fa.se.va, GENI_M_IRQ_STATUS);
		if (st != 0) {
			mmio_wr(fa.se.va, GENI_M_IRQ_CLEAR, st);
			if (st & GENI_M_ERRORS) {
				if (!fa.quiet_probe && fa.i2c_failures < 8) {
					printf("fuxi-audio: i2c wr err addr=%#x st=%#x status=%#x ios=%#x tx0=%#x\n",
					    addr, st, mmio_rd(fa.se.va, 0x40u), mmio_rd(fa.se.va, 0x908u), tx[0]);
				}
				geni_recover();
				fa.i2c_failures++;
				return false;
			}
			if (!tx_pushed && (st & GENI_M_TX_WATERMARK)) {
				for (uint32_t w = 0; w < tx_words; w++) {
					mmio_wr(fa.se.va, GENI_TX_FIFO, tx_buf[w]);
				}
				mmio_wr(fa.se.va, GENI_TX_WATERMARK, 0u);
				tx_pushed = true;
			}
			if (st & GENI_M_CMD_DONE) {
				if (!tx_pushed) {
					if (!fa.quiet_probe && fa.i2c_failures < 8) {
						printf("fuxi-audio: i2c wr done without tx addr=%#x st=%#x\n", addr, st);
					}
					geni_recover();
					fa.i2c_failures++;
					return false;
				}
				write_done = true;
				break;
			}
		}
		delay(20);
	}
	if (!write_done) {
		geni_recover();
		fa.i2c_failures++;
		return false;
	}
	if (rx_len == 0) {
		return true;
	}

	mmio_wr(fa.se.va, GENI_RX_LEN, rx_len);
	mmio_wr(fa.se.va, GENI_M_CMD0, (GENI_OP_READ << 27) | ((uint32_t)addr << 9));
	for (unsigned i = 0; i < 1500; i++) {
		uint32_t st = mmio_rd(fa.se.va, GENI_M_IRQ_STATUS);
		if (st != 0) {
			mmio_wr(fa.se.va, GENI_M_IRQ_CLEAR, st);
			if (st & GENI_M_ERRORS) {
				if (!fa.quiet_probe && fa.i2c_failures < 8) {
					printf("fuxi-audio: i2c rd err addr=%#x st=%#x status=%#x ios=%#x\n",
					    addr, st, mmio_rd(fa.se.va, 0x40u), mmio_rd(fa.se.va, 0x908u));
				}
				geni_recover();
				fa.i2c_failures++;
				return false;
			}
			if (st & GENI_M_CMD_DONE) {
				if ((mmio_rd(fa.se.va, GENI_RX_FIFO_STATUS) & 0x1ffffffu) == 0) {
					geni_recover();
					fa.i2c_failures++;
					return false;
				}
				uint32_t raw = mmio_rd(fa.se.va, GENI_RX_FIFO);
				if (rx_word != NULL) {
					*rx_word = raw;
				}
				return true;
			}
		}
		delay(20);
	}
	geni_recover();
	fa.i2c_failures++;
	return false;
}

/* ---- 4. Dual CS35L41 amplifier control -------------------------------------------------------------- */

static bool
cs35_write(uint8_t addr, uint32_t reg, uint32_t val)
{
	uint8_t buf[8] = {
		(uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg,
		(uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)val,
	};
	return geni_i2c_xfer(addr, buf, 8, NULL, 0);
}

static bool
cs35_read(uint8_t addr, uint32_t reg, uint32_t *val)
{
	uint8_t tx[4] = {
		(uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg,
	};
	uint32_t raw = 0;

	if (!geni_i2c_xfer(addr, tx, 4, &raw, 4)) {
		return false;
	}
	/* Wire bytes arrive big-endian: byte 0 in raw[7:0] is MSB of 32-bit value */
	*val = ((raw & 0x000000ffu) << 24) | ((raw & 0x0000ff00u) << 8) |
	       ((raw & 0x00ff0000u) >> 8) | ((raw & 0xff000000u) >> 24);
	return true;
}

static bool
cs35_update(uint8_t addr, uint32_t reg, uint32_t mask, uint32_t val)
{
	uint32_t cur = 0;

	if (!cs35_read(addr, reg, &cur)) {
		return false;
	}
	return cs35_write(addr, reg, (cur & ~mask) | (val & mask));
}

struct cs35_reg_val {
	uint32_t reg;
	uint32_t val;
};

static bool
cs35_write_seq(uint8_t addr, const struct cs35_reg_val *seq, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		if (!cs35_write(addr, seq[i].reg, seq[i].val)) {
			return false;
		}
	}
	return true;
}

struct cs35_otp_elem {
	uint32_t reg;
	uint8_t shift;
	uint8_t size;
};

/* Common prefix of otp_map_1 / otp_map_2 from Linux sound/soc/codecs/cs35l41-lib.c */
static const struct cs35_otp_elem cs35_otp_elems[] = {
	{ 0x00002030,  0,  4 }, { 0x00002030,  7,  1 }, { 0x0000208c, 24,  6 },
	{ 0x00002090, 14,  4 }, { 0x00002090, 10,  4 }, { 0x0000300C, 11,  4 },
	{ 0x0000394C, 23,  2 },
	{ 0x00003950,  0,  7 }, { 0x00003950,  8,  7 }, { 0x00003950, 16,  8 }, { 0x00003950, 24,  8 },
	{ 0x00003954,  0,  7 }, { 0x00003954,  8,  7 }, { 0x00003954, 16,  8 }, { 0x00003954, 24,  8 },
	{ 0x00003958,  0,  7 }, { 0x00003958,  8,  7 }, { 0x00003958, 16,  8 }, { 0x00003958, 24,  8 },
	{ 0x0000395C,  0,  7 }, { 0x0000395C,  8,  7 }, { 0x0000395C, 16,  8 }, { 0x0000395C, 24,  8 },
	{ 0x0000416C,  0,  8 }, { 0x00004160,  0,  7 }, { 0x0000416C,  8,  8 }, { 0x00004160, 16, 10 },
	{ 0x0000416C, 16, 12 }, { 0x0000416C, 28,  1 }, { 0x00004170,  0,  6 }, { 0x00004170,  6,  1 },
	{ 0x00004170,  8,  6 }, { 0x00004170, 14,  1 }, { 0x00004170, 16,  9 },
	{ 0x00004360,  0,  5 }, { 0x00004360,  6,  9 },
	{ 0x00004448,  0,  8 }, { 0x00004448,  8,  8 }, { 0x00004448, 16,  8 }, { 0x00004448, 24,  8 },
	{ 0x0000444C,  0,  3 },
	{ 0x00006E30,  0,  5 }, { 0x00006E30,  8,  5 }, { 0x00006E30, 16,  5 }, { 0x00006E30, 24,  5 },
	{ 0x00006E34,  0,  5 }, { 0x00006E34,  8,  5 }, { 0x00006E34, 16,  5 }, { 0x00006E34, 24,  5 },
	{ 0x00006E38,  0,  5 }, { 0x00006E38,  8,  5 }, { 0x00006E38, 16,  5 }, { 0x00006E38, 24,  5 },
	{ 0x00006E3C,  0,  5 }, { 0x00006E3C,  8,  5 }, { 0x00006E3C, 16,  5 }, { 0x00006E3C, 24,  5 },
	{ 0x00006E40,  0,  5 }, { 0x00006E40,  8,  5 }, { 0x00006E40, 16,  5 }, { 0x00006E40, 24,  5 },
	{ 0x00006E44,  0,  5 },
	{ 0x00006E48,  0, 10 }, { 0x00006E48, 10, 10 }, { 0x00006E48, 20, 10 },
	{ 0x00006E4C,  0, 10 }, { 0x00006E4C, 10, 10 }, { 0x00006E4C, 20, 10 },
	{ 0x00006E50,  0, 10 }, { 0x00006E50, 10, 10 }, { 0x00006E50, 20, 10 },
	{ 0x00006E54,  0, 10 }, { 0x00006E54, 10, 10 }, { 0x00006E54, 20, 10 },
	{ 0x00006E58,  0, 10 }, { 0x00006E58, 10, 10 }, { 0x00006E58, 20, 10 },
	{ 0x00006E5C,  0, 10 }, { 0x00006E5C, 10, 10 }, { 0x00006E5C, 20, 10 },
	{ 0x00006E60,  0, 10 }, { 0x00006E60, 10, 10 }, { 0x00006E60, 20, 10 },
	{ 0x00006E64,  0, 10 },
	{ 0x00007418,  7,  5 }, { 0x0000741C,  0,  5 }, { 0x0000741C, 11,  4 }, { 0x0000741C, 19,  4 },
	{ 0x00007434, 17,  1 }, { 0x00007434, 18,  7 }, { 0x00007068,  0,  9 },
	{ 0x0000410C,  7,  1 }, { 0x0000400C,  0,  7 },
	/* index 93 differs between map1 (0x00000000,0,1) and map2 (0x00004000,11,1) */
	{ 0x00004000, 11,  1 },
	{ 0x00017040,  0,  8 }, { 0x00017040,  8,  8 }, { 0x00017040, 16,  8 }, { 0x00017040, 24,  8 },
	{ 0x00017044,  0, 24 },
};

static bool
cs35_otp_unpack(struct fa_amp *amp)
{
	uint32_t otp_id = 0;
	uint32_t otp_mem[CS35L41_OTP_SIZE_WORDS];
	bool is_map2;

	if (!cs35_read(amp->addr, CS35L41_OTPID, &otp_id)) {
		return false;
	}
	amp->otpid = otp_id;
	if (otp_id == 0x01 || otp_id == 0x08) {
		is_map2 = false;
	} else if (otp_id == 0x02 || otp_id == 0x03 || otp_id == 0x06) {
		is_map2 = true;
	} else {
		printf("fuxi-audio: %s (%#x): unknown OTPID %#x (skipping unpack)\n", amp->name, amp->addr, otp_id);
		return true;
	}
	for (unsigned i = 0; i < CS35L41_OTP_SIZE_WORDS; i++) {
		if (!cs35_read(amp->addr, CS35L41_OTP_MEM0 + i * 4u, &otp_mem[i])) {
			return false;
		}
	}
	int bit_offset = 16;
	int word_offset = 2;
	unsigned count = (unsigned)(sizeof(cs35_otp_elems) / sizeof(cs35_otp_elems[0]));

	for (unsigned i = 0; i < count; i++) {
		uint32_t reg = cs35_otp_elems[i].reg;
		uint8_t shift = cs35_otp_elems[i].shift;
		uint8_t size = cs35_otp_elems[i].size;
		uint32_t val = 0;

		if (i == 93 && !is_map2) {
			reg = 0;
			shift = 0;
			size = 1;
		}
		if (word_offset >= (int)CS35L41_OTP_SIZE_WORDS) {
			break;
		}
		if (bit_offset + (int)size - 1 >= 32) {
			uint32_t hi_mask = (bit_offset == 0) ? 0xffffffffu : (0xffffffffu << bit_offset);
			uint32_t lo_bits = (uint32_t)(bit_offset + size - 32);
			uint32_t lo_mask = (lo_bits >= 32) ? 0xffffffffu : ((1u << lo_bits) - 1u);

			val = (otp_mem[word_offset] & hi_mask) >> bit_offset;
			word_offset++;
			if (word_offset >= (int)CS35L41_OTP_SIZE_WORDS) {
				break;
			}
			val |= (otp_mem[word_offset] & lo_mask) << (32 - bit_offset);
			bit_offset += (int)size - 32;
		} else {
			uint32_t mask = (size >= 32) ? 0xffffffffu : ((1u << size) - 1u);
			val = (otp_mem[word_offset] >> bit_offset) & mask;
			bit_offset += size;
		}
		if (bit_offset == 32) {
			bit_offset = 0;
			word_offset++;
		}
		if (reg != 0) {
			uint32_t fmask = ((size >= 32) ? 0xffffffffu : ((1u << size) - 1u)) << shift;
			if (!cs35_update(amp->addr, reg, fmask, val << shift)) {
				return false;
			}
		}
	}
	return true;
}

static bool
cs35_apply_errata(struct fa_amp *amp)
{
	static const struct cs35_reg_val revb_patch[] = {
		{ CS35L41_VIMON_SPKMON_RESYNC,  0x00000000u },
		{ 0x00004310u,                  0x00000000u },
		{ CS35L41_VPVBST_FS_SEL,        0x00000000u },
		{ CS35L41_BSTCVRT_DCM_CTRL,     0x00000051u },
		{ CS35L41_DSP1_YM_ACCEL_PL0_PRI, 0x00000000u },
		{ CS35L41_DSP1_XM_ACCEL_PL0_PRI, 0x00000000u },
		{ CS35L41_PWR_CTRL2,            0x00000000u },
		{ CS35L41_AMP_GAIN_CTRL,        0x00000000u },
		{ CS35L41_ASP_TX3_SRC,          0x00000000u },
		{ CS35L41_ASP_TX4_SRC,          0x00000000u },
	};
	static const struct cs35_reg_val reva0_extra[] = {
		{ 0x00003854u,                  0x05180240u },
		{ CS35L41_OTP_TRIM_30,          0x9091A1C8u },
		{ 0x00003014u,                  0x0200EE0Eu },
		{ 0x00000054u,                  0x00000004u },
		{ CS35L41_IRQ1_DB3,             0x00000000u },
		{ CS35L41_IRQ2_DB3,             0x00000000u },
	};

	if (amp->revid == CS35L41_REVID_A0) {
		if (!cs35_write_seq(amp->addr, reva0_extra, (unsigned)(sizeof(reva0_extra) / sizeof(reva0_extra[0])))) {
			return false;
		}
	}
	if (!cs35_write_seq(amp->addr, revb_patch, (unsigned)(sizeof(revb_patch) / sizeof(revb_patch[0])))) {
		return false;
	}
	return cs35_write(amp->addr, CS35L41_DSP1_CCM_CORE_CTRL, 0u);
}

/* Converts attenuation in eighths of a dB (0 = 0 dB, 96 = -12 dB) into CS35L41 AMP_DIG_VOL_CTRL value. */
static uint32_t
cs35_vol_reg(uint32_t below_eighths, bool muted)
{
	uint32_t code;

	if (muted || below_eighths >= 816u) {
		code = CS35L41_AMP_PCM_VOL_MUTE;
	} else {
		/* 11-bit signed two's complement in 0.125 dB steps: 0 = 0 dB, -k = (2048 - k) & 0x7ff */
		code = (2048u - below_eighths) & 0x7ffu;
	}
	/* bit 0..2 = PCM soft ramp (2 = 2 ms, matches Xiaomi 13 stock mixer_paths_overlay_static.xml) */
	return (code << 3) | 2u;
}

static int fa_voice_route;
static int fa_voice_audio_active;
static volatile uint64_t gFuxiAudioLastStopMs;
static int fa_voice_vol_pct = 100;   /* 通话专用音量百分比 0..100 (默认 100=0 dB，0=-48 dB 极轻防误以为断线) */
static int fa_voice_vol_dirty = 0;   /* 写入 /dev/hakios-voice-vol 或 kern.hakios.voice_vol 后置位，由 fa_thread 单线程生效 */
static int fa_voice_uplink_mute = 0; /* 通话上行麦克风硬件静音 0=正常 1=静音（由 kern.hakios.voice_uplink_mute 控制） */
static int fa_voice_uplink_mute_dirty = 0;

/* 将通话音量 0..100 平滑映射到 CS35L41 衰减 (0.125 dB/步，对数听感曲线：100=0 dB，50=-19.5 dB，6=-44 dB，0=-48 dB) */
static uint32_t
fa_voice_vol_to_eighths(int pct)
{
	if (pct >= 100) {
		return 0u;
	}
	if (pct < 0) {
		pct = 0;
	}
	uint32_t x = (uint32_t)(100 - pct);
	return (x * 240u + (x * x * 144u) / 100u) / 100u;
}

static void
fa_apply_volume(uint32_t below_eighths, bool muted)
{
	uint32_t total = below_eighths + fa.atten_db * 8u;
	uint32_t regval = cs35_vol_reg(total, muted);
	uint32_t muteval = cs35_vol_reg(0, true);

	for (unsigned i = 0; i < 2; i++) {
		if (fa.amps[i].present) {
			/* 小米 13 原厂 handset 路径：听筒模式 (fa_voice_route==1) 仅 Top/L(0x42, i==0) 出声，Bot/R(0x40, i==1) 保持数字静音 */
			uint32_t v = (fa_voice_route == 1 && i == 1) ? muteval : regval;
			(void)cs35_write(fa.amps[i].addr, CS35L41_AMP_DIG_VOL_CTRL, v);
		}
	}
}

/* 严格隔离通话音量与媒体音量：通话期走 fa_voice_vol_pct，非通话期自动恢复媒体音量并预留防削波余量 */
static void
fa_apply_active_volume(void)
{
	if (fa_voice_audio_active) {
		int pct = __atomic_load_n(&fa_voice_vol_pct, __ATOMIC_ACQUIRE);
		fa_apply_volume(fa_voice_vol_to_eighths(pct), false);
	} else {
		/* 裸 CS35L41 无 Halo DSP 振幅保护：未指定 fuxi_audio_atten 时给媒体/通知预留 -4.0 dB headroom 防高音破音 */
		uint32_t headroom = (fa.atten_db == 0u) ? FA_MEDIA_HEADROOM_EIGHTHS : 0u;
		fa_apply_volume(fa.vol_below_eighths + headroom, fa.vol_muted);
	}
}

static bool
cs35_init_one(struct fa_amp *amp)
{
	uint32_t st = 0, devid = 0, revid = 0;
	bool otp_done = false;
	unsigned i2c_err = 0;

	for (unsigned ms = 0; ms < 100; ms++) {
		if (cs35_read(amp->addr, CS35L41_IRQ1_STATUS4, &st)) {
			i2c_err = 0;
			if (st & CS35L41_OTP_BOOT_DONE) {
				otp_done = true;
				break;
			}
		} else if (++i2c_err >= 6u) {
			break;
		}
		sleep_ms(1);
	}
	if (!otp_done) {
		if (!fa.quiet_probe) {
			printf("fuxi-audio: %s (%#x): OTP_BOOT_DONE timeout (status4=%#x i2c_err=%u)\n",
			    amp->name, amp->addr, st, i2c_err);
		}
		return false;
	}
	if (cs35_read(amp->addr, CS35L41_IRQ1_STATUS3, &st) && (st & CS35L41_OTP_BOOT_ERR)) {
		printf("fuxi-audio: %s (%#x): OTP_BOOT_ERR (%#x)\n", amp->name, amp->addr, st);
		return false;
	}
	if (!cs35_read(amp->addr, CS35L41_DEVID, &devid) || !cs35_read(amp->addr, CS35L41_REVID, &revid)) {
		return false;
	}
	amp->devid = devid;
	amp->revid = revid;
	uint32_t expect = ((revid & 0xfu) % 2u) ? CS35L41R_CHIP_ID : CS35L41_CHIP_ID;
	if (devid != expect) {
		printf("fuxi-audio: %s (%#x): unexpected DEVID %#x (expected %#x, REVID %#x)\n",
		    amp->name, amp->addr, devid, expect, revid);
		return false;
	}

	/* Unlock TEST_KEY, apply silicon errata + OTP calibration unpack, lock TEST_KEY */
	if (!cs35_write(amp->addr, CS35L41_TEST_KEY_CTL, 0x55u) ||
	    !cs35_write(amp->addr, CS35L41_TEST_KEY_CTL, 0xAAu)) {
		return false;
	}
	bool ok = cs35_apply_errata(amp) && cs35_otp_unpack(amp);
	(void)cs35_write(amp->addr, CS35L41_TEST_KEY_CTL, 0xCCu);
	(void)cs35_write(amp->addr, CS35L41_TEST_KEY_CTL, 0x33u);
	if (!ok) {
		printf("fuxi-audio: %s (%#x): errata/OTP unpack failed\n", amp->name, amp->addr);
		return false;
	}

	/* GPIO2 = push-pull active-low INT output (per fuxi DT gpio-config2) */
	(void)cs35_update(amp->addr, CS35L41_GPIO2_CTRL1, 0x80001000u, 0u);
	(void)cs35_update(amp->addr, CS35L41_GPIO_PAD_CONTROL, 0x07000000u, 4u << 24);
	(void)cs35_write(amp->addr, CS35L41_IRQ1_MASK1, 0x7FFCFE3Fu);

	/* Board DT hardware parameters: ind=1000 nH, cap=15 uF, ipk=4000 mA (0x40), dout_hiz=3 */
	if (!cs35_update(amp->addr, CS35L41_BSTCVRT_COEFF, 0x0000ffffu, 0x00002424u) ||
	    !cs35_update(amp->addr, CS35L41_BSTCVRT_SLOPE_LBST, 0x0000ff03u, 0x00007500u) ||
	    !cs35_update(amp->addr, CS35L41_BSTCVRT_PEAK_CUR, 0x0000007fu, 0x00000040u) ||
	    !cs35_update(amp->addr, CS35L41_PWR_CTRL2, 0x00000030u, 2u << 4) ||
	    !cs35_update(amp->addr, CS35L41_SP_HIZ_CTRL, 0x00000003u, 3u)) {
		return false;
	}

	/* I2S 48 kHz 16-bit stereo consumer mode (SCLK = 1.536 MHz), direct ASPRX1 -> DAC */
	if (!cs35_update(amp->addr, CS35L41_GLOBAL_CLK_CTRL, 0x1fu, 0x03u) ||
	    !cs35_write(amp->addr, CS35L41_SP_FORMAT, (16u << 24) | (16u << 16) | (2u << 8)) ||
	    !cs35_update(amp->addr, CS35L41_SP_RX_WL, 0x3fu, 16u) ||
	    !cs35_update(amp->addr, CS35L41_SP_FRAME_RX_SLOT, 0x3fu, amp->slot) ||
	    !cs35_update(amp->addr, CS35L41_DAC_PCM1_SRC, 0x7fu, 0x08u) ||
	    !cs35_write(amp->addr, CS35L41_TST_FS_MON0, 52u | (84u << 12))) {
		return false;
	}

	/* PLL_CLK_CTRL 6-step sequence for 1.536 MHz SCLK (extclk_cfg = 0x1B) */
	if (!cs35_update(amp->addr, CS35L41_PLL_CLK_CTRL, 1u << 11, 1u << 11) ||
	    !cs35_update(amp->addr, CS35L41_PLL_CLK_CTRL, 0x7e0u, 0x1bu << 5) ||
	    !cs35_update(amp->addr, CS35L41_PLL_CLK_CTRL, 1u << 4, 0u) ||
	    !cs35_update(amp->addr, CS35L41_PLL_CLK_CTRL, 0x07u, 0u) ||
	    !cs35_update(amp->addr, CS35L41_PLL_CLK_CTRL, 1u << 11, 0u) ||
	    !cs35_update(amp->addr, CS35L41_PLL_CLK_CTRL, 1u << 4, 1u << 4)) {
		return false;
	}

	/* Enable ASPRX1, natural full-bodied analog gain: Top/L(0x42)=15 (+17.5dB), Bot/R(0x40)=16 (+18.0dB), start muted */
	uint32_t amp_gain = (amp->slot == 0u) ? 15u : 16u;
	if (!cs35_update(amp->addr, CS35L41_SP_ENABLES, 1u << 16, 1u << 16) ||
	    !cs35_update(amp->addr, CS35L41_AMP_GAIN_CTRL, 0x3e0u, amp_gain << 5) ||
	    !cs35_write(amp->addr, CS35L41_AMP_DIG_VOL_CTRL, cs35_vol_reg(0, true))) {
		return false;
	}

	amp->present = true;
	printf("fuxi-audio: %s (%#x): CS35L41 DEVID=%#x REVID=%#02x OTPID=%#x slot=%u ready\n",
	    amp->name, amp->addr, amp->devid, amp->revid, amp->otpid, amp->slot);
	return true;
}

static bool
fa_setup_amps(void)
{
	unsigned found = 0;

	fa.quiet_probe = false;
	for (unsigned i = 0; i < 2; i++) {
		if (cs35_init_one(&fa.amps[i])) {
			found++;
		}
	}
	if (found == 0) {
		printf("fuxi-audio: 400 kHz GENI probe found 0 amps; pulsing reset and retrying at 100 kHz\n");
		fa_pulse_resets(5u, 20u);
		if (fa_set_geni_i2c_rate(100u)) {
			fa.i2c_failures = 6;
			for (unsigned i = 0; i < 2; i++) {
				if (cs35_init_one(&fa.amps[i])) {
					found++;
				}
			}
		}
	}
	if (found == 0) {
		printf("fuxi-audio: 100 kHz GENI retry found 0 amps; falling back to open-drain bitbang scan\n");
		fa.use_bitbang = true;
		fa.i2c_failures = 0;
		bb_i2c_bus_check_and_scan();
		fa_log_pin_state("bb");
		fa_pulse_resets(5u, 20u);
		for (unsigned i = 0; i < 2; i++) {
			if (cs35_init_one(&fa.amps[i])) {
				found++;
			}
		}
		if (found == 0) {
			fa.use_bitbang = false;
			mmio_wr(fa.i2c_sda.va, 0, (2u << 2) | (0u << 6) | 3u);
			mmio_wr(fa.i2c_scl.va, 0, (2u << 2) | (0u << 6) | 3u);
		}
	}
	return found > 0;
}

static void
fa_power_up_amps(void)
{
	static const struct cs35_reg_val pup_patch[] = {
		{ CS35L41_TEST_KEY_CTL, 0x00000055u },
		{ CS35L41_TEST_KEY_CTL, 0x000000AAu },
		{ 0x00002084u,          0x002F1AA0u },
		{ CS35L41_TEST_KEY_CTL, 0x000000CCu },
		{ CS35L41_TEST_KEY_CTL, 0x00000033u },
	};

	for (unsigned i = 0; i < 2; i++) {
		struct fa_amp *amp = &fa.amps[i];
		uint32_t st = 0;
		bool pup_done = false;

		if (!amp->present || amp->powered) {
			continue;
		}
		(void)cs35_write(amp->addr, CS35L41_AMP_DIG_VOL_CTRL, cs35_vol_reg(0, true));
		(void)cs35_write_seq(amp->addr, pup_patch, (unsigned)(sizeof(pup_patch) / sizeof(pup_patch[0])));
		(void)cs35_update(amp->addr, CS35L41_PWR_CTRL3, 1u << 4, 1u << 4);        /* CLASS H */
		(void)cs35_update(amp->addr, CS35L41_PWR_CTRL2, 0x31u, (2u << 4) | 1u);   /* BST_EN + AMP_EN */
		(void)cs35_update(amp->addr, CS35L41_PWR_CTRL1, 1u, 1u);                  /* GLOBAL_EN = 1 */
		for (unsigned ms = 0; ms < 100; ms++) {
			if (cs35_read(amp->addr, CS35L41_IRQ1_STATUS1, &st) && (st & CS35L41_PUP_DONE_MASK)) {
				pup_done = true;
				break;
			}
			sleep_ms(1);
		}
		(void)cs35_write(amp->addr, CS35L41_IRQ1_STATUS1, CS35L41_PUP_DONE_MASK);
		amp->powered = true;
		printf("fuxi-audio: %s (%#x): power-up %s (status1=%#x)\n",
		    amp->name, amp->addr, pup_done ? "PUP_DONE" : "TIMEOUT", st);
	}
	fa_apply_active_volume();
}

static void
fa_power_down_amps(void)
{
	static const struct cs35_reg_val pdn_patch[] = {
		{ CS35L41_TEST_KEY_CTL, 0x00000055u },
		{ CS35L41_TEST_KEY_CTL, 0x000000AAu },
		{ 0x00002084u,          0x002F1AA3u },
		{ CS35L41_TEST_KEY_CTL, 0x000000CCu },
		{ CS35L41_TEST_KEY_CTL, 0x00000033u },
	};
	bool any = false;

	for (unsigned i = 0; i < 2; i++) {
		if (fa.amps[i].present && fa.amps[i].powered) {
			(void)cs35_write(fa.amps[i].addr, CS35L41_AMP_DIG_VOL_CTRL, cs35_vol_reg(0, true));
			any = true;
		}
	}
	if (any) {
		sleep_ms(5);
	}
	for (unsigned i = 0; i < 2; i++) {
		struct fa_amp *amp = &fa.amps[i];
		uint32_t st = 0;

		if (!amp->present || !amp->powered) {
			continue;
		}
		(void)cs35_update(amp->addr, CS35L41_PWR_CTRL1, 1u, 0u);
		for (unsigned ms = 0; ms < 100; ms++) {
			if (cs35_read(amp->addr, CS35L41_IRQ1_STATUS1, &st) && (st & CS35L41_PDN_DONE_MASK)) {
				break;
			}
			sleep_ms(1);
		}
		(void)cs35_write(amp->addr, CS35L41_IRQ1_STATUS1, CS35L41_PDN_DONE_MASK);
		(void)cs35_update(amp->addr, CS35L41_PWR_CTRL2,
		    fa_k57_idle_sleep_en ? 0x31u : 1u, 0u);
		(void)cs35_write_seq(amp->addr, pdn_patch, (unsigned)(sizeof(pdn_patch) / sizeof(pdn_patch[0])));
		amp->powered = false;
	}
}

static void
fa_log_amp_status(void)
{
	for (unsigned i = 0; i < 2; i++) {
		struct fa_amp *amp = &fa.amps[i];
		uint32_t s1 = 0, s2 = 0, s3 = 0, s4 = 0, raw3 = 0, pwr1 = 0, pwr2 = 0, dvol = 0;
		uint32_t vctrl1 = 0, vctrl2 = 0, gain = 0;

		if (!amp->present) {
			continue;
		}
		(void)cs35_read(amp->addr, CS35L41_IRQ1_STATUS1, &s1);
		(void)cs35_read(amp->addr, CS35L41_IRQ1_STATUS2, &s2);
		(void)cs35_read(amp->addr, CS35L41_IRQ1_STATUS3, &s3);
		(void)cs35_read(amp->addr, CS35L41_IRQ1_STATUS4, &s4);
		(void)cs35_read(amp->addr, CS35L41_IRQ1_RAW_STATUS3, &raw3);
		(void)cs35_read(amp->addr, CS35L41_PWR_CTRL1, &pwr1);
		(void)cs35_read(amp->addr, CS35L41_PWR_CTRL2, &pwr2);
		(void)cs35_read(amp->addr, CS35L41_AMP_DIG_VOL_CTRL, &dvol);
		(void)cs35_read(amp->addr, CS35L41_BSTCVRT_VCTRL1, &vctrl1);
		(void)cs35_read(amp->addr, CS35L41_BSTCVRT_VCTRL2, &vctrl2);
		(void)cs35_read(amp->addr, CS35L41_AMP_GAIN_CTRL, &gain);
		printf("fuxi-audio: %s (%#x): playing status1=%#x(err=%u) s2=%#x status3=%#x s4=%#x raw3=%#x(pll_lock=%u) pwr=%#x/%#x dvol=%#x vctrl1=%#x vctrl2=%#x gain=%#x\n",
		    amp->name, amp->addr, s1, (s1 & CS35L41_IRQ1_ERR_MASK) != 0 ? 1u : 0u,
		    s2, s3, s4, raw3, ((s3 | raw3) & CS35L41_PLL_LOCK_BIT) != 0 ? 1u : 0u,
		    pwr1, pwr2, dvol, vctrl1, vctrl2, gain);
	}
}

static void __attribute__((noinline))
fa_record_write_done(void)
{
	if (fa.in_flight > 0u) {
		fa.in_flight--;
	}
	fa.periods_done++;
	if (fa.stream_active) {
		if (fa.min_inflight_active == 0u || fa.in_flight < fa.min_inflight_active) {
			fa.min_inflight_active = fa.in_flight;
		}
		uint64_t now = now_ms();
		if (fa.wd_last_ms != 0u && now >= fa.wd_last_ms) {
			uint64_t dt = now - fa.wd_last_ms;
			if (dt < 8u) fa.wd_hist[0]++;
			else if (dt <= 12u) fa.wd_hist[1]++;
			else if (dt <= 16u) fa.wd_hist[2]++;
			else if (dt <= 25u) fa.wd_hist[3]++;
			else if (dt < 500u) fa.wd_hist[4]++;
		}
		fa.wd_last_ms = now;
	}
}

static uint32_t fa_xray_detail = 0u; /* r883: boot-arg fuxi_audio_xray=1 enables 192-line detail dump */

static void __attribute__((noinline))
fa_log_xray(const char *tag)
{
	struct fa_pacing_state p;
	lck_mtx_lock(&fa_ring_lock);
	p = fa.pacing;
	lck_mtx_unlock(&fa_ring_lock);
	printf("fuxi-audio: xray(%s) in(wr=%u..%u bdr=%llu intra=%llu zruns=%llu mid_z=%llu clips=%llu gap_max=%ums gt15=%u gt25=%u) "
	    "out(bdr=%llu intra=%llu mid_z=%llu und=%llu holds=%llu rebuf=%llu dry=%llu adsp_gap=%ums ring=[%u..%u] min_inf=%u wd=[%u,%u,%u,%u,%u])\n",
	    tag, p.in_wr_min_frames, p.in_wr_max_frames, p.in_bdr_jumps, p.in_intra_jumps, p.in_zruns, p.in_mid_zruns,
	    p.in_clips, p.in_max_gap_ms, p.in_gap_gt15, p.in_gap_gt25,
	    p.out_bdr_jumps, p.out_intra_jumps, p.out_mid_zruns, p.underruns, p.partial_holds, p.rebuffer_events,
	    p.adsp_dry_events, p.adsp_max_gap_ms, p.ring_min_frames, p.ring_max_frames, fa.min_inflight_active,
	    fa.wd_hist[0], fa.wd_hist[1], fa.wd_hist[2], fa.wd_hist[3], fa.wd_hist[4]);
	if (fa_xray_detail != 0u) {
		for (uint32_t i = 0u; i < p.in_ev_n && i < FA_XRAY_EV_MAX; i++) {
			const struct fa_xray_event *e = &p.in_ev[i];
			printf("fuxi-audio: xray-in[%u] k=%u t=%llums pos=%u ex=%u L=%d->%d R=%d->%d\n",
			    i, (unsigned)e->kind, e->ms, e->pos, e->extra, (int)e->prev_l, (int)e->cur_l, (int)e->prev_r, (int)e->cur_r);
		}
		for (uint32_t i = 0u; i < p.out_ev_n && i < FA_XRAY_EV_MAX; i++) {
			const struct fa_xray_event *e = &p.out_ev[i];
			printf("fuxi-audio: xray-out[%u] k=%u t=%llums ring=%u ex=%u L=%d->%d R=%d->%d\n",
			    i, (unsigned)e->kind, e->ms, e->pos, e->extra, (int)e->prev_l, (int)e->cur_l, (int)e->prev_r, (int)e->cur_r);
		}
	}
}

/* ---- 5. GPR & AudioReach packet builders / parser --------------------------------------------------- */

struct ar_writer {
	uint8_t *p;
	uint32_t n;
	uint32_t cap;
	bool bad;
};

static void
ar_put8(struct ar_writer *w, uint32_t v)
{
	if (w->n + 1u > w->cap) {
		w->bad = true;
		return;
	}
	w->p[w->n++] = (uint8_t)v;
}

static void
ar_put16(struct ar_writer *w, uint32_t v)
{
	ar_put8(w, v);
	ar_put8(w, v >> 8);
}

static void
ar_put32(struct ar_writer *w, uint32_t v)
{
	ar_put16(w, v);
	ar_put16(w, v >> 16);
}

static void
ar_set32(struct ar_writer *w, uint32_t at, uint32_t v)
{
	if (at + 4u <= w->n) {
		w->p[at] = (uint8_t)v;
		w->p[at + 1u] = (uint8_t)(v >> 8);
		w->p[at + 2u] = (uint8_t)(v >> 16);
		w->p[at + 3u] = (uint8_t)(v >> 24);
	}
}

static uint32_t
ar_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t
ar_align8(uint32_t v)
{
	return (v + 7u) & ~7u;
}

static void
ar_pad_to(struct ar_writer *w, uint32_t end)
{
	while (!w->bad && w->n < end) {
		ar_put8(w, 0);
	}
}

static void
ar_begin(struct ar_writer *w, uint8_t *out, uint32_t cap, uint32_t dst, uint32_t token, uint32_t opcode)
{
	w->p = out;
	w->n = 0;
	w->cap = cap < GPR_MAX_PACKET ? cap : GPR_MAX_PACKET;
	w->bad = false;
	ar_put32(w, 0);
	ar_put32(w, GPR_DOMAIN_ADSP | (GPR_DOMAIN_APPS << 8));
	ar_put32(w, GPR_CLIENT_PORT);
	ar_put32(w, dst);
	ar_put32(w, token);
	ar_put32(w, opcode);
}

static uint32_t
ar_finish(struct ar_writer *w)
{
	if (w->bad) {
		return 0;
	}
	ar_set32(w, 0, (GPR_VERSION & 0xfu) | ((GPR_HEADER_BYTES / 4u) << 4) | (w->n << 8));
	return w->n;
}

static uint32_t
ar_cmd_start(struct ar_writer *w)
{
	uint32_t at = w->n;
	ar_put32(w, 0);
	ar_put32(w, 0);
	ar_put32(w, 0);
	ar_put32(w, 0);
	return at;
}

static void
ar_cmd_end(struct ar_writer *w, uint32_t at)
{
	ar_set32(w, at + 12u, w->n - at - CMD_HEADER);
}

static uint32_t
ar_param_begin(struct ar_writer *w, uint32_t iid, uint32_t id)
{
	uint32_t at = w->n;
	ar_put32(w, iid);
	ar_put32(w, id);
	ar_put32(w, 0);
	ar_put32(w, 0);
	return at;
}

static void
ar_param_end(struct ar_writer *w, uint32_t at)
{
	ar_pad_to(w, at + ar_align8(w->n - at));
	ar_set32(w, at + 8u, w->n - at - PARAM_HEADER);
}

/* 精确写入真实 param_size 后再做 8B 对齐填充（对齐原厂 PAL payloadMFCConfig: 1ch=10B/2ch=12B，外层 pad 至 16B） */
static void
ar_param_end_exact(struct ar_writer *w, uint32_t at)
{
	ar_set32(w, at + 8u, w->n - at - PARAM_HEADER);
	ar_pad_to(w, at + ar_align8(w->n - at));
}

struct ar_mod_desc {
	uint32_t mod, iid, ins, outs;
};

struct ar_link_desc {
	uint32_t from, to;
};

static uint32_t
ar_build_graph_open_ex(uint8_t *out, uint32_t cap, uint32_t token, uint32_t sg_id, uint32_t dir, uint32_t scenario,
    const struct ar_mod_desc *mods, unsigned nmods, const struct ar_link_desc *links, unsigned nlinks)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_GRAPH_OPEN);
	uint32_t cmd = ar_cmd_start(&w);

	uint32_t at = ar_param_begin(&w, AR_APM_IID, PARAM_SG_CONFIG);
	ar_put32(&w, 1);
	ar_put32(&w, sg_id);
	ar_put32(&w, 3);
	ar_put32(&w, PROP_SG_PERF); ar_put32(&w, 4); ar_put32(&w, PERF_LOW_LATENCY);
	ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4); ar_put32(&w, dir);
	ar_put32(&w, PROP_SG_SCENARIO); ar_put32(&w, 4); ar_put32(&w, scenario);
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_APM_IID, PARAM_CONTAINER_CONFIG);
	ar_put32(&w, 1);
	ar_put32(&w, sg_id);
	ar_put32(&w, 4);
	ar_put32(&w, PROP_CONT_CAPS); ar_put32(&w, 8); ar_put32(&w, 1); ar_put32(&w, CONTAINER_GC);
	ar_put32(&w, PROP_CONT_POS); ar_put32(&w, 4); ar_put32(&w, POS_STREAM);
	ar_put32(&w, PROP_CONT_STACK); ar_put32(&w, 4); ar_put32(&w, STACK_BYTES);
	ar_put32(&w, PROP_CONT_DOMAIN); ar_put32(&w, 4); ar_put32(&w, DOMAIN_ADSP);
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_LIST);
	ar_put32(&w, 1);
	ar_put32(&w, sg_id);
	ar_put32(&w, sg_id);
	ar_put32(&w, nmods);
	for (unsigned i = 0; i < nmods; i++) {
		ar_put32(&w, mods[i].mod);
		ar_put32(&w, mods[i].iid);
	}
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_PROP);
	ar_put32(&w, nmods);
	for (unsigned i = 0; i < nmods; i++) {
		ar_put32(&w, mods[i].iid);
		ar_put32(&w, 1);
		ar_put32(&w, PROP_PORT_INFO);
		ar_put32(&w, 8);
		ar_put32(&w, mods[i].ins);
		ar_put32(&w, mods[i].outs);
	}
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_CONN);
	ar_put32(&w, nlinks);
	for (unsigned i = 0; i < nlinks; i++) {
		ar_put32(&w, links[i].from);
		ar_put32(&w, OUT_PORT);
		ar_put32(&w, links[i].to);
		ar_put32(&w, IN_PORT);
	}
	ar_param_end(&w, at);

	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static uint32_t
ar_build_graph_open(uint8_t *out, uint32_t cap, uint32_t token, uint32_t sg_id, uint32_t dir,
    const struct ar_mod_desc *mods, unsigned nmods, const struct ar_link_desc *links, unsigned nlinks)
{
	return ar_build_graph_open_ex(out, cap, token, sg_id, dir, SCENARIO_PLAYBACK, mods, nmods, links, nlinks);
}

static uint32_t
ar_build_config_speaker(uint8_t *out, uint32_t cap, uint32_t token)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);

	uint32_t at = ar_param_begin(&w, AR_IID_SPEAKER_I2S, PARAM_I2S_INTF);
	ar_put32(&w, LPAIF_MAIN);
	ar_put32(&w, I2S_SECONDARY);
	ar_put16(&w, I2S_SD1);
	ar_put16(&w, WS_INTERNAL);
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_IID_SPEAKER_I2S, PARAM_HW_EP_MF);
	ar_put32(&w, FA_RATE);
	ar_put16(&w, 16);
	ar_put16(&w, FA_CHANNELS);
	ar_put32(&w, 1);
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_IID_SPEAKER_I2S, PARAM_FRAME_SIZE_FACTOR);
	ar_put32(&w, 1);
	ar_param_end(&w, at);

	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static void
ar_put_pcm_out(struct ar_writer *w, uint32_t iid, uint32_t interleaving)
{
	uint32_t at = ar_param_begin(w, iid, PARAM_PCM_OUTPUT);
	ar_put32(w, 1);
	ar_put32(w, MEDIA_PCM);
	ar_put32(w, (16u + FA_CHANNELS + 3u) & ~3u);
	ar_put16(w, 16);
	ar_put16(w, 1);
	ar_put16(w, 16);
	ar_put16(w, 15);
	ar_put16(w, 1);
	ar_put16(w, interleaving);
	ar_put16(w, 0);
	ar_put16(w, FA_CHANNELS);
	ar_put8(w, 1); /* FL */
	ar_put8(w, 2); /* FR */
	ar_param_end(w, at);
}

static uint32_t
ar_build_config_stream(uint8_t *out, uint32_t cap, uint32_t token)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	ar_put_pcm_out(&w, AR_IID_PLAY_DEC, INTERLEAVED);
	ar_put_pcm_out(&w, AR_IID_PLAY_CNV, DEINTERLEAVED_UNPACKED);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static uint32_t
ar_build_config_shmem(uint8_t *out, uint32_t cap, uint32_t token)
{
	struct ar_writer w;
	uint32_t body = ar_align8(12u + 16u + FA_CHANNELS);

	ar_begin(&w, out, cap, AR_IID_PLAY_SHMEM, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, AR_IID_PLAY_SHMEM, PARAM_MEDIA_FORMAT);
	ar_put32(&w, 1);
	ar_put32(&w, MEDIA_PCM);
	ar_put32(&w, body + PARAM_HEADER - 12u);
	ar_put32(&w, FA_RATE);
	ar_put16(&w, 16);
	ar_put16(&w, 1);
	ar_put16(&w, 16);
	ar_put16(&w, 15);
	ar_put16(&w, 1);
	ar_put16(&w, FA_CHANNELS);
	ar_put8(&w, 1); /* FL */
	ar_put8(&w, 2); /* FR */
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static uint32_t
ar_build_sg_cmd(uint8_t *out, uint32_t cap, uint32_t token, uint32_t opcode, uint32_t sg)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, opcode);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, AR_APM_IID, PARAM_SG_LIST);
	ar_put32(&w, 1);
	ar_put32(&w, sg);
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static uint32_t
ar_build_map(uint8_t *out, uint32_t cap, uint32_t token, uint64_t addr, uint32_t bytes)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_MEM_MAP);
	ar_put16(&w, 3);
	ar_put16(&w, 1);
	ar_put32(&w, 0);
	ar_put32(&w, (uint32_t)addr);
	ar_put32(&w, (uint32_t)(addr >> 32));
	ar_put32(&w, (bytes + 4095u) & ~4095u);
	ar_pad_to(&w, w.n + CMD_HEADER);
	return ar_finish(&w);
}

static uint32_t
ar_build_unmap(uint8_t *out, uint32_t cap, uint32_t token, uint32_t handle)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_MEM_UNMAP);
	ar_put32(&w, handle);
	ar_pad_to(&w, w.n + CMD_HEADER);
	return ar_finish(&w);
}

static uint32_t
ar_build_write(uint8_t *out, uint32_t cap, uint32_t token, uint64_t addr, uint32_t handle, uint32_t bytes)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_IID_PLAY_SHMEM, token, AR_OP_WRITE);
	ar_put32(&w, (uint32_t)addr);
	ar_put32(&w, (uint32_t)(addr >> 32));
	ar_put32(&w, handle);
	ar_put32(&w, bytes);
	ar_put32(&w, 0); ar_put32(&w, 0); ar_put32(&w, 0);
	ar_put32(&w, 0); ar_put32(&w, 0); ar_put32(&w, 0); ar_put32(&w, 0);
	return ar_finish(&w);
}

struct ar_answer {
	uint32_t opcode, token, result_opcode, status, handle;
	uint32_t addr_lsw, data_size, data_offset;
};

static void fa_mic_on_read_done(const struct ar_answer *a);
static bool fa_voice_rx_tap_open;
static bool fa_voice_tx_tap_open;
static void fa_voice_rx_tap_poll(const struct ar_answer *a);

static bool
ar_parse_packet(const uint8_t *in, uint32_t length, struct ar_answer *a)
{
	if (length < GPR_HEADER_BYTES) {
		return false;
	}
	uint32_t w0 = ar_le32(in);
	uint32_t ver = w0 & 0xfu;
	uint32_t hdr = ((w0 >> 4) & 0xfu) * 4u;
	uint32_t sz = w0 >> 8;

	if (ver != GPR_VERSION || hdr < GPR_HEADER_BYTES || sz < hdr || sz > length) {
		return false;
	}
	const uint8_t *d = in + hdr;
	uint32_t plen = sz - hdr;

	bzero(a, sizeof(*a));
	a->token = ar_le32(in + 16);
	a->opcode = ar_le32(in + 20);
	if (a->opcode == GPR_OP_BASIC_RESULT && plen >= 8) {
		a->result_opcode = ar_le32(d);
		a->status = ar_le32(d + 4);
	} else if (a->opcode == GPR_OP_APM_SPF_STATE && plen >= 4) {
		a->status = ar_le32(d);
	} else if (a->opcode == AR_OP_MEM_MAP_DONE && plen >= 4) {
		a->handle = ar_le32(d);
	} else if ((a->opcode == PRM_OP_RSP_REQ_HW_RSC || a->opcode == PRM_OP_RSP_REL_HW_RSC) && plen >= 4) {
		if (plen >= 8) {
			a->result_opcode = ar_le32(d);
			a->status = ar_le32(d + 4);
		} else {
			a->status = ar_le32(d);
		}
	} else if (a->opcode == AR_OP_WRITE_DONE && plen >= 16) {
		a->handle = ar_le32(d + 8);
		a->status = ar_le32(d + 12);
	} else if (a->opcode == AR_OP_READ_DONE && plen >= 24) {
		/* DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_DONE_V2: +0 status, +4 addr_lsw, +8 addr_msw, +12 handle, +16 size, +20 ts_lsw */
		a->status = ar_le32(d + 0);
		a->addr_lsw = ar_le32(d + 4);
		a->handle = ar_le32(d + 12);
		a->data_size = ar_le32(d + 16);
		a->data_offset = 0u;
	}
	return true;
}

/* Called on ADSP link_thread: copy into ring and wake audio worker. */
static int fa_voice_want;
static int fa_voice_audio_active;
static uint32_t fa_voice_async_logs;
static uint32_t fa_voice_codec_rate = 8000u;
static uint32_t fa_voice_applied_rate;
static uint32_t fa_voice_rate_gen;
static uint32_t fa_voice_probed_gen;
static uint64_t fa_voice_last_reprobe_ms;
static uint32_t fa_voice_reprobe_cnt;
static uint32_t fa_voice_rebuild_cnt;

static void
fa_gpr_on_rx(const uint8_t *data, uint32_t length)
{
	if ((fa_voice_audio_active || __atomic_load_n(&fa_voice_want, __ATOMIC_ACQUIRE)) &&
	    length >= GPR_HEADER_BYTES && fa_voice_async_logs < 32u) {
		uint32_t op = ar_le32(data + 20u);
		if (op != GPR_OP_BASIC_RESULT && op != AR_OP_WRITE_DONE && op != AR_OP_READ_DONE &&
		    op != AR_OP_RSP_GET_CFG && op != AR_OP_MEM_MAP_DONE && op != GPR_OP_APM_SPF_STATE &&
		    op != PRM_OP_RSP_REQ_HW_RSC && op != PRM_OP_RSP_REL_HW_RSC) {
			fa_voice_async_logs++;
			printf("fuxi-voice: async GPR RX #%u src=%#x dst=%#x op=%#x len=%u d0=%#x d1=%#x\n",
			    fa_voice_async_logs, ar_le32(data + 8u), ar_le32(data + 12u), op, length,
			    length >= 28u ? ar_le32(data + 24u) : 0u,
			    length >= 32u ? ar_le32(data + 28u) : 0u);
		}
	}
	lck_mtx_lock(&fa_gpr_lock);
	if (fa.gpr_count < FA_GPR_RING_SIZE) {
		struct fa_gpr_msg *m = &fa.gpr_ring[(fa.gpr_head + fa.gpr_count) % FA_GPR_RING_SIZE];
		m->length = length < FA_GPR_MSG_MAX ? length : FA_GPR_MSG_MAX;
		memcpy(m->data, data, m->length);
		fa.gpr_count++;
	}
	thread_wakeup(&fa.gpr_count);
	lck_mtx_unlock(&fa_gpr_lock);
}

static bool
fa_next_answer(struct ar_answer *a, uint32_t wait_ms)
{
	uint64_t end = now_ms() + wait_ms;

	for (;;) {
		uint8_t buf[FA_GPR_MSG_MAX];
		uint32_t len = 0;

		lck_mtx_lock(&fa_gpr_lock);
		if (fa.gpr_count > 0) {
			struct fa_gpr_msg *m = &fa.gpr_ring[fa.gpr_head];
			len = m->length;
			memcpy(buf, m->data, len);
			fa.gpr_head = (fa.gpr_head + 1u) % FA_GPR_RING_SIZE;
			fa.gpr_count--;
			lck_mtx_unlock(&fa_gpr_lock);
			if (ar_parse_packet(buf, len, a)) {
				fa.gpr_answers++;
				return true;
			}
			continue;
		}
		uint64_t now = now_ms();
		if (now >= end || !fa.wanted) {
			lck_mtx_unlock(&fa_gpr_lock);
			return false;
		}
		uint64_t deadline;
		clock_interval_to_deadline((uint32_t)(end - now), NSEC_PER_MSEC, &deadline);
		lck_mtx_sleep_deadline(&fa_gpr_lock, LCK_SLEEP_DEFAULT, &fa.gpr_count, THREAD_UNINT, deadline);
		lck_mtx_unlock(&fa_gpr_lock);
	}
}

static bool
fa_gpr_send(const uint8_t *pkt, uint32_t len)
{
	if (len == 0) {
		return false;
	}
	int err = hakios_adsp_gpr_send(pkt, len);
	if (err != 0) {
		printf("fuxi-audio: gpr send len=%u failed (err=%d)\n", len, err);
		return false;
	}
	return true;
}

static bool
fa_ar_cmd(const uint8_t *pkt, uint32_t len, uint32_t opcode)
{
	struct ar_answer a;
	uint64_t end = now_ms() + 2000;

	if (!fa_gpr_send(pkt, len)) {
		return false;
	}
	while (now_ms() < end && fa.wanted) {
		if (!fa_next_answer(&a, 200)) {
			continue;
		}
		if (a.opcode == AR_OP_MEM_MAP_DONE && opcode == AR_OP_MEM_MAP) {
			fa.mem_handle = a.handle;
			return true;
		}
		if (a.opcode == PRM_OP_RSP_REQ_HW_RSC && opcode == PRM_OP_REQ_HW_RSC) {
			fa.last_status = a.status;
			return a.status == 0;
		}
		if (a.opcode == PRM_OP_RSP_REL_HW_RSC && opcode == PRM_OP_REL_HW_RSC) {
			fa.last_status = a.status;
			return a.status == 0;
		}
		if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == opcode) {
			fa.last_status = a.status;
			return a.status == 0;
		}
		if (a.opcode == AR_OP_WRITE_DONE) {
			if (fa.in_flight > 0) {
				fa.in_flight--;
			}
			fa.periods_done++;
		} else if (a.opcode == AR_OP_READ_DONE) {
			if (fa_voice_audio_active && (fa_voice_rx_tap_open || fa_voice_tx_tap_open)) {
				fa_voice_rx_tap_poll(&a);
			} else {
				fa_mic_on_read_done(&a);
			}
		}
	}
	fa.last_status = 0xffffffc4u;
	return false;
}

static bool
fa_wait_spf_ready(void)
{
	uint8_t pkt[GPR_HEADER_BYTES];

	for (unsigned q = 0; q < 60 && fa.wanted; q++) {
		struct ar_writer w;
		ar_begin(&w, pkt, sizeof(pkt), GPR_PORT_APM, ++fa.gpr_token, GPR_OP_APM_GET_SPF_STATE);
		uint32_t len = ar_finish(&w);

		if (fa_gpr_send(pkt, len)) {
			uint64_t end = now_ms() + 500;
			struct ar_answer a;
			while (now_ms() < end && fa.wanted) {
				if (!fa_next_answer(&a, 200)) {
					continue;
				}
				if (a.opcode == GPR_OP_APM_SPF_STATE) {
					fa.last_status = a.status;
					if (a.status == 1) {
						printf("fuxi-audio: APM SPF ready after %u queries\n", q + 1);
						return true;
					}
					break;
				}
				if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == GPR_OP_APM_GET_SPF_STATE) {
					fa.last_status = a.status;
					break;
				}
			}
		}
		sleep_ms(100);
	}
	printf("fuxi-audio: APM SPF not ready (last_status=%#x)\n", fa.last_status);
	return false;
}

static bool
fa_open_graphs(void)
{
	static const struct ar_mod_desc spk_mods[] = {
		{ AR_MOD_I2S_SINK, AR_IID_SPEAKER_I2S, 1, 0 },
	};
	static const struct ar_mod_desc play_mods[] = {
		{ AR_MOD_WR_SHMEM, AR_IID_PLAY_SHMEM, 0, 1 },
		{ AR_MOD_PCM_DEC,  AR_IID_PLAY_DEC,   1, 1 },
		{ AR_MOD_PCM_CNV,  AR_IID_PLAY_CNV,   1, 1 },
	};
	static const struct ar_link_desc play_links[] = {
		{ AR_IID_PLAY_SHMEM, AR_IID_PLAY_DEC },
		{ AR_IID_PLAY_DEC,   AR_IID_PLAY_CNV },
		{ AR_IID_PLAY_CNV,   AR_IID_SPEAKER_I2S },
	};
	uint8_t b[GPR_MAX_PACKET];
	uint32_t n;

	n = ar_build_graph_open(b, sizeof(b), ++fa.gpr_token, AR_SG_SPEAKER, DIR_TX, spk_mods, 1, NULL, 0);
	if (!fa_ar_cmd(b, n, AR_OP_GRAPH_OPEN)) {
		printf("fuxi-audio: open speaker graph failed (status=%#x)\n", fa.last_status);
		return false;
	}
	n = ar_build_config_speaker(b, sizeof(b), ++fa.gpr_token);
	if (!fa_ar_cmd(b, n, AR_OP_SET_CFG)) {
		printf("fuxi-audio: config speaker graph failed (status=%#x)\n", fa.last_status);
		return false;
	}
	n = ar_build_graph_open(b, sizeof(b), ++fa.gpr_token, AR_SG_PLAY, DIR_RX, play_mods, 3, play_links, 3);
	if (!fa_ar_cmd(b, n, AR_OP_GRAPH_OPEN)) {
		printf("fuxi-audio: open playback graph failed (status=%#x)\n", fa.last_status);
		return false;
	}
	n = ar_build_config_stream(b, sizeof(b), ++fa.gpr_token);
	if (!fa_ar_cmd(b, n, AR_OP_SET_CFG)) {
		printf("fuxi-audio: config playback stream failed (status=%#x)\n", fa.last_status);
		return false;
	}
	n = ar_build_config_shmem(b, sizeof(b), ++fa.gpr_token);
	if (!fa_ar_cmd(b, n, AR_OP_SET_CFG)) {
		printf("fuxi-audio: config playback shmem failed (status=%#x)\n", fa.last_status);
		return false;
	}
	n = ar_build_map(b, sizeof(b), ++fa.gpr_token, fa.dsp_addr, FA_DMA_BYTES);
	if (!fa_ar_cmd(b, n, AR_OP_MEM_MAP)) {
		printf("fuxi-audio: map DMA buffer failed (status=%#x)\n", fa.last_status);
		return false;
	}
	fa.graphs_open = true;
	printf("fuxi-audio: AudioReach graphs open & mapped (handle=%#x)\n", fa.mem_handle);
	return true;
}

static bool
fa_graphs_op(uint32_t opcode)
{
	uint8_t b[GPR_MAX_PACKET];
	uint32_t first = (opcode == AR_OP_GRAPH_STOP || opcode == AR_OP_GRAPH_CLOSE) ? AR_SG_PLAY : AR_SG_SPEAKER;
	uint32_t second = (first == AR_SG_PLAY) ? AR_SG_SPEAKER : AR_SG_PLAY;
	bool ok1 = fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, opcode, first), opcode);
	bool ok2 = fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, opcode, second), opcode);

	return ok1 && ok2;
}

static bool
fa_submit_period(const int16_t *samples)
{
	uint8_t b[GPR_MAX_PACKET];
	uint32_t slot = (uint32_t)(fa.periods_sent % FA_DMA_SLOTS);
	uint8_t *dst = fa.dma_va + slot * FA_PERIOD_BYTES;

	if (samples != NULL) {
		memcpy(dst, samples, FA_PERIOD_BYTES);
	} else {
		bzero(dst, FA_PERIOD_BYTES);
	}
	dcache_clean(dst, FA_PERIOD_BYTES);
	uint32_t n = ar_build_write(b, sizeof(b), (uint32_t)fa.periods_sent,
	    fa.dsp_addr + slot * FA_PERIOD_BYTES, fa.mem_handle, FA_PERIOD_BYTES);
	if (!fa_gpr_send(b, n)) {
		return false;
	}
	fa.periods_sent++;
	fa.in_flight++;
	return true;
}

extern uint64_t hakios_adsp_link_beat_age_ms(void) __attribute__((weak));

static bool
fa_start_stream(void)
{
	if (fa.stream_active) {
		return true;
	}
	if (!fa_graphs_op(AR_OP_GRAPH_PREPARE) || !fa_graphs_op(AR_OP_GRAPH_START)) {
		uint64_t beat_age = (hakios_adsp_link_beat_age_ms != NULL) ? hakios_adsp_link_beat_age_ms() : 0ULL;
		printf("fuxi-audio: graph prepare/start failed (status=%#x beat_age=%llums), stop+retry once\n",
		    fa.last_status, beat_age);
		/* r851: 清理半残 graph 状态机后立刻重试一次，避免单次状态错位卡死静音 */
		(void)fa_graphs_op(AR_OP_GRAPH_STOP);
		sleep_ms(30);
		if (!fa_graphs_op(AR_OP_GRAPH_PREPARE) || !fa_graphs_op(AR_OP_GRAPH_START)) {
			beat_age = (hakios_adsp_link_beat_age_ms != NULL) ? hakios_adsp_link_beat_age_ms() : 0ULL;
			printf("fuxi-audio: graph prepare/start retry failed (status=%#x beat_age=%llums)\n",
			    fa.last_status, beat_age);
			return false;
		}
	}
	fa.stream_active = true;
	fa.in_flight = 0;
	fa.wd_last_ms = 0;
	fa.run_first = fa.periods_done;
	fa.amp_status_logged = false;
	/* Pre-fill 6 silent 10 ms periods (60 ms) so Secondary I2S SCLK stays continuous during CS35L41 power-up */
	for (unsigned i = 0; i < FA_IN_FLIGHT; i++) {
		(void)fa_submit_period(NULL);
	}
	sleep_ms(15);
	fa_power_up_amps();
	/* 功放上电阻塞 (~70..80ms) 期间预填静音已陆续播完，立即排空 WRITE_DONE 并补 2 个静音保底，防起播瞬间 ADSP 干烧爆音 */
	struct ar_answer a;
	while (fa_next_answer(&a, 0)) {
		if (a.opcode == AR_OP_WRITE_DONE) {
			if (fa.in_flight > 0) {
				fa.in_flight--;
			}
			fa.periods_done++;
		} else if (a.opcode == AR_OP_READ_DONE) {
			fa_mic_on_read_done(&a);
		}
	}
	while (fa.in_flight < 2u) {
		if (!fa_submit_period(NULL)) {
			break;
		}
	}
	/* 仅在积压超过高水位时才裁剪保音画同步；保留短通知音与预缓冲水位，并启用 8ms 线性淡入消灭阶跃咔啪 */
	lck_mtx_lock(&fa_ring_lock);
	if (fa.pacing.ring_wr - fa.pacing.ring_rd > FA_RING_HIGH_WATER) {
		fa.pacing.ring_rd = fa.pacing.ring_wr - FA_RING_TARGET_LAT;
		fa.pacing.hw_trims++;
	}
	fa_pacing_reset_stream(&fa.pacing);
	lck_mtx_unlock(&fa_ring_lock);
	return true;
}

static void
fa_stop_stream(void)
{
	if (!fa.stream_active) {
		return;
	}
	if (fa.periods_done >= fa.run_first + 50u) {
		fa_log_amp_status();
	}
	fa_power_down_amps();
	fa.stream_active = false;
	__atomic_store_n(&gFuxiAudioLastStopMs, now_ms(), __ATOMIC_RELEASE);
	(void)fa_graphs_op(AR_OP_GRAPH_STOP);
	fa.in_flight = 0;
}

bool hakios_fuxi_audio_is_active(void);
bool __attribute__((noinline)) HAKIOS_R930_NOFP
hakios_fuxi_audio_is_active(void)
{
	const bool hw_playing = fa.stream_active || (fa_voice_audio_active != 0);
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	const uint64_t cur_ms = ns / 1000000ULL;
	const uint64_t last_stop = __atomic_load_n(&gFuxiAudioLastStopMs, __ATOMIC_ACQUIRE);
	return hakios_k50_audio_is_active_window(hw_playing, cur_ms, last_stop,
	    HAKIOS_K55_AUDIO_TAIL_MS);
}

/* ---- 6. Boot stereo test tone & /dev/hakios-audio sink ---------------------------------------------- */

static const int16_t k_sine64[64] = {
	0, 3212, 6393, 9512, 12539, 15446, 18204, 20787, 23170, 25329, 27245, 28898, 30273, 31356, 32137, 32609,
	32767, 32609, 32137, 31356, 30273, 28898, 27245, 25329, 23170, 20787, 18204, 15446, 12539, 9512, 6393, 3212,
	0, -3212, -6393, -9512, -12539, -15446, -18204, -20787, -23170, -25329, -27245, -28898, -30273, -31356, -32137, -32609,
	-32767, -32609, -32137, -31356, -30273, -28898, -27245, -25329, -23170, -20787, -18204, -15446, -12539, -9512, -6393, -3212,
};

static void
fa_play_boot_tone(void)
{
	int16_t period[FA_PERIOD_FRAMES * FA_CHANNELS];
	uint64_t frame = 0;
	uint64_t total_frames = 57600u; /* 1.2 s at 48 kHz */
	uint64_t start_sent = fa.periods_sent;
	uint64_t start_done = fa.periods_done;

	printf("fuxi-audio: playing 1.2 s stereo test tone (L=750 Hz, R=375 Hz, atten=%u dB)\n", fa.atten_db);
	if (!fa_start_stream()) {
		return;
	}
	uint64_t end = now_ms() + 1800;
	while (fa.wanted && now_ms() < end) {
		while (fa.in_flight < FA_IN_FLIGHT) {
			if (frame < total_frames) {
				for (unsigned i = 0; i < FA_PERIOD_FRAMES; i++, frame++) {
					/* Gentle -12 dBFS digital amplitude + amp attenuation -> safe and clear */
					int16_t l = (int16_t)(k_sine64[frame & 63u] >> 2);
					int16_t r = (int16_t)(k_sine64[(frame >> 1) & 63u] >> 2);
					period[2 * i] = l;
					period[2 * i + 1] = r;
				}
				if (!fa_submit_period(period)) {
					break;
				}
			} else {
				/* Trailing silence to drain cleanly before power-down */
				if (!fa_submit_period(NULL)) {
					break;
				}
			}
		}
		struct ar_answer a;
		if (fa_next_answer(&a, 50) && a.opcode == AR_OP_WRITE_DONE) {
			if (fa.in_flight > 0) {
				fa.in_flight--;
			}
			fa.periods_done++;
			if (!fa.amp_status_logged && fa.periods_done - fa.run_first >= 10) {
				fa_log_amp_status();
				fa.amp_status_logged = true;
			}
			if (frame >= total_frames + 4 * FA_PERIOD_FRAMES) {
				break;
			}
		}
	}
	fa_stop_stream();
	printf("fuxi-audio: test tone done (sent=%llu returned=%llu i2c_err=%u)\n",
	    fa.periods_sent - start_sent, fa.periods_done - start_done, fa.i2c_failures);
}

/* Non-blocking sink callback invoked from /dev/hakios-audio write(). */
static uint32_t
fuxi_audio_sink(const int16_t *frames, uint32_t count)
{
	uint32_t taken = 0;

	if (!fa.hw_ready || fa.pcm_ring == NULL || count == 0) {
		return 0;
	}
	lck_mtx_lock(&fa_ring_lock);
	if (fa_voice_audio_active) {
		/* 通话期间不积压媒体音频，避免挂断恢复媒体播放时音画错位 */
		fa.pacing.ring_rd = fa.pacing.ring_wr;
		fa.pacing.first_buffered_ms = 0;
		lck_mtx_unlock(&fa_ring_lock);
		return count;
	}
	taken = fa_pacing_push_locked(&fa.pacing, fa.pcm_ring, FA_RING_FRAMES, frames, count, now_ms());
	fa.sink_writes++;
	fa.sink_frames += taken;
	fa.sink_dropped += (count - taken);
	lck_mtx_unlock(&fa_ring_lock);

	/* Feed full-range raw PCM into /dev/hakios-audio-tap when screen recording is active (0 overhead otherwise) */
	fa_tap_push_raw(frames, count);

	lck_mtx_lock(&fa_gpr_lock);
	thread_wakeup(&fa.gpr_count);
	lck_mtx_unlock(&fa_gpr_lock);
	return taken;
}

static enum fa_pull_result
fa_pull_period(int16_t *out)
{
	enum fa_pull_result pr;

	lck_mtx_lock(&fa_ring_lock);
	pr = fa_pacing_pull_locked(&fa.pacing, fa.pcm_ring, FA_RING_FRAMES, fa.in_flight, now_ms(), out);
	lck_mtx_unlock(&fa_ring_lock);
	return pr;
}

static void
fa_sync_volume(void)
{
	static int last_route = -1;
	uint32_t below = 0, gen = 0;
	bool muted = false;
	bool dirty = false;

	if (hakios_audio_volume(&below, &muted, &gen) && gen != fa.vol_generation) {
		fa.vol_generation = gen;
		fa.vol_below_eighths = below;
		fa.vol_muted = muted;
		if (!fa_voice_audio_active) {
			dirty = true;
		}
	}
	if (fa_voice_route != last_route) {
		last_route = fa_voice_route;
		dirty = true;
	}
	if (dirty && (fa.stream_active || fa_voice_audio_active)) {
		fa_apply_active_volume();
	}
}

/* ---- 7. SM8550 WCD9385 + VA SWRM v2.0.0 + TX Macro + AudioReach CodecDMA microphone (/dev/hakios-mic) ---- */

#define SWRM_COMP_HW_VERSION            0x0000u
#define SWRM_COMP_CFG_ADDR              0x0004u
#define SWRM_LINK_MANAGER_EE            0x0018u
#define SWRM_COMP_PARAMS                0x0100u
#define SWRM_CMD_FIFO_CMD               0x0308u
#define SWRM_CMD_FIFO_CFG_ADDR          0x0314u
#define SWRM_ENUMERATOR_CFG_ADDR        0x0500u
#define SWRM_ENUMERATOR_SLAVE_DEV_ID_1(m) (0x0530u + 8u * (m))
#define SWRM_ENUMERATOR_SLAVE_DEV_ID_2(m) (0x0534u + 8u * (m))
#define SWRM_MCP_FRAME_CTRL_BANK(m)     (0x101cu + 0x40u * (m))
#define SWRM_MCP_CFG_ADDR               0x1048u
#define SWRM_MCP_STATUS                 0x104cu
#define SWRM_MCP_SLV_STATUS             0x1090u
#define SWRM_DP_PORT_CTRL_BANK(n, m)    (0x1124u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_DP_PORT_CTRL_2_BANK(n, m)  (0x1128u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_DP_BLOCK_CTRL_1(n)         (0x112cu + 0x100u * ((n) - 1u))
#define SWRM_DP_PORT_HCTRL_BANK(n, m)   (0x1134u + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_DP_SAMPLECTRL2_BANK(n, m)  (0x113cu + 0x100u * ((n) - 1u) + 0x40u * (m))
#define SWRM_V2_0_INTERRUPT_STATUS      0x5000u
#define SWRM_V2_0_INTERRUPT_CPU_EN      0x5004u
#define SWRM_V2_0_INTERRUPT_CLEAR       0x5008u
#define SWRM_V2_0_CMD_FIFO_WR_CMD       0x5020u
#define SWRM_V2_0_CMD_FIFO_RD_CMD       0x5024u
#define SWRM_V2_0_CMD_FIFO_RD_FIFO      0x5040u
#define SWRM_V2_0_CMD_FIFO_STATUS       0x5050u
#define SWRM_V2_0_CLK_CTRL              0x5060u
#define SWRM_V2_0_LINK_STATUS           0x5064u

#define SWRM_REG_VAL_PACK(data, dev, id, reg) \
	(((uint32_t)(reg) & 0xffffu) | (((uint32_t)(id) & 0xfu) << 16) | (((uint32_t)(dev) & 0xfu) << 20) | (((uint32_t)(data) & 0xffu) << 24))

/* WCD9385 registers (shared silicon with verified hakios.mic.c) */
#define SWRS_SCP_INT_STATUS_MASK_1      0x0041u
#define SWRS_SCP_CONTROL                0x0044u
#define SWRS_SCP_FRAME_CTRL_BANK(m)     (0x0060u + 0x10u * (m))
#define SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(m) (0x00e0u + 0x10u * (m))
#define SWRS_DP_CHANNEL_ENABLE_BANK(n, m)  (0x0120u + 0x100u * (n) + 0x10u * (m))
#define SWRS_DP_SAMPLE_CONTROL_1_BANK(n, m) (0x0122u + 0x100u * (n) + 0x10u * (m))
#define SWRS_DP_SAMPLE_CONTROL_2_BANK(n, m) (0x0123u + 0x100u * (n) + 0x10u * (m))
#define SWRS_DP_OFFSET_CONTROL_1_BANK(n, m) (0x0124u + 0x100u * (n) + 0x10u * (m))
#define SWRS_DP_OFFSET_CONTROL_2_BANK(n, m) (0x0125u + 0x100u * (n) + 0x10u * (m))
#define SWRS_DP_LANE_CONTROL_BANK(n, m)     (0x0128u + 0x100u * (n) + 0x10u * (m))

#define WCD_ANA_BIAS                    0x3001u
#define WCD_ANA_TX_CH1                  0x300eu
#define WCD_ANA_TX_CH2                  0x300fu
#define WCD_ANA_MICB1                   0x3022u
#define WCD_ANA_MICB2                   0x3023u
#define WCD_ANA_MICB3                   0x3025u
#define WCD_ANA_MICB4                   0x3026u
#define WCD_BIAS_VBG_FINE_ADJ           0x3029u
#define WCD_MICB1_TEST_CTL_1            0x306bu
#define WCD_MICB1_TEST_CTL_2            0x306cu
#define WCD_MICB2_TEST_CTL_1            0x306eu
#define WCD_MICB2_TEST_CTL_2            0x306fu
#define WCD_MICB3_TEST_CTL_1            0x3071u
#define WCD_MICB3_TEST_CTL_2            0x3072u
#define WCD_MICB4_TEST_CTL_1            0x3074u
#define WCD_MICB4_TEST_CTL_2            0x3075u
#define WCD_TX_3_4_TEST_BLK_EN2         0x308fu
#define WCD_HPH_REFBUFF_UHQA_CTL        0x30ddu
#define WCD_HPH_SURGE_HPHLR_SURGE_EN    0x30e2u
#define WCD_SLEEP_CTL                   0x3103u
#define WCD_LDORXTX_CONFIG              0x312au
#define WCD_HPH_NEW_INT_RDAC_GAIN_CTL   0x3132u
#define WCD_HPH_NEW_INT_RDAC_HD2_CTL_L  0x3140u
#define WCD_HPH_NEW_INT_RDAC_HD2_CTL_R  0x3141u
#define WCD_TXFE_ICTRL_STG2MAIN_ULP     0x31dfu
#define WCD_TXFE_ICTRL_STG2CASC_ULP     0x31e1u
#define WCD_DIG_CHIP_ID0                0x3401u
#define WCD_SWR_TX_CLK_RATE             0x3405u
#define WCD_CDC_ANA_CLK_CTL             0x3408u
#define WCD_CDC_DIG_CLK_CTL             0x3409u
#define WCD_CDC_TX_ANA_MODE_0_1         0x3410u
#define WCD_CDC_ANA_TX_CLK_CTL          0x3417u
#define WCD_CDC_REQ_CTL                 0x3457u
#define WCD_CDC_DMIC_CTL                0x345bu
#define WCD_INTR_LEVEL_0                0x3474u
#define WCD_EFUSE_REG_30                0x34ceu
#define WCD_TX_REQ_FB_CTL_0             0x34d0u

/* VA / TX Macro register offsets (SM8550 LPASS v2.5, verified from Linux v6.12) */
#define VA_CLK_RST_MCLK_CTL             0x0000u
#define VA_CLK_RST_FS_CNT_CTL           0x0004u
#define VA_CLK_RST_SWR_CTL              0x0008u
#define VA_TOP_CSR_TOP_CFG0             0x0080u
#define VA_TOP_CSR_CORE_ID_0            0x00c0u
#define VA_TOP_CSR_CORE_ID_1            0x00c4u
#define VA_TOP_CSR_SWR_MIC_CTL0         0x00d0u
#define VA_TOP_CSR_SWR_MIC_CTL1         0x00d4u
#define VA_TOP_CSR_SWR_MIC_CTL2         0x00d8u
#define VA_TOP_CSR_SWR_CTRL             0x00dcu

#define TX_CLK_RST_MCLK_CTL             0x0000u
#define TX_CLK_RST_FS_CNT_CTL           0x0004u
#define TX_CLK_RST_SWR_CTL              0x0008u
#define TX_TOP_CSR_SWR_CTRL             0x0088u
#define TX_TOP_CSR_FREQ_MCLK            0x0090u
#define TX_TOP_CSR_SWR_AMIC0_CTL        0x00d0u
#define TX_TOP_CSR_SWR_AMIC1_CTL        0x00d4u
#define TX_ADC_MUX1_CFG0                0x0108u
#define TX_ADC_MUX1_CFG1                0x010cu
#define TX1_PATH_CTL                    0x0480u
#define TX1_PATH_CFG0                   0x0484u
#define TX1_VOL_CTL                     0x048cu
#define TX1_PATH_SEC2                   0x0498u

struct fa_mic_state {
	struct fa_mmio va_macro;
	struct fa_mmio va_swr;
	struct fa_mmio tx_macro;
	struct fa_mmio lpi_tlmm;
	struct fa_mmio lpi_slew;
	struct fa_mmio wcd_rst;

	bool prm_voted;
	bool hw_ready;
	bool graphs_open;
	bool stream_active;
	bool unmuted;
	bool settled;
	uint64_t stream_start_ms;

	uint8_t codec_dev;
	uint8_t wcmd_id;
	uint8_t rcmd_id;
	uint8_t hpf_saved;
	uint32_t wr_fifo_depth;

	/* Ring buffer for /dev/hakios-mic (48 kHz 16-bit mono, matching HakiosAudio.driver "Codec") */
	int16_t *ring;
	volatile uint64_t ring_written;
	uint64_t ring_read;
	bool ring_primed;
	uint64_t ring_skipped;
	uint64_t ring_dry;
	volatile uint32_t darwin_wants;
	bool dev_registered;

	/* AudioReach capture accounting & boot self-test stats */
	uint32_t in_flight;
	uint32_t reads_sent;
	uint32_t reads_done;
	uint32_t read_errors;
	bool capture_stats;
	uint32_t stat_frames;
	uint32_t stat_periods;
	uint32_t stat_peak;
	uint32_t stat_zcr;
	int16_t stat_prev;
	int64_t stat_sum;
	uint64_t stat_squares;
};

static struct fa_mic_state fa_mic;

static int
fa_mic_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	__atomic_store_n(&fa_mic.darwin_wants, 1u, __ATOMIC_RELEASE);
	lck_mtx_lock(&fa_gpr_lock);
	thread_wakeup(&fa.gpr_count);
	lck_mtx_unlock(&fa_gpr_lock);
	return 0;
}

static int
fa_mic_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	__atomic_store_n(&fa_mic.darwin_wants, 0u, __ATOMIC_RELEASE);
	lck_mtx_lock(&fa_gpr_lock);
	thread_wakeup(&fa.gpr_count);
	lck_mtx_unlock(&fa_gpr_lock);
	return 0;
}

static int
fa_mic_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t written = __atomic_load_n(&fa_mic.ring_written, __ATOMIC_ACQUIRE);
	uint64_t avail, want;
	int error = 0;

	if (fa_mic.ring == NULL || uio_resid(uio) < 2) {
		return 0;
	}
	want = (uint64_t)uio_resid(uio) / 2u;
	avail = written - fa_mic.ring_read;
	if (avail > FA_MIC_RING_MOST) {
		fa_mic.ring_skipped += avail - FA_MIC_RING_KEEP;
		fa_mic.ring_read = written - FA_MIC_RING_KEEP;
		avail = FA_MIC_RING_KEEP;
	}
	if (!fa_mic.ring_primed) {
		if (avail < FA_MIC_RING_KEEP) {
			return 0;
		}
		fa_mic.ring_primed = true;
	}
	if (avail < want) {
		fa_mic.ring_dry++;
		fa_mic.ring_primed = false;
	}
	while (want > 0 && avail > 0 && error == 0) {
		uint64_t at = fa_mic.ring_read % FA_MIC_RING_FRAMES;
		uint64_t n = want < avail ? want : avail;
		if (n > FA_MIC_RING_FRAMES - at) {
			n = FA_MIC_RING_FRAMES - at;
		}
		error = uiomove((caddr_t)&fa_mic.ring[at], (int)(n * 2u), uio);
		fa_mic.ring_read += n;
		want -= n;
		avail -= n;
	}
	return error;
}

static const struct cdevsw fa_mic_cdevsw = {
	.d_open = fa_mic_dev_open, .d_close = fa_mic_dev_close, .d_read = fa_mic_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
fa_mic_ring_put(const int16_t *samples, uint32_t count)
{
	if (fa_mic.ring == NULL || count == 0) {
		return;
	}
	uint64_t at = fa_mic.ring_written;
	for (uint32_t i = 0; i < count; i++) {
		fa_mic.ring[(at + i) % FA_MIC_RING_FRAMES] = samples[i];
	}
	__atomic_store_n(&fa_mic.ring_written, at + count, __ATOMIC_RELEASE);
}

/* ---- Q6PRM hardware core & LPASS clock voting ---- */

static bool
fa_prm_vote_hw_core(uint32_t core_id, bool enable)
{
	uint8_t b[GPR_MAX_PACKET];
	struct ar_writer w;
	uint32_t op = enable ? PRM_OP_REQ_HW_RSC : PRM_OP_REL_HW_RSC;

	ar_begin(&w, b, sizeof(b), AR_PRM_IID, ++fa.gpr_token, op);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, AR_PRM_IID, PARAM_PRM_HW_CORE);
	ar_put32(&w, core_id);
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	uint32_t n = ar_finish(&w);
	bool ok = fa_ar_cmd(b, n, op);
	if (!ok) {
		printf("fuxi-mic: PRM hw_core=%u en=%u failed (status=%#x)\n", core_id, (unsigned)enable, fa.last_status);
	}
	return ok;
}

static bool
fa_prm_set_clk(uint32_t clk_id, uint32_t freq_hz)
{
	uint8_t b[GPR_MAX_PACKET];
	struct ar_writer w;
	uint32_t op = (freq_hz != 0) ? PRM_OP_REQ_HW_RSC : PRM_OP_REL_HW_RSC;

	ar_begin(&w, b, sizeof(b), AR_PRM_IID, ++fa.gpr_token, op);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, AR_PRM_IID, PARAM_PRM_AUDIO_HW_CLK);
	ar_put32(&w, 1u); /* num_clk_id */
	ar_put32(&w, clk_id);
	if (freq_hz != 0) {
		ar_put32(&w, freq_hz);
		ar_put32(&w, PRM_CLK_ATTR_COUPLE_NO);
		ar_put32(&w, PRM_CLK_ROOT_DEFAULT);
	}
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	uint32_t n = ar_finish(&w);
	bool ok = fa_ar_cmd(b, n, op);
	if (!ok) {
		printf("fuxi-mic: PRM clk=%#x freq=%u failed (status=%#x)\n", clk_id, freq_hz, fa.last_status);
	}
	return ok;
}

static bool
fa_mic_prm_on(void)
{
	if (fa_mic.prm_voted) {
		return true;
	}
	if (!fa_prm_vote_hw_core(PRM_HW_CORE_LPASS, true) ||
	    !fa_prm_vote_hw_core(PRM_HW_CORE_DCODEC, true)) {
		return false;
	}
	/* 严格按小米 13 真机 DTS (va_core_clk=0x307, tx_core_clk=0x30c, 19.2 MHz) 投票，避免不存在的 0x308/0x30d 导致 ADSP PRM 异常 */
	if (!fa_prm_set_clk(PRM_CLK_VA_CORE_MCLK, PRM_CLK_19P2_MHZ) ||
	    !fa_prm_set_clk(PRM_CLK_TX_CORE_MCLK, PRM_CLK_19P2_MHZ)) {
		return false;
	}
	fa_mic.prm_voted = true;
	printf("fuxi-mic: Q6PRM LPASS+DCODEC cores & VA(0x307)+TX(0x30c) 19.2 MHz clocks voted OK\n");
	return true;
}

static void
fa_mic_prm_off(void)
{
	if (!fa_mic.prm_voted || !fa.wanted || !hakios_adsp_gpr_up()) {
		fa_mic.prm_voted = false;
		return;
	}
	(void)fa_prm_set_clk(PRM_CLK_TX_CORE_MCLK, 0);
	(void)fa_prm_set_clk(PRM_CLK_VA_CORE_MCLK, 0);
	(void)fa_prm_vote_hw_core(PRM_HW_CORE_DCODEC, false);
	(void)fa_prm_vote_hw_core(PRM_HW_CORE_LPASS, false);
	fa_mic.prm_voted = false;
}

/* ---- SWRM v2.0.0 register access (SM8550 VA SoundWire Master) ---- */

static inline void
swr_rmw(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t val)
{
	uint32_t cur = mmio_rd(base, off);
	mmio_wr(base, off, (cur & ~mask) | (val & mask));
}

static bool
fa_swr_wait_wr_avail(void)
{
	uint32_t depth = fa_mic.wr_fifo_depth ? fa_mic.wr_fifo_depth : 16u;
	for (unsigned i = 0; i < 40; i++) {
		uint32_t st = mmio_rd(fa_mic.va_swr.va, SWRM_V2_0_CMD_FIFO_STATUS);
		uint32_t cnt = (st >> 8) & 0x1fu;
		if (cnt < depth) {
			return true;
		}
		sleep_us(500);
	}
	return false;
}

static void
fa_swr_wait_wr_done(void)
{
	for (unsigned i = 0; i < 40; i++) {
		uint32_t st = mmio_rd(fa_mic.va_swr.va, SWRM_V2_0_CMD_FIFO_STATUS);
		if (((st >> 8) & 0x1fu) == 0u) {
			return;
		}
		sleep_us(500);
	}
}

static bool
fa_swr_write(uint8_t dev, uint16_t reg, uint8_t data, bool broadcast)
{
	uint8_t id;
	if (broadcast) {
		id = 0x0fu;
	} else {
		fa_mic.wcmd_id = (fa_mic.wcmd_id < 14u) ? (uint8_t)(fa_mic.wcmd_id + 1u) : 0u;
		id = fa_mic.wcmd_id;
	}
	if (!fa_swr_wait_wr_avail()) {
		return false;
	}
	uint32_t pkt = SWRM_REG_VAL_PACK(data, dev, id, reg);
	mmio_wr(fa_mic.va_swr.va, SWRM_V2_0_CMD_FIFO_WR_CMD, pkt);
	if (broadcast) {
		fa_swr_wait_wr_done();
		sleep_ms(10);
	} else {
		sleep_us(150);
	}
	return true;
}

static bool
fa_swr_read(uint8_t dev, uint16_t reg, uint8_t *out)
{
	fa_mic.rcmd_id = (fa_mic.rcmd_id < 14u) ? (uint8_t)(fa_mic.rcmd_id + 1u) : 0u;
	uint8_t id = fa_mic.rcmd_id;
	uint32_t pkt = SWRM_REG_VAL_PACK(1u, dev, id, reg);

	if (!fa_swr_wait_wr_avail()) {
		return false;
	}
	sleep_us(100);
	mmio_wr(fa_mic.va_swr.va, SWRM_V2_0_CMD_FIFO_RD_CMD, pkt);
	sleep_us(250);

	for (unsigned attempt = 0; attempt < 3; attempt++) {
		bool ready = false;
		for (unsigned i = 0; i < 40; i++) {
			uint32_t st = mmio_rd(fa_mic.va_swr.va, SWRM_V2_0_CMD_FIFO_STATUS);
			if (((st >> 16) & 0x1fu) > 0u) {
				ready = true;
				break;
			}
			sleep_us(500);
		}
		if (ready) {
			uint32_t rd = mmio_rd(fa_mic.va_swr.va, SWRM_V2_0_CMD_FIFO_RD_FIFO);
			uint8_t got_id = (uint8_t)((rd >> 8) & 0x0fu);
			if (got_id == id) {
				if (out != NULL) {
					*out = (uint8_t)(rd & 0xffu);
				}
				return true;
			}
			if (reg == WCD_DIG_CHIP_ID0) {
				printf("fuxi-mic: swr_read reg=%#x expect_id=%u got_id=%u raw=%#x\n", reg, id, got_id, rd);
			}
		} else if (reg == WCD_DIG_CHIP_ID0 && attempt == 0) {
			printf("fuxi-mic: swr_read reg=%#x not ready st=%#x\n", reg,
			    mmio_rd(fa_mic.va_swr.va, SWRM_V2_0_CMD_FIFO_STATUS));
		}
		sleep_us(500);
		mmio_wr(fa_mic.va_swr.va, SWRM_CMD_FIFO_CMD, 1u);
		mmio_wr(fa_mic.va_swr.va, SWRM_V2_0_CMD_FIFO_RD_CMD, pkt);
		sleep_us(250);
	}
	return false;
}

static bool
fa_wcd_put(uint16_t reg, uint8_t val)
{
	return fa_swr_write(fa_mic.codec_dev, reg, val, false);
}

static bool
fa_wcd_bits(uint16_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur = 0;
	if (!fa_swr_read(fa_mic.codec_dev, reg, &cur)) {
		return false;
	}
	if ((cur & mask) == (val & mask)) {
		return true;
	}
	return fa_wcd_put(reg, (uint8_t)((cur & ~mask) | (val & mask)));
}

/* ---- Hardware bring-up: pins + VA/TX Macro + SWRM v2.0.0 + WCD9385 ---- */

static bool
fa_mic_map_mmio(void)
{
	if (fa_mic.va_macro.va != 0) {
		return true;
	}
	if (!fa_mmio_map(FUXI_VA_MACRO_BASE, FUXI_VA_MACRO_SIZE, &fa_mic.va_macro) ||
	    !fa_mmio_map(FUXI_VA_SWR_BASE, FUXI_VA_SWR_SIZE, &fa_mic.va_swr) ||
	    !fa_mmio_map(FUXI_TX_MACRO_BASE, FUXI_TX_MACRO_SIZE, &fa_mic.tx_macro) ||
	    !fa_mmio_map(FUXI_LPI_TLMM_BASE, FUXI_LPI_TLMM_SIZE, &fa_mic.lpi_tlmm) ||
	    !fa_mmio_map(FUXI_LPI_SLEW_BASE, FUXI_LPI_SLEW_SIZE, &fa_mic.lpi_slew) ||
	    !fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)GPIO_WCD_RST * 0x1000ULL, 0x1000ULL, &fa_mic.wcd_rst)) {
		printf("fuxi-mic: MMIO map failed\n");
		return false;
	}
	return true;
}

static void
fa_mic_unmap_mmio(void)
{
	fa_mmio_unmap(&fa_mic.va_macro);
	fa_mmio_unmap(&fa_mic.va_swr);
	fa_mmio_unmap(&fa_mic.tx_macro);
	fa_mmio_unmap(&fa_mic.lpi_tlmm);
	fa_mmio_unmap(&fa_mic.lpi_slew);
	fa_mmio_unmap(&fa_mic.wcd_rst);
}

static bool
fa_mic_hw_up(void)
{
	if (!fa_mic_prm_on()) {
		return false;
	}
	if (!fa_mic_map_mmio()) {
		return false;
	}

	/* 1. Release WCD9385 reset on TLMM gpio108 (low 2 ms -> high 10 ms) */
	mmio_wr(fa_mic.wcd_rst.va, 4u, 0u);
	mmio_wr(fa_mic.wcd_rst.va, 0u, (1u << 9) | (0u << 6) | 1u);
	sleep_ms(2);
	mmio_wr(fa_mic.wcd_rst.va, 4u, 2u);
	sleep_ms(10);

	/* 2. Configure LPI TLMM TX SoundWire pins: gpio0 (CLK, no-pull), gpio1/2/14 (DATA0..2, keeper), func1 */
	static const uint32_t lpi_pins[4] = { 0u, 1u, 2u, 14u };
	for (unsigned i = 0; i < 4; i++) {
		uint32_t off = lpi_pins[i] * 0x1000u;
		uint32_t pull = (i == 0u) ? 0u : 2u;
		/* func=1 (bits 5:2), drive=2mA (bits 8:6 = 0), pull (bits 1:0) */
		mmio_wr(fa_mic.lpi_tlmm.va, off, (1u << 2) | pull);
		mmio_wr(fa_mic.lpi_tlmm.va, off + 4u, 0u);
	}
	/* LPI slew rate register: TX SWR clk/data0..2 slew=1 (bits [7:0] = 0x55) */
	swr_rmw(fa_mic.lpi_slew.va, 0x0u, 0xffu, 0x55u);

	/* 3. Enable VA Macro fsgen broadcast + SWR reset & TX Macro 9.6 MHz MCLK (Linux v6.12 lpass-va/tx-macro.c) */
	swr_rmw(fa_mic.va_macro.va, VA_CLK_RST_MCLK_CTL, 0x1u, 0x1u);
	swr_rmw(fa_mic.va_macro.va, VA_CLK_RST_FS_CNT_CTL, 0x3u, 0x3u);
	swr_rmw(fa_mic.va_macro.va, VA_CLK_RST_FS_CNT_CTL, 0x3u, 0x1u);
	swr_rmw(fa_mic.va_macro.va, VA_TOP_CSR_TOP_CFG0, 0x2u, 0x2u);
	swr_rmw(fa_mic.va_macro.va, VA_CLK_RST_SWR_CTL, 0x2u, 0x2u);
	swr_rmw(fa_mic.va_macro.va, VA_CLK_RST_SWR_CTL, 0x1u, 0x1u);
	swr_rmw(fa_mic.va_macro.va, VA_CLK_RST_SWR_CTL, 0x2u, 0x0u);
	uint32_t va_id0 = mmio_rd(fa_mic.va_macro.va, VA_TOP_CSR_CORE_ID_0) & 0xffu;
	uint32_t va_id1 = mmio_rd(fa_mic.va_macro.va, VA_TOP_CSR_CORE_ID_1) & 0xffu;
	swr_rmw(fa_mic.va_macro.va, VA_TOP_CSR_SWR_MIC_CTL0, 0xeeu, 0xccu);
	swr_rmw(fa_mic.va_macro.va, VA_TOP_CSR_SWR_MIC_CTL1, 0xeeu, 0xccu);
	swr_rmw(fa_mic.va_macro.va, VA_TOP_CSR_SWR_MIC_CTL2, 0xeeu, 0xccu);

	swr_rmw(fa_mic.tx_macro.va, TX_TOP_CSR_FREQ_MCLK, 0x1u, 0x1u);
	swr_rmw(fa_mic.tx_macro.va, TX_CLK_RST_MCLK_CTL, 0x1u, 0x1u);
	swr_rmw(fa_mic.tx_macro.va, TX_CLK_RST_FS_CNT_CTL, 0x1u, 0x1u);
	/* SM8550 (lpass_ver_11) 必需：复位并使能 TX Macro 侧 SoundWire 输入时钟 (linux lpass-tx-macro.c L2345) */
	swr_rmw(fa_mic.tx_macro.va, TX_CLK_RST_SWR_CTL, 0x2u, 0x2u);
	swr_rmw(fa_mic.tx_macro.va, TX_CLK_RST_SWR_CTL, 0x1u, 0x1u);
	swr_rmw(fa_mic.tx_macro.va, TX_CLK_RST_SWR_CTL, 0x2u, 0x0u);
	swr_rmw(fa_mic.tx_macro.va, TX_TOP_CSR_SWR_CTRL, 0x1u, 0x1u);
	mmio_wr(fa_mic.tx_macro.va, TX_TOP_CSR_SWR_AMIC0_CTL, 0u);
	mmio_wr(fa_mic.tx_macro.va, TX_TOP_CSR_SWR_AMIC1_CTL, 0u);

	/* 4. Initialize VA SoundWire Master v2.0.0 (qcom-swr.c L833-903) */
	uint32_t swr_ver = mmio_rd(fa_mic.va_swr.va, SWRM_COMP_HW_VERSION);
	printf("fuxi-mic: VA core_id=%02x:%02x SWRM ver=%#x\n", va_id0, va_id1, swr_ver);

	/* Frame bank 0: 50 rows (idx 1) x 16 cols (idx 7) -> (1<<3)|7 = 0x0f */
	mmio_wr(fa_mic.va_swr.va, SWRM_MCP_FRAME_CTRL_BANK(0), (1u << 3) | 7u);
	mmio_wr(fa_mic.va_swr.va, SWRM_ENUMERATOR_CFG_ADDR, 1u);
	swr_rmw(fa_mic.va_swr.va, SWRM_MCP_CFG_ADDR, 0x1fu << 17, 0x1fu << 17);
	mmio_wr(fa_mic.va_swr.va, SWRM_LINK_MANAGER_EE, 1u); /* CPU EE */
	mmio_wr(fa_mic.va_swr.va, SWRM_V2_0_CLK_CTRL, 1u);   /* CLK_START */
	mmio_wr(fa_mic.va_swr.va, SWRM_CMD_FIFO_CFG_ADDR, (1u << 31) | 7u);
	mmio_wr(fa_mic.va_swr.va, SWRM_COMP_CFG_ADDR, 1u);
	mmio_wr(fa_mic.va_swr.va, SWRM_COMP_CFG_ADDR, 2u);
	mmio_wr(fa_mic.va_swr.va, SWRM_V2_0_INTERRUPT_CLEAR, 0xffffffffu);
	mmio_wr(fa_mic.va_swr.va, SWRM_V2_0_INTERRUPT_CPU_EN, 0x1ffffu);
	mmio_wr(fa_mic.va_swr.va, SWRM_COMP_CFG_ADDR, 3u);

	uint32_t link_st = 0;
	for (unsigned i = 0; i < 100; i++) {
		link_st = mmio_rd(fa_mic.va_swr.va, SWRM_V2_0_LINK_STATUS);
		if (link_st & 1u) {
			break;
		}
		sleep_ms(1);
	}
	uint32_t comp_params = mmio_rd(fa_mic.va_swr.va, SWRM_COMP_PARAMS);
	fa_mic.wr_fifo_depth = (comp_params >> 10) & 0x1fu;
	if (fa_mic.wr_fifo_depth == 0) {
		fa_mic.wr_fifo_depth = 16u;
	}
	printf("fuxi-mic: SWRM link_st=%#x comp_params=%#x wr_fifo=%u\n", link_st, comp_params, fa_mic.wr_fifo_depth);

	/* 5. Wait for SoundWire auto-enumeration and locate WCD9385 TX slave (d=1..11, matches Linux qcom.c L597) */
	fa_mic.codec_dev = 0;
	uint32_t slv_st = 0;
	for (unsigned waited = 0; waited < 200 && fa_mic.codec_dev == 0; waited++) {
		slv_st = mmio_rd(fa_mic.va_swr.va, SWRM_MCP_SLV_STATUS);
		for (uint8_t d = 1; d <= 11; d++) {
			uint32_t st = (slv_st >> (2u * d)) & 0x3u;
			if (st == 0u) {
				continue;
			}
			uint32_t id1 = mmio_rd(fa_mic.va_swr.va, SWRM_ENUMERATOR_SLAVE_DEV_ID_1(d));
			uint32_t id2 = mmio_rd(fa_mic.va_swr.va, SWRM_ENUMERATOR_SLAVE_DEV_ID_2(d));
			if (id1 != 0 || (id2 & 0xffffu) != 0) {
				printf("fuxi-mic: SWRM dev=%u st=%u id=%04x:%08x (slv_st=%#x after %ums)\n",
				    d, st, id2 & 0xffffu, id1, slv_st, waited);
				if ((id2 & 0xffffu) == 0x000du && id1 == 0x01170223u) {
					fa_mic.codec_dev = d;
					break;
				}
				if (fa_mic.codec_dev == 0) {
					fa_mic.codec_dev = d;
				}
			}
		}
		if (fa_mic.codec_dev == 0) {
			sleep_ms(1);
		}
	}
	if (fa_mic.codec_dev == 0) {
		printf("fuxi-mic: no SoundWire slave enumerated on VA SWRM (slv_st=%#x)\n", slv_st);
		return false;
	}

	/* Broadcast SCP_INT_STATUS_MASK_1 = 0x04 and read WCD9385 SCP_DEV_ID + chip ID */
	(void)fa_swr_write(0x0fu, SWRS_SCP_INT_STATUS_MASK_1, 0x04u, true);
	uint8_t scpid[6] = { 0 };
	for (unsigned i = 0; i < 6; i++) {
		(void)fa_swr_read(fa_mic.codec_dev, (uint16_t)(0x0050u + i), &scpid[i]);
	}
	uint8_t cid[4] = { 0, 0, 0, 0 };
	for (unsigned i = 0; i < 4; i++) {
		(void)fa_swr_read(fa_mic.codec_dev, (uint16_t)(WCD_DIG_CHIP_ID0 + i), &cid[i]);
	}
	printf("fuxi-mic: WCD9385 dev=%u scp_id=%02x%02x%02x%02x%02x%02x chip_id=%02x %02x %02x %02x\n",
	    fa_mic.codec_dev, scpid[0], scpid[1], scpid[2], scpid[3], scpid[4], scpid[5],
	    cid[0], cid[1], cid[2], cid[3]);

	/* 6. WCD9385 codec init + MICBIAS1 (2.75V) + ADC1 enable */
	const uint8_t vout = (2750u - 1000u) / 50u;
	uint8_t efuse = 0;
	if (!fa_wcd_put(WCD_INTR_LEVEL_0, 0u) || !fa_wcd_put(WCD_INTR_LEVEL_0 + 1u, 0u) ||
	    !fa_wcd_put(WCD_INTR_LEVEL_0 + 2u, 0u) ||
	    !fa_wcd_bits(WCD_ANA_MICB1, 0x3fu, vout) || !fa_wcd_bits(WCD_ANA_MICB2, 0x3fu, vout) ||
	    !fa_wcd_bits(WCD_ANA_MICB3, 0x3fu, vout) || !fa_wcd_bits(WCD_ANA_MICB4, 0x3fu, vout) ||
	    !fa_wcd_bits(WCD_SLEEP_CTL, 0x0eu, 0x0eu) || !fa_wcd_bits(WCD_SLEEP_CTL, 0x80u, 0x80u)) {
		printf("fuxi-mic: WCD9385 init stage 1 failed\n");
		return false;
	}
	sleep_ms(1);
	if (!fa_wcd_bits(WCD_SLEEP_CTL, 0x40u, 0x40u)) {
		return false;
	}
	sleep_ms(1);
	if (!fa_wcd_bits(WCD_LDORXTX_CONFIG, 0x10u, 0x00u) || !fa_wcd_bits(WCD_BIAS_VBG_FINE_ADJ, 0xf0u, 0x80u) ||
	    !fa_wcd_bits(WCD_ANA_BIAS, 0x80u, 0x80u) || !fa_wcd_bits(WCD_ANA_BIAS, 0x40u, 0x40u)) {
		return false;
	}
	sleep_ms(10);
	if (!fa_wcd_bits(WCD_ANA_BIAS, 0x40u, 0x00u) || !fa_wcd_bits(WCD_HPH_NEW_INT_RDAC_GAIN_CTL, 0xf0u, 0x00u) ||
	    !fa_wcd_bits(WCD_HPH_NEW_INT_RDAC_HD2_CTL_L, 0x1fu, 0x15u) ||
	    !fa_wcd_bits(WCD_HPH_NEW_INT_RDAC_HD2_CTL_R, 0x1fu, 0x15u) ||
	    !fa_wcd_bits(WCD_HPH_REFBUFF_UHQA_CTL, 0xc0u, 0x80u) || !fa_wcd_bits(WCD_CDC_DMIC_CTL, 0x02u, 0x02u) ||
	    !fa_wcd_bits(WCD_TXFE_ICTRL_STG2CASC_ULP, 0xffu, 0x14u) ||
	    !fa_wcd_bits(WCD_TXFE_ICTRL_STG2MAIN_ULP, 0x1fu, 0x08u) ||
	    !fa_wcd_bits(WCD_TX_REQ_FB_CTL_0, 0xffu, 0x55u) || !fa_wcd_bits(WCD_TX_REQ_FB_CTL_0 + 1u, 0xffu, 0x44u) ||
	    !fa_wcd_bits(WCD_TX_REQ_FB_CTL_0 + 2u, 0xffu, 0x11u) ||
	    !fa_wcd_bits(WCD_TX_REQ_FB_CTL_0 + 3u, 0xffu, 0x00u) ||
	    !fa_wcd_bits(WCD_TX_REQ_FB_CTL_0 + 4u, 0xffu, 0x00u) ||
	    !fa_wcd_bits(WCD_MICB1_TEST_CTL_1, 0xe0u, 0xe0u) || !fa_wcd_bits(WCD_MICB2_TEST_CTL_1, 0xe0u, 0xe0u) ||
	    !fa_wcd_bits(WCD_MICB3_TEST_CTL_1, 0xe0u, 0xe0u) || !fa_wcd_bits(WCD_MICB4_TEST_CTL_1, 0xe0u, 0xe0u) ||
	    !fa_wcd_bits(WCD_TX_3_4_TEST_BLK_EN2, 0x01u, 0x00u) ||
	    !fa_swr_read(fa_mic.codec_dev, WCD_EFUSE_REG_30, &efuse) ||
	    !fa_wcd_bits(WCD_SLEEP_CTL, 0x0eu, (uint8_t)((efuse & 0x07u) << 1)) ||
	    !fa_wcd_bits(WCD_HPH_SURGE_HPHLR_SURGE_EN, 0xc0u, 0x00u)) {
		printf("fuxi-mic: WCD9385 init stage 2 failed\n");
		return false;
	}
	/* Enable MICBIAS1 + ADC1 (low power mode, gain=6) */
	if (!fa_wcd_bits(WCD_CDC_DIG_CLK_CTL, 0xf0u, 0xf0u) || !fa_wcd_bits(WCD_CDC_ANA_CLK_CTL, 0x10u, 0x10u) ||
	    !fa_wcd_bits(WCD_CDC_ANA_TX_CLK_CTL, 0x01u, 0x01u) ||
	    !fa_wcd_bits(WCD_MICB1_TEST_CTL_2, 0x01u, 0x01u) || !fa_wcd_bits(WCD_MICB2_TEST_CTL_2, 0x01u, 0x01u) ||
	    !fa_wcd_bits(WCD_MICB3_TEST_CTL_2, 0x01u, 0x01u) || !fa_wcd_bits(WCD_MICB4_TEST_CTL_2, 0x01u, 0x01u) ||
	    !fa_wcd_bits(WCD_ANA_MICB1, 0xc0u, 0x40u) ||
	    !fa_wcd_bits(WCD_ANA_TX_CH1, 0x1fu, 6u) ||
	    !fa_wcd_bits(WCD_CDC_ANA_CLK_CTL, 0x08u, 0x08u) || !fa_wcd_bits(WCD_CDC_ANA_CLK_CTL, 0x10u, 0x10u) ||
	    !fa_wcd_bits(WCD_CDC_REQ_CTL, 0x02u, 0x02u) || !fa_wcd_bits(WCD_CDC_REQ_CTL, 0x01u, 0x00u) ||
	    !fa_wcd_bits(WCD_ANA_TX_CH2, 0x40u, 0x40u) || !fa_wcd_bits(WCD_CDC_TX_ANA_MODE_0_1, 0x0fu, 0x05u) ||
	    !fa_wcd_bits(WCD_CDC_DIG_CLK_CTL, 0x10u, 0x10u) || !fa_wcd_bits(WCD_ANA_TX_CH2, 0x40u, 0x00u)) {
		printf("fuxi-mic: WCD9385 ADC1 enable failed\n");
		return false;
	}

	/* 7. 小米 13 (fuxi) r289 真机实测锁定最优参数:
	 *    ADC1 (MICBIAS1) -> WCD9385 DP1 (div2=1, wcd_si=3, lane=1) -> VA SWRM Port 2 (swrm_si=7, lane=1, ssp=5) -> TX_MACRO DEC1 SWR_MIC0 (0x01) */
	uint32_t blk1_pre = mmio_rd(fa_mic.va_swr.va, SWRM_DP_BLOCK_CTRL_1(1u));
	uint32_t blk2_pre = mmio_rd(fa_mic.va_swr.va, SWRM_DP_BLOCK_CTRL_1(2u));
	uint32_t va_swr_ctl_pre = mmio_rd(fa_mic.va_macro.va, VA_TOP_CSR_SWR_CTRL);
	uint8_t scp_ctl = 0;
	(void)fa_swr_read(fa_mic.codec_dev, SWRS_SCP_CONTROL, &scp_ctl);
	uint8_t next_bank = (mmio_rd(fa_mic.va_swr.va, SWRM_MCP_STATUS) & 1u) ? 0u : 1u;
	(void)fa_wcd_bits(WCD_SWR_TX_CLK_RATE, next_bank ? 0xf0u : 0x0fu, 0u); /* 9.6 MHz */
	for (unsigned pass = 0; pass < 2; pass++) {
		uint8_t bk = (pass == 0) ? next_bank : (uint8_t)(next_bank ^ 1u);
		if (pass == 0) {
			(void)fa_swr_write(0x0fu, SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(bk), 0x01u, false);
		}
		(void)fa_wcd_put(SWRS_DP_CHANNEL_ENABLE_BANK(0, bk), 0x01u);
		(void)fa_wcd_put(SWRS_DP_SAMPLE_CONTROL_1_BANK(0, bk), 3u);
		(void)fa_wcd_put(SWRS_DP_SAMPLE_CONTROL_2_BANK(0, bk), 0u);
		(void)fa_wcd_put(SWRS_DP_OFFSET_CONTROL_1_BANK(0, bk), 0u);
		(void)fa_wcd_put(SWRS_DP_OFFSET_CONTROL_2_BANK(0, bk), 0u);
		(void)fa_wcd_put(SWRS_DP_LANE_CONTROL_BANK(0, bk), 1u);
		/* VA SWRM Port 2: 9.6 MHz LP PDM (swrm_si=7, lane=1, ssp_period=5) */
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_PORT_CTRL_BANK(1u, bk), 0u);
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_PORT_CTRL_BANK(2u, bk), (0x01u << 24) | 7u);
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_SAMPLECTRL2_BANK(2u, bk), 0u);
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_PORT_CTRL_2_BANK(2u, bk), 1u);
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_PORT_HCTRL_BANK(2u, bk), 0xf0u);
		if (pass == 0) {
			uint32_t fctl = mmio_rd(fa_mic.va_swr.va, SWRM_MCP_FRAME_CTRL_BANK(bk));
			fctl = (fctl & ~0xff07ffu) | (1u << 3) | 7u | (5u << 16);
			mmio_wr(fa_mic.va_swr.va, SWRM_MCP_FRAME_CTRL_BANK(bk), fctl);
			(void)fa_swr_write(0x0fu, SWRS_SCP_FRAME_CTRL_BANK(bk), (1u << 3) | 7u, true);
			(void)fa_wcd_bits(WCD_SWR_TX_CLK_RATE, next_bank ? 0x0fu : 0xf0u, 0u);
		}
	}
	uint8_t cur_bank = (uint8_t)(mmio_rd(fa_mic.va_swr.va, SWRM_MCP_STATUS) & 1u);
	uint8_t micb1_rb = 0, ch1_rb = 0, ch2_rb = 0, dp_ch_rb = 0, dp_si_rb = 0, dp_ln_rb = 0;
	uint8_t dp_int_rb = 0, dp_ctl_rb = 0, ana_clk_rb = 0, dig_clk_rb = 0, tx_mode_rb = 0, req_rb = 0;
	(void)fa_swr_read(fa_mic.codec_dev, WCD_ANA_MICB1, &micb1_rb);
	(void)fa_swr_read(fa_mic.codec_dev, WCD_ANA_TX_CH1, &ch1_rb);
	(void)fa_swr_read(fa_mic.codec_dev, WCD_ANA_TX_CH2, &ch2_rb);
	(void)fa_swr_read(fa_mic.codec_dev, SWRS_DP_CHANNEL_ENABLE_BANK(0, cur_bank), &dp_ch_rb);
	(void)fa_swr_read(fa_mic.codec_dev, SWRS_DP_SAMPLE_CONTROL_1_BANK(0, cur_bank), &dp_si_rb);
	(void)fa_swr_read(fa_mic.codec_dev, SWRS_DP_LANE_CONTROL_BANK(0, cur_bank), &dp_ln_rb);
	(void)fa_swr_read(fa_mic.codec_dev, 0x0100u, &dp_int_rb);
	(void)fa_swr_read(fa_mic.codec_dev, 0x0102u, &dp_ctl_rb);
	(void)fa_swr_read(fa_mic.codec_dev, WCD_CDC_ANA_CLK_CTL, &ana_clk_rb);
	(void)fa_swr_read(fa_mic.codec_dev, WCD_CDC_DIG_CLK_CTL, &dig_clk_rb);
	(void)fa_swr_read(fa_mic.codec_dev, WCD_CDC_TX_ANA_MODE_0_1, &tx_mode_rb);
	(void)fa_swr_read(fa_mic.codec_dev, WCD_CDC_REQ_CTL, &req_rb);
	printf("fuxi-mic: WCD9385 ready (ef=%#x micb1=%#x ch1=%#x ch2=%#x dp1=%#x/%u/l%u bk=%u/%u blk=%#x/%#x va_swr=%#x)\n",
	    efuse, micb1_rb, ch1_rb, ch2_rb, dp_ch_rb, dp_si_rb, dp_ln_rb, cur_bank, next_bank,
	    blk1_pre, blk2_pre, va_swr_ctl_pre);
	printf("fuxi-mic: WCD9385 ctl (scp=%#x dp_int=%#x dp_ctl=%#x aclk=%#x dclk=%#x mode=%#x req=%#x f0=%#x f1=%#x)\n",
	    scp_ctl, dp_int_rb, dp_ctl_rb, ana_clk_rb, dig_clk_rb, tx_mode_rb, req_rb,
	    mmio_rd(fa_mic.va_swr.va, SWRM_MCP_FRAME_CTRL_BANK(0)),
	    mmio_rd(fa_mic.va_swr.va, SWRM_MCP_FRAME_CTRL_BANK(1)));

	/* 8. Configure TX Macro DEC1 <- SWR_MIC0 (0x01, r289 实测锁定对应 VA SWRM Port 2 Ch1) */
	swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CFG0, 0x80u, 0x00u);      /* analog mic */
	swr_rmw(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG0, 0x0fu, 0x01u);   /* SWR_MIC0 (VA SWRM Port 2 Ch1) */
	swr_rmw(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG1, 0x03u, 0x01u);   /* SWR_MIC */
	swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x0fu, 0x04u);       /* 48 kHz */
	swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CFG0, 0x06u, 0x00u);      /* mode 0 */
	swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x10u, 0x10u);       /* PGA muted during settle */
	swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x20u, 0x20u);       /* DEC1 clock on */
	uint32_t cfg0 = mmio_rd(fa_mic.tx_macro.va, TX1_PATH_CFG0);
	fa_mic.hpf_saved = (uint8_t)((cfg0 >> 5) & 0x3u);
	if (fa_mic.hpf_saved != 2u) {
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CFG0, 0x60u, 2u << 5);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_SEC2, 0x03u, 0x02u);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_SEC2, 0x03u, 0x01u);
		sleep_ms(6);
	}
	/* 0 dB 数字增益 (0x00 = ODM 默认 84)，避免环境音削波 */
	mmio_wr(fa_mic.tx_macro.va, TX1_VOL_CTL, 0x00u);
	printf("fuxi-mic: TX_MACRO DEC1 mux0=%#x mux1=%#x ctl=%#x cfg0=%#x sec2=%#x swr_ctl=%#x vol=%#x\n",
	    mmio_rd(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG0),
	    mmio_rd(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG1),
	    mmio_rd(fa_mic.tx_macro.va, TX1_PATH_CTL),
	    mmio_rd(fa_mic.tx_macro.va, TX1_PATH_CFG0),
	    mmio_rd(fa_mic.tx_macro.va, TX1_PATH_SEC2),
	    mmio_rd(fa_mic.tx_macro.va, TX_CLK_RST_SWR_CTL),
	    mmio_rd(fa_mic.tx_macro.va, TX1_VOL_CTL));
	fa_mic.hw_ready = true;
	return true;
}

static void
fa_mic_hw_down(void)
{
	if (!hakios_k57_audio_should_touch_mic_mmio(fa_mic.hw_ready, fa_mic.prm_voted)) {
		fa_mic.hw_ready = false;
		return;
	}
	if (fa_k57_idle_sleep_en != 0u) {
		if (fa_mic.va_swr.va != 0 && ml_get_interrupts_enabled()) {
			(void)fa_wcd_bits(WCD_ANA_MICB1, 0xc0u, 0x00u);
			mmio_wr(fa_mic.va_swr.va, SWRM_V2_0_CLK_CTRL, 0u);
		}
		if (fa_mic.tx_macro.va != 0) {
			swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x30u, 0x10u);
			swr_rmw(fa_mic.tx_macro.va, TX_CLK_RST_SWR_CTL, 0x1u, 0x0u);
			swr_rmw(fa_mic.tx_macro.va, TX_CLK_RST_MCLK_CTL, 0x1u, 0x0u);
		}
		if (fa_mic.va_macro.va != 0) {
			swr_rmw(fa_mic.va_macro.va, VA_CLK_RST_SWR_CTL, 0x1u, 0x0u);
			swr_rmw(fa_mic.va_macro.va, VA_CLK_RST_MCLK_CTL, 0x1u, 0x0u);
		}
	} else if (fa_mic.tx_macro.va != 0) {
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x30u, 0x10u);
	}
	fa_mic.hw_ready = false;
}

/* ---- AudioReach capture graph: CODEC_DMA_SRC -> PCM_CNV -> PCM_ENC -> RD_SHMEM ---- */

static void
ar_put_pcm_out_mono(struct ar_writer *w, uint32_t iid, uint32_t interleaving)
{
	uint32_t at = ar_param_begin(w, iid, PARAM_PCM_OUTPUT);
	ar_put32(w, 1u);
	ar_put32(w, MEDIA_PCM);
	ar_put32(w, (16u + 1u + 3u) & ~3u);
	ar_put16(w, 16u);
	ar_put16(w, 1u);
	ar_put16(w, 16u);
	ar_put16(w, 15u);
	ar_put16(w, 1u);
	ar_put16(w, interleaving);
	ar_put16(w, 0u);
	ar_put16(w, 1u); /* mono */
	ar_put8(w, 1u);  /* FL / C */
	ar_param_end(w, at);
}

static uint32_t
ar_build_config_mic_be(uint8_t *out, uint32_t cap, uint32_t token)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);

	uint32_t at = ar_param_begin(&w, AR_IID_MIC_DMA, PARAM_CODEC_DMA_INTF);
	ar_put32(&w, LPAIF_CODEC_RXTX);
	ar_put32(&w, CODEC_DMA_IDX_TX3);
	ar_put32(&w, 1u << 1); /* DEC1 */
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_IID_MIC_DMA, PARAM_HW_EP_MF);
	ar_put32(&w, FA_RATE);
	ar_put16(&w, 16u);
	ar_put16(&w, 1u); /* mono */
	ar_put32(&w, 1u);
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_IID_MIC_DMA, PARAM_FRAME_SIZE_FACTOR);
	ar_put32(&w, 1u);
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_IID_MIC_DMA, PARAM_HW_EP_POWER_MODE);
	ar_put32(&w, 0u);
	ar_param_end(&w, at);

	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static uint32_t
ar_build_config_mic_fe(uint8_t *out, uint32_t cap, uint32_t token)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	ar_put_pcm_out_mono(&w, AR_IID_MIC_CNV, DEINTERLEAVED_UNPACKED);
	ar_put_pcm_out_mono(&w, AR_IID_MIC_ENC, INTERLEAVED);
	uint32_t at = ar_param_begin(&w, AR_IID_MIC_SHMEM, PARAM_RD_SHMEM_CFG);
	ar_put32(&w, 1u); /* num_frames_per_buffer */
	ar_put32(&w, 0u); /* metadata_control_flags */
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static uint32_t
ar_build_read(uint8_t *out, uint32_t cap, uint32_t token, uint64_t addr, uint32_t handle, uint32_t bytes)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_IID_MIC_SHMEM, token, AR_OP_READ);
	ar_put32(&w, (uint32_t)addr);
	ar_put32(&w, (uint32_t)(addr >> 32));
	ar_put32(&w, handle);
	ar_put32(&w, bytes);
	ar_put32(&w, 0u); ar_put32(&w, 0u); ar_put32(&w, 0u); ar_put32(&w, 0u);
	return ar_finish(&w);
}

static bool
fa_mic_open_graphs(void)
{
	if (fa_mic.graphs_open) {
		return true;
	}
	static const struct ar_mod_desc be_mods[] = {
		{ AR_MOD_CODEC_DMA_SRC, AR_IID_MIC_DMA, 0, 1 },
	};
	static const struct ar_mod_desc fe_mods[] = {
		{ AR_MOD_PCM_CNV,  AR_IID_MIC_CNV,   1, 1 },
		{ AR_MOD_PCM_ENC,  AR_IID_MIC_ENC,   1, 1 },
		{ AR_MOD_RD_SHMEM, AR_IID_MIC_SHMEM, 1, 0 },
	};
	static const struct ar_link_desc fe_links[] = {
		{ AR_IID_MIC_DMA, AR_IID_MIC_CNV },
		{ AR_IID_MIC_CNV, AR_IID_MIC_ENC },
		{ AR_IID_MIC_ENC, AR_IID_MIC_SHMEM },
	};
	uint8_t b[GPR_MAX_PACKET];
	uint32_t n;

	n = ar_build_graph_open_ex(b, sizeof(b), ++fa.gpr_token, AR_SG_MIC_BE, DIR_TX, SCENARIO_RECORD, be_mods, 1, NULL, 0);
	if (!fa_ar_cmd(b, n, AR_OP_GRAPH_OPEN)) {
		printf("fuxi-mic: open BE graph failed (status=%#x)\n", fa.last_status);
		return false;
	}
	n = ar_build_config_mic_be(b, sizeof(b), ++fa.gpr_token);
	if (!fa_ar_cmd(b, n, AR_OP_SET_CFG)) {
		printf("fuxi-mic: config BE graph failed (status=%#x)\n", fa.last_status);
		return false;
	}
	n = ar_build_graph_open_ex(b, sizeof(b), ++fa.gpr_token, AR_SG_MIC_FE, DIR_TX, SCENARIO_RECORD, fe_mods, 3, fe_links, 3);
	if (!fa_ar_cmd(b, n, AR_OP_GRAPH_OPEN)) {
		printf("fuxi-mic: open FE graph failed (status=%#x)\n", fa.last_status);
		return false;
	}
	n = ar_build_config_mic_fe(b, sizeof(b), ++fa.gpr_token);
	if (!fa_ar_cmd(b, n, AR_OP_SET_CFG)) {
		printf("fuxi-mic: config FE graph failed (status=%#x)\n", fa.last_status);
		return false;
	}
	fa_mic.graphs_open = true;
	printf("fuxi-mic: AudioReach capture graphs open (CODEC_DMA_TX3 -> RD_SHMEM)\n");
	return true;
}

static bool
fa_mic_graphs_op(uint32_t opcode)
{
	uint8_t b[GPR_MAX_PACKET];
	uint32_t first = (opcode == AR_OP_GRAPH_STOP || opcode == AR_OP_GRAPH_CLOSE) ? AR_SG_MIC_FE : AR_SG_MIC_BE;
	uint32_t second = (first == AR_SG_MIC_FE) ? AR_SG_MIC_BE : AR_SG_MIC_FE;
	bool ok1 = fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, opcode, first), opcode);
	bool ok2 = fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, opcode, second), opcode);
	return ok1 && ok2;
}

static bool
fa_mic_submit_read(uint32_t slot)
{
	uint8_t b[GPR_MAX_PACKET];
	uint32_t off = FA_MIC_DMA_BASE_OFF + (slot % FA_MIC_DMA_SLOTS) * FA_MIC_DMA_SLOT_STRIDE;
	uint8_t *dst = fa.dma_va + off;

	bzero(dst, FA_MIC_PERIOD_BYTES);
	dcache_clean(dst, FA_MIC_PERIOD_BYTES);
	uint32_t n = ar_build_read(b, sizeof(b), ++fa.gpr_token, fa.dsp_addr + off, fa.mem_handle, FA_MIC_PERIOD_BYTES);
	if (!fa_gpr_send(b, n)) {
		return false;
	}
	fa_mic.reads_sent++;
	fa_mic.in_flight++;
	return true;
}

static void
fa_mic_on_read_done(const struct ar_answer *a)
{
	if (fa_mic.in_flight > 0) {
		fa_mic.in_flight--;
	}
	fa_mic.reads_done++;
	if (a->status != 0) {
		fa_mic.read_errors++;
	} else if (fa.dma_va != NULL) {
		uint32_t base_lsw = (uint32_t)(fa.dsp_addr + FA_MIC_DMA_BASE_OFF);
		uint32_t rel = a->addr_lsw - base_lsw;
		uint32_t slot = (rel < FA_MIC_DMA_SLOTS * FA_MIC_DMA_SLOT_STRIDE)
		    ? (rel / FA_MIC_DMA_SLOT_STRIDE)
		    : ((fa_mic.reads_done - 1u) % FA_MIC_DMA_SLOTS);
		uint8_t *buf = fa.dma_va + FA_MIC_DMA_BASE_OFF + slot * FA_MIC_DMA_SLOT_STRIDE;
		uint32_t got_bytes = a->data_size;
		if (got_bytes > FA_MIC_PERIOD_BYTES) {
			got_bytes = FA_MIC_PERIOD_BYTES;
		}
		if (fa_mic.reads_done <= 2u) {
			printf("fuxi-mic: read_done#%u status=%#x addr_lsw=%#x base=%#x slot=%u size=%u\n",
			    fa_mic.reads_done, a->status, a->addr_lsw, base_lsw, slot, a->data_size);
		}
		if (got_bytes >= 2u) {
			dcache_inval(buf, got_bytes);
			uint32_t got_frames = got_bytes / 2u;
			const int16_t *samples = (const int16_t *)buf;
			fa_mic_ring_put(samples, got_frames);
			if (fa_mic.capture_stats && fa_mic.settled) {
				if ((fa_mic.stat_periods == 5u || fa_mic.stat_periods == 200u || fa_mic.stat_periods == 500u) && got_frames >= 8u) {
					printf("fuxi-mic: pcm p#%u sample[0..7]=%d %d %d %d %d %d %d %d\n",
					    fa_mic.stat_periods,
					    samples[0], samples[1], samples[2], samples[3],
					    samples[4], samples[5], samples[6], samples[7]);
				}
				for (uint32_t i = 0; i < got_frames; i++) {
					int32_t v = samples[i];
					uint32_t av = (uint32_t)(v < 0 ? -v : v);
					if ((fa_mic.stat_prev < 0 && v > 0) || (fa_mic.stat_prev > 0 && v < 0)) {
						fa_mic.stat_zcr++;
					}
					fa_mic.stat_prev = (int16_t)v;
					fa_mic.stat_sum += v;
					fa_mic.stat_squares += (uint64_t)((int64_t)v * v);
					if (av > fa_mic.stat_peak) {
						fa_mic.stat_peak = av;
					}
				}
				fa_mic.stat_frames += got_frames;
				fa_mic.stat_periods++;
			}
		}
		if (fa_mic.stream_active && fa.wanted) {
			(void)fa_mic_submit_read(slot);
		}
	}
}

static void
fa_mic_tick_settle(void)
{
	/* 通话期间严禁媒体录音路径触碰 TX1_PATH_CTL / TX1_PATH_CFG0 / HPF 寄存器 */
	if (fa_voice_audio_active || __atomic_load_n(&fa_voice_want, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (!fa_mic.stream_active || fa_mic.tx_macro.va == 0) {
		return;
	}
	uint64_t elapsed = now_ms() - fa_mic.stream_start_ms;
	if (!fa_mic.unmuted && elapsed >= 200u) {
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x10u, 0x00u);
		fa_mic.unmuted = true;
	}
	if (!fa_mic.settled && elapsed >= 300u) {
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CFG0, 0x60u, (uint32_t)fa_mic.hpf_saved << 5);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_SEC2, 0x03u, 0x02u);
		sleep_us(25);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_SEC2, 0x03u, 0x01u);
		fa_mic.settled = true;
	}
}

static bool
fa_mic_start_stream(bool collect_stats)
{
	/* 通话期间严禁媒体侧重开或抢占麦克风硬件端点 */
	if (fa_voice_audio_active || __atomic_load_n(&fa_voice_want, __ATOMIC_ACQUIRE)) {
		return false;
	}
	if (fa_mic.stream_active) {
		return true;
	}
	if (!fa_mic.hw_ready && !fa_mic_hw_up()) {
		return false;
	}
	if (!fa_mic.graphs_open && !fa_mic_open_graphs()) {
		return false;
	}
	if (!fa_mic_graphs_op(AR_OP_GRAPH_PREPARE) || !fa_mic_graphs_op(AR_OP_GRAPH_START)) {
		printf("fuxi-mic: capture graph prepare/start failed (status=%#x)\n", fa.last_status);
		return false;
	}
	fa_mic.stream_active = true;
	fa_mic.unmuted = false;
	fa_mic.settled = false;
	fa_mic.in_flight = 0;
	fa_mic.stream_start_ms = now_ms();
	fa_mic.capture_stats = collect_stats;
	fa_mic.stat_frames = 0;
	fa_mic.stat_periods = 0;
	fa_mic.stat_peak = 0;
	fa_mic.stat_sum = 0;
	fa_mic.stat_squares = 0;
	for (uint32_t slot = 0; slot < FA_MIC_IN_FLIGHT; slot++) {
		(void)fa_mic_submit_read(slot);
	}
	return true;
}

static void
fa_mic_stop_stream(void)
{
	if (!fa_mic.stream_active) {
		return;
	}
	fa_mic.stream_active = false;
	fa_mic.capture_stats = false;
	(void)fa_mic_graphs_op(AR_OP_GRAPH_STOP);
	fa_mic.in_flight = 0;
	if (hakios_k57_audio_should_mic_power_down(fa_k57_idle_sleep_en, fa_mic.hw_ready,
	    fa_voice_audio_active != 0, __atomic_load_n(&fa_voice_want, __ATOMIC_ACQUIRE) != 0)) {
		if (fa_mic.graphs_open && hakios_adsp_gpr_up()) {
			(void)fa_mic_graphs_op(AR_OP_GRAPH_CLOSE);
			fa_mic.graphs_open = false;
		}
		fa_mic_hw_down();
		fa_mic_prm_off();
		printf("fuxi-audio: r954-k57 mic-idle hw/prm powered down\n");
	}
}

static void
fa_mic_register_dev(void)
{
	if (fa_mic.dev_registered) {
		return;
	}
	if (fa_mic.ring == NULL) {
		fa_mic.ring = kalloc_data(FA_MIC_RING_FRAMES * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	}
	int major = cdevsw_add(-1, &fa_mic_cdevsw);
	if (fa_mic.ring != NULL && major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mic") != NULL) {
		fa_mic.dev_registered = true;
		printf("fuxi-mic: /dev/hakios-mic ready (48 kHz 16-bit mono -> HakiosAudio Codec)\n");
	} else {
		printf("fuxi-mic: failed to register /dev/hakios-mic\n");
	}
}

/* 运行期安全切换 SoundWire 双 bank 端口/采样间隔/SSP周期/Lane 及 TX_MACRO MUX */
static void __unused
fa_mic_apply_swr_route(uint8_t swrm_port, uint8_t swrm_si, uint8_t wcd_si, uint8_t lane, uint8_t mux0, bool div2, uint8_t ssp_period)
{
	uint8_t next_bank = (mmio_rd(fa_mic.va_swr.va, SWRM_MCP_STATUS) & 1u) ? 0u : 1u;
	uint8_t other_port = (swrm_port == 1u) ? 2u : 1u;

	(void)fa_wcd_bits(WCD_SWR_TX_CLK_RATE, next_bank ? 0xf0u : 0x0fu, 0u);
	for (unsigned pass = 0; pass < 2; pass++) {
		uint8_t bk = (pass == 0) ? next_bank : (uint8_t)(next_bank ^ 1u);
		if (pass == 0) {
			(void)fa_swr_write(0x0fu, SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(bk), div2 ? 0x01u : 0x00u, false);
		}
		(void)fa_wcd_put(SWRS_DP_CHANNEL_ENABLE_BANK(0, bk), 0x01u);
		(void)fa_wcd_put(SWRS_DP_SAMPLE_CONTROL_1_BANK(0, bk), wcd_si);
		(void)fa_wcd_put(SWRS_DP_SAMPLE_CONTROL_2_BANK(0, bk), 0u);
		(void)fa_wcd_put(SWRS_DP_OFFSET_CONTROL_1_BANK(0, bk), 0u);
		(void)fa_wcd_put(SWRS_DP_OFFSET_CONTROL_2_BANK(0, bk), 0u);
		(void)fa_wcd_put(SWRS_DP_LANE_CONTROL_BANK(0, bk), lane);

		mmio_wr(fa_mic.va_swr.va, SWRM_DP_PORT_CTRL_BANK(other_port, bk), 0u);
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_PORT_CTRL_BANK(swrm_port, bk), (0x01u << 24) | swrm_si);
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_SAMPLECTRL2_BANK(swrm_port, bk), 0u);
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_PORT_CTRL_2_BANK(swrm_port, bk), lane);
		mmio_wr(fa_mic.va_swr.va, SWRM_DP_PORT_HCTRL_BANK(swrm_port, bk), 0xf0u);

		if (pass == 0) {
			uint32_t fctl = mmio_rd(fa_mic.va_swr.va, SWRM_MCP_FRAME_CTRL_BANK(bk));
			if (ssp_period != 0u) {
				fctl = (fctl & ~0xff07ffu) | (1u << 3) | 7u | ((uint32_t)ssp_period << 16);
			} else {
				fctl = (fctl & ~0xffu) | (1u << 3) | 7u;
			}
			mmio_wr(fa_mic.va_swr.va, SWRM_MCP_FRAME_CTRL_BANK(bk), fctl);
			(void)fa_swr_write(0x0fu, SWRS_SCP_FRAME_CTRL_BANK(bk), (1u << 3) | 7u, true);
			(void)fa_wcd_bits(WCD_SWR_TX_CLK_RATE, next_bank ? 0x0fu : 0xf0u, 0u);
		}
	}

	/* 同步写入 TX_MACRO DEC1 路由与去静音 */
	swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CFG0, 0x80u, 0x00u);
	swr_rmw(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG0, 0x0fu, mux0);
	swr_rmw(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG1, 0x03u, 0x01u);
	swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x3fu, 0x24u); /* 48 kHz + unmuted + DEC1 clk on */
	mmio_wr(fa_mic.tx_macro.va, TX1_VOL_CTL, 0x00u);
}

static void
fa_mic_reset_stats(void)
{
	fa_mic.stat_frames = 0;
	fa_mic.stat_periods = 0;
	fa_mic.stat_peak = 0;
	fa_mic.stat_zcr = 0;
	fa_mic.stat_prev = 0;
	fa_mic.stat_sum = 0;
	fa_mic.stat_squares = 0;
}

static uint32_t
fa_mic_log_window(const char *tag, uint32_t *out_rms, uint32_t *out_zcr)
{
	uint32_t frames = fa_mic.stat_frames;
	uint32_t periods = fa_mic.stat_periods;
	uint32_t peak = fa_mic.stat_peak;
	uint32_t zcr = fa_mic.stat_zcr;
	int64_t mean = frames ? (fa_mic.stat_sum / (int64_t)frames) : 0;
	uint32_t rms = 0;
	if (frames > 0) {
		uint64_t ms = fa_mic.stat_squares / frames;
		while ((uint64_t)(rms + 1u) * (rms + 1u) <= ms) {
			rms++;
		}
	}
	int db10 = -999;
	if (rms > 0) {
		uint32_t r = rms;
		int tenths = 0;
		while (r < 16384u) {
			r *= 2u;
			tenths -= 60;
		}
		db10 = tenths - (int)((32768u - r) * 60u / 16384u);
	}
	printf("fuxi-mic: %s: frames=%u rms=%u peak=%u zcr=%u mean=%lld level=%d.%d dBFS reads=%u err=%u\n",
	    tag, frames, rms, peak, zcr, mean, db10 / 10, db10 < 0 ? -db10 % 10 : db10 % 10,
	    fa_mic.reads_done, fa_mic.read_errors);
	if (out_rms) *out_rms = rms;
	if (out_zcr) *out_zcr = zcr;
	return peak;
}

static void
fa_mic_drain_for(uint32_t ms)
{
	uint64_t end = now_ms() + ms;
	while (fa.wanted && now_ms() < end) {
		struct ar_answer a;
		fa_mic_tick_settle();
		if (fa_next_answer(&a, 20)) {
			if (a.opcode == AR_OP_READ_DONE) {
				fa_mic_on_read_done(&a);
			} else if (a.opcode == AR_OP_WRITE_DONE) {
				if (fa.in_flight > 0) {
					fa.in_flight--;
				}
				fa.periods_done++;
			}
		}
	}
}

static bool
fa_mic_is_real_audio(uint32_t rms, uint32_t peak, uint32_t zcr)
{
	return (rms > 0u && peak > 0u && peak < 32700u && zcr >= 10u);
}

static void
fa_mic_boot_selftest(void)
{
	fa_mic_register_dev();
	if (!fa_mic_start_stream(true)) {
		printf("fuxi-mic: boot self-test skipped (capture start failed)\n");
		return;
	}
	/* 1) 等待 450ms 彻底跳过开机静音与 HPF 直流阶跃瞬态，再采集 600ms 稳态验证 */
	fa_mic_drain_for(450u);
	fa_mic_reset_stats();
	fa_mic_drain_for(600u);
	uint32_t rms = 0, zcr = 0;
	uint32_t peak = fa_mic_log_window("steady(P2 l1 si7/3 div1 ssp5 mux1)", &rms, &zcr);
	if (fa_mic_is_real_audio(rms, peak, zcr)) {
		printf("fuxi-mic: VERIFIED real ambient audio OK (rms=%u peak=%u zcr=%u)\n", rms, peak, zcr);
	}
	fa_mic_stop_stream();
}

static void
fa_mic_cleanup(void)
{
	fa_mic_stop_stream();
	if (fa_mic.graphs_open && hakios_adsp_gpr_up()) {
		(void)fa_mic_graphs_op(AR_OP_GRAPH_CLOSE);
		fa_mic.graphs_open = false;
	}
	fa_mic_hw_down();
	fa_mic_prm_off();
	fa_mic_unmap_mmio();
}

static int fa_voice_audio_active;
static int fa_voice_want;
static int fa_voice_route_dirty;
static bool fa_voice_rx_open;
static bool fa_voice_tx_open;
static void fa_voice_call_start(void);
static void fa_voice_call_stop_ex(bool reopen_media);
static void fa_voice_sync_tx_rate(void);
static void fa_voice_rx_tap_poll(const struct ar_answer *a);
static void fa_voice_vol_register_dev(void);
static void fa_voice_apply_uplink_mute(void);

static void
fa_cleanup_graphs(void)
{
	uint8_t b[GPR_MAX_PACKET];

	/* 关机清理路径严禁重开媒体/麦克风图，防止阻塞 hakios_sound_dsp_down() 4s 超时 */
	__atomic_store_n(&fa_voice_uplink_mute, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&fa_voice_uplink_mute_dirty, 0, __ATOMIC_RELEASE);
	fa_voice_call_stop_ex(false);
	fa_mic_cleanup();
	fa_stop_stream();
	if (fa.graphs_open && hakios_adsp_gpr_up()) {
		if (fa.mem_handle != 0) {
			(void)fa_ar_cmd(b, ar_build_unmap(b, sizeof(b), ++fa.gpr_token, fa.mem_handle), AR_OP_MEM_UNMAP);
			fa.mem_handle = 0;
		}
		(void)fa_graphs_op(AR_OP_GRAPH_CLOSE);
		fa.graphs_open = false;
	}
}

static void
fa_thread(__unused void *param, __unused wait_result_t res)
{
	int16_t period[FA_PERIOD_FRAMES * FA_CHANNELS];

	if (!fa_setup_buffer()) {
		goto done;
	}
	if (!fa_setup_smmu()) {
		goto done;
	}
	if (!fa_setup_pins()) {
		printf("fuxi-audio: pin setup failed\n");
		goto done;
	}
	if (!fa_setup_clocks_and_i2c()) {
		goto done;
	}
	if (!fa_setup_amps()) {
		printf("fuxi-audio: no CS35L41 amplifier answered on QUP2 SE0 I2C\n");
		goto done;
	}

	fa.pcm_ring = kalloc_data(FA_RING_FRAMES * FA_CHANNELS * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	if (fa.pcm_ring == NULL) {
		printf("fuxi-audio: ring allocation failed\n");
		goto done;
	}
	lck_mtx_lock(&fa_tap_lock);
	fa_tap_ring = kalloc_data(FA_TAP_FRAMES * FA_CHANNELS * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	fa_tap_rd = 0;
	fa_tap_wr = 0;
	lck_mtx_unlock(&fa_tap_lock);

	hakios_adsp_gpr_events(fa_gpr_on_rx);
	if (!fa_wait_spf_ready() || !fa_open_graphs()) {
		goto done;
	}

	fa.hw_ready = true;
	if (fa.mode >= 2) {
		fa_play_boot_tone();
	}
	fa_mic_boot_selftest();
	fa_voice_vol_register_dev();
	fa_tap_register_dev();

	hakios_audio_set_sink("fuxi-speakers", fuxi_audio_sink);
	printf("fuxi-audio: serving /dev/hakios-audio + /dev/hakios-audio-tap + /dev/hakios-mic + /dev/hakios-voice-vol (r792-pll-phase2 mode=%u atten=%u dB pri=%d inflight=%u slots=%u ring=%u headroom=-%u.%03udB bq_hpf=120Hz lim=24000 gain=15/16)\n",
	    fa.mode, fa.atten_db, FA_AUDIO_THREAD_PRI, FA_IN_FLIGHT, FA_DMA_SLOTS, FA_RING_FRAMES,
	    FA_MEDIA_HEADROOM_EIGHTHS / 8u, (FA_MEDIA_HEADROOM_EIGHTHS % 8u) * 125u);

	while (fa.wanted && hakios_adsp_gpr_up()) {
		/* 通话语音流优先级最高：响应 hakios.mpss.c 的通话接通/挂断切换请求 */
		int want_voice = __atomic_load_n(&fa_voice_want, __ATOMIC_ACQUIRE);
		if (want_voice && !fa_voice_audio_active) {
			fa_voice_call_start();
		} else if (!want_voice && (fa_voice_audio_active || fa_voice_rx_open || fa_voice_tx_open)) {
			fa_voice_rebuild_cnt = 0;
			/* 通话挂断时自动清除上行静音，防止下一通电话粘滞在静音态 */
			__atomic_store_n(&fa_voice_uplink_mute, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&fa_voice_uplink_mute_dirty, 0, __ATOMIC_RELEASE);
			fa_voice_call_stop_ex(true);
		}

		if (fa_voice_audio_active) {
			fa_sync_volume();
			bool route_chg = (__atomic_exchange_n(&fa_voice_route_dirty, 0, __ATOMIC_ACQ_REL) != 0);
			bool vol_chg = (__atomic_exchange_n(&fa_voice_vol_dirty, 0, __ATOMIC_ACQ_REL) != 0);
			bool mute_chg = (__atomic_exchange_n(&fa_voice_uplink_mute_dirty, 0, __ATOMIC_ACQ_REL) != 0);
			if (route_chg || vol_chg) {
				fa_apply_active_volume();
				if (vol_chg) {
					int pct = __atomic_load_n(&fa_voice_vol_pct, __ATOMIC_ACQUIRE);
					uint32_t below = fa_voice_vol_to_eighths(pct);
					printf("fuxi-voice: call volume -> %d%% (-%u.%03u dB, route=%d)\n",
					    pct, below / 8u, (below % 8u) * 125u, fa_voice_route);
				}
				if (route_chg) {
					fa_log_amp_status();
				}
			}
			if (mute_chg) {
				fa_voice_apply_uplink_mute();
			}
			fa_voice_sync_tx_rate();
			struct ar_answer a;
			if (fa_next_answer(&a, 40)) {
				if (a.opcode == AR_OP_READ_DONE) {
					fa_voice_rx_tap_poll(&a);
				}
			} else {
				fa_voice_rx_tap_poll(NULL);
			}
			continue;
		}

		uint64_t buffered = 0, last_wr = 0;
		uint64_t now = now_ms();
		bool should_start = false;
		bool held_partial = false;

		lck_mtx_lock(&fa_ring_lock);
		buffered = fa.pacing.ring_wr - fa.pacing.ring_rd;
		last_wr = fa.pacing.last_write_ms;
		should_start = (!fa.stream_active && fa_pacing_should_start(&fa.pacing, now));
		lck_mtx_unlock(&fa_ring_lock);

		fa_sync_volume();

		if (should_start) {
			(void)fa_start_stream();
		}
		if (fa.stream_active) {
			while (fa.in_flight < FA_IN_FLIGHT) {
				enum fa_pull_result pr = fa_pull_period(period);
				if (pr == FA_PULL_HOLD) {
					held_partial = true;
					break;
				}
				if (!fa_submit_period(period)) {
					break;
				}
			}
			lck_mtx_lock(&fa_ring_lock);
			buffered = fa.pacing.ring_wr - fa.pacing.ring_rd;
			last_wr = fa.pacing.last_write_ms;
			lck_mtx_unlock(&fa_ring_lock);
			if (buffered == 0 && last_wr != 0 && now_ms() - last_wr >= FA_IDLE_STOP_MS) {
				fa_stop_stream();
			}
		}

		/* Demand-driven /dev/hakios-mic capture loop */
		uint32_t want_mic = __atomic_load_n(&fa_mic.darwin_wants, __ATOMIC_ACQUIRE);
		if (want_mic && !fa_mic.stream_active) {
			fa_mic.ring_primed = false;
			fa_mic.ring_read = __atomic_load_n(&fa_mic.ring_written, __ATOMIC_ACQUIRE);
			(void)fa_mic_start_stream(false);
		} else if (!want_mic && fa_mic.stream_active) {
			fa_mic_stop_stream();
		}
		if (fa_mic.stream_active) {
			fa_mic_tick_settle();
		}

		struct ar_answer a;
		bool is_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
		uint32_t wait_ms = hakios_k57_audio_idle_wait_ms(fa_k57_idle_sleep_en, is_dark,
		    fa.stream_active, fa_mic.stream_active, buffered, held_partial);
		if (fa.stream_active && fa.xray_last_log_ms != 0u && now >= fa.xray_last_log_ms + 20000u) {
			fa.xray_last_log_ms = now;
			fa_log_xray("20s");
		} else if (fa.stream_active && fa.xray_last_log_ms == 0u) {
			fa.xray_last_log_ms = now;
		}
		if (fa_next_answer(&a, wait_ms)) {
			/* 一次性非阻塞收净本轮已到齐的全部 WRITE_DONE / READ_DONE，醒来即瞬时补满 DMA 管线 */
			do {
				if (a.opcode == AR_OP_WRITE_DONE) {
					fa_record_write_done();
					if (fa.stream_active && !fa.amp_status_logged && fa.periods_done - fa.run_first >= 10) {
						fa_log_amp_status();
						fa.amp_status_logged = true;
					}
				} else if (a.opcode == AR_OP_READ_DONE) {
					fa_mic_on_read_done(&a);
				}
			} while (fa_next_answer(&a, 0));
		}
	}

done:
	fa.hw_ready = false;
	hakios_audio_set_sink("nothing", NULL);
	fa_cleanup_graphs();
	hakios_adsp_gpr_events(NULL);
	fa_log_xray("stop");
	printf("fuxi-audio: stopped (periods sent=%llu done=%llu gpr_ans=%u sink_writes=%llu frames=%llu dropped=%llu underruns=%llu holds=%llu rebufs=%llu slow=%llu fast=%llu trims=%llu ring=[%u..%u] i2c_err=%u in_bdr_jumps=%llu in_zruns=%llu in_mid_zruns=%llu in_clips=%llu in_max_gap=%ums adsp_dry=%llu adsp_max_gap=%ums lim_frames=%llu tap_reads=%llu tap_frames=%llu)\n",
	    fa.periods_sent, fa.periods_done, fa.gpr_answers, fa.sink_writes, fa.sink_frames, fa.sink_dropped,
	    fa.pacing.underruns, fa.pacing.partial_holds, fa.pacing.rebuffer_events,
	    fa.pacing.drift_slow_periods, fa.pacing.drift_fast_periods,
	    fa.pacing.hw_trims, fa.pacing.ring_min_frames, fa.pacing.ring_max_frames, fa.i2c_failures,
	    fa.pacing.in_bdr_jumps, fa.pacing.in_zruns, fa.pacing.in_mid_zruns, fa.pacing.in_clips, fa.pacing.in_max_gap_ms,
	    fa.pacing.adsp_dry_events, fa.pacing.adsp_max_gap_ms, fa.pacing.lim_active_frames,
	    fa_tap_reads, fa_tap_frames_out);
	lck_mtx_lock(&fa_tap_lock);
	int16_t *tap_free = fa_tap_ring;
	fa_tap_ring = NULL;
	lck_mtx_unlock(&fa_tap_lock);
	if (tap_free != NULL) {
		kfree_data(tap_free, FA_TAP_FRAMES * FA_CHANNELS * sizeof(int16_t));
	}
	if (fa.pcm_ring != NULL) {
		kfree_data(fa.pcm_ring, FA_RING_FRAMES * FA_CHANNELS * sizeof(int16_t));
		fa.pcm_ring = NULL;
	}
	if (fa.dma_map_va != 0) {
		ml_io_unmap(fa.dma_map_va, fa.dma_map_sz);
		fa.dma_map_va = 0;
		fa.dma_va = NULL;
	}
	(void)fa_teardown_smmu(false);
	fa_mmio_unmap(&fa.smmu);
	fa_mmio_unmap(&fa.se);
	fa_mmio_unmap(&fa.rst_top);
	fa_mmio_unmap(&fa.rst_bot);
	fa_mmio_unmap(&fa.i2c_sda);
	fa_mmio_unmap(&fa.i2c_scl);
	os_atomic_store(&fa.running_thread, false, release);
	thread_terminate(current_thread());
}

/* ---- 通话双工音频路由控制 + SM8550 ADSP AudioReach Modem Voice RX/TX/VCPM 建图 ---- */

struct ar_port_link_desc {
	uint32_t from_iid, from_port, to_iid, to_port;
};

struct ar_vcpm_tag_desc {
	uint32_t tag_id, iid;
};

static int fa_voice_route = 0;        /* 0=speaker(媒体双扬声器), 1=earpiece(听筒+麦克风双工), 2=speakerphone(免提+麦克风双工) */
static int fa_voice_audio_active = 0; /* 1=ADSP AudioReach Modem Voice RX/TX 子图已成功拉起 */
static int fa_voice_audio_err = 0;    /* 最近一次 Voice 建图/启动步骤的 GPR status (0=全绿) */
static int fa_voice_rx_pcm_peak = 0;  /* 真机实测 ADSP VOICE_RX 解码下行实时 PCM 峰值 (0..32768) */
static int fa_voice_rx_l_peak = 0;    /* 真机实测 ADSP VOICE_RX 左声道 (Top/L 听筒) PCM 峰值 */
static int fa_voice_rx_r_peak = 0;    /* 真机实测 ADSP VOICE_RX 右声道 (Bot/R 扬声器) PCM 峰值 */
static int fa_voice_rx_tap_reads = 0; /* 真机实测 ADSP VOICE_RX 旁路监听已收到 READ_DONE 次数 */
static int fa_voice_tx_pcm_peak = 0;  /* 真机实测 ADSP VOICE_TX 上行麦克风旁路实时 PCM 峰值 (0..32768) */
static int fa_voice_tx_tap_reads = 0; /* 真机实测 ADSP VOICE_TX 上行旁路监听已收到 READ_DONE 次数 */
static int fa_voice_ph_dec_st = -1;   /* PH_DEC PARAM_REAL_MODULE_ID 探测返回码 (3=已替换为真实语音解码器) */
static int fa_voice_ph_enc_st = -1;   /* PH_ENC PARAM_REAL_MODULE_ID 探测返回码 (3=已替换为真实语音编码器) */
static int fa_voice_want = 0;         /* 由 hakios.mpss.c 异步设置，fa_thread 单线程消费 */
static int fa_voice_route_dirty = 0;  /* 听筒/免提切换后由 fa_thread 同步更新双功放数字音量 */
static bool fa_voice_rx_open = false;
static bool fa_voice_rx_trm_open = false;
static bool fa_voice_rx_trm_is_vcpm = false;
static bool fa_voice_rx_cnv_open = false;
static bool fa_voice_rx_pp_open = false;
static bool fa_voice_rx_tap_open = false;
static bool fa_voice_tx_open = false;
static bool fa_voice_tx_ss_open = false;
static bool fa_voice_tx_tap_open = false;
static bool fa_voice_tap_stopping = false;
static bool fa_voice_post_bound = false;
static bool fa_voice_play_suspended = false;
static bool fa_voice_mic_suspended = false;
static bool fa_voice_spk_be_voice = false;
static bool fa_voice_mic_be_voice = false;
static uint32_t fa_voice_tap_in_flight = 0;
static uint32_t fa_voice_tap_sent = 0;
static uint32_t fa_voice_tap_logged = 0;
static uint32_t fa_voice_rx_tap_limit = 400u;
static uint32_t fa_voice_tx_tap_in_flight = 0;
static uint32_t fa_voice_tx_tap_sent = 0;
static uint32_t fa_voice_tx_tap_logged = 0;
static uint32_t fa_voice_tx_tap_limit = 200u;
static bool fa_voice_tap_done_logged = false;

/* 双向旁路安全独立 DMA 缓冲（通话期间媒体录音已停，0x8000..0xFFFF 全空闲，与 OOB 0x0000..0x0FFF 零重叠）：
 * - RX_TAP: 0x8000..0xBFFF (4 槽 * 4096B，上限 400 帧 = 4.0s 采满后自收口使 in_flight=0)
 * - TX_TAP: 0xC000..0xFFFF (4 槽 * 4096B，上限 200 帧 = 4.0s 采满后自收口使 in_flight=0) */
#define FA_VOICE_RX_TAP_DMA_OFF         0x8000u
#define FA_VOICE_TX_TAP_DMA_OFF         0xC000u
#define FA_VOICE_TAP_SLOTS              4u
#define FA_VOICE_TAP_SLOT_STRIDE        4096u
#define FA_VOICE_RX_TAP_MAX_READS       400u
#define FA_VOICE_TX_TAP_MAX_READS       200u

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, audio_route, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_route, 0,
    "fuxi audio route: 0=speaker, 1=earpiece, 2=speakerphone");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_audio_active, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_audio_active, 0,
    "1: SM8550 ADSP AudioReach Modem Voice RX/TX graph active");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_audio_err, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_audio_err, 0,
    "last ADSP AudioReach Modem Voice GPR status (0=OK)");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_rx_pcm_peak, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_rx_pcm_peak, 0,
    "real measured ADSP VOICE_RX decoded PCM peak amplitude");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_rx_tap_reads, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_rx_tap_reads, 0,
    "count of ADSP VOICE_RX RD_SHMEM tap frames received");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_tx_pcm_peak, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_tx_pcm_peak, 0,
    "real measured ADSP VOICE_TX mic PCM peak amplitude");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_tx_tap_reads, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_tx_tap_reads, 0,
    "count of ADSP VOICE_TX RD_SHMEM tap frames received");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_ph_dec_st, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_ph_dec_st, 0,
    "PH_DEC real-module probe status (3=bound to real speech decoder)");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_ph_enc_st, CTLFLAG_RD | CTLFLAG_LOCKED, &fa_voice_ph_enc_st, 0,
    "PH_ENC real-module probe status (3=bound to real speech encoder)");

/* ---- 通话实时音量控制双通道（/dev/hakios-voice-vol 0666 主通道 + sysctl kern.hakios.voice_vol 副通道）---- */

static void
fa_voice_set_volume_pct(int pct)
{
	if (pct < 0) {
		pct = 0;
	} else if (pct > 100) {
		pct = 100;
	}
	int prev = __atomic_exchange_n(&fa_voice_vol_pct, pct, __ATOMIC_ACQ_REL);
	__atomic_store_n(&fa_voice_vol_dirty, 1, __ATOMIC_RELEASE);
	if (os_atomic_load(&fa.running_thread, acquire)) {
		lck_mtx_lock(&fa_gpr_lock);
		thread_wakeup(&fa.gpr_count);
		lck_mtx_unlock(&fa_gpr_lock);
	}
	if (prev != pct && !fa_voice_audio_active) {
		printf("fuxi-voice: stored call volume -> %d%% (idle, applies on call start)\n", pct);
	}
}

static int
sysctl_fuxi_voice_vol(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int val = __atomic_load_n(&fa_voice_vol_pct, __ATOMIC_ACQUIRE);
	int err = sysctl_handle_int(oidp, &val, 0, req);
	(void)arg1;
	(void)arg2;
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (val < 0) {
		val = 0;
	} else if (val > 100) {
		val = 100;
	}
	fa_voice_set_volume_pct(val);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, voice_vol, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_fuxi_voice_vol, "I", "fuxi voice call volume (0..100)");

/* ---- 通话上行麦克风硬件级真静音（TX1_PATH_CTL bit4 PGA_MUTE：不断 DEC1 48kHz 时钟与 RTP，零爆音瞬切）---- */

static void
fa_voice_apply_uplink_mute(void)
{
	if (!fa_mic.hw_ready || fa_mic.tx_macro.va == 0) {
		return;
	}
	int muted = (__atomic_load_n(&fa_voice_uplink_mute, __ATOMIC_ACQUIRE) != 0) ? 1 : 0;
	swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x10u, muted ? 0x10u : 0x00u);
	printf("fuxi-voice: uplink mute -> %d (TX1_PATH_CTL=%#x)\n",
	    muted, mmio_rd(fa_mic.tx_macro.va, TX1_PATH_CTL));
}

static void
fa_voice_set_uplink_mute(int muted)
{
	int norm = (muted != 0) ? 1 : 0;
	int prev = __atomic_exchange_n(&fa_voice_uplink_mute, norm, __ATOMIC_ACQ_REL);
	__atomic_store_n(&fa_voice_uplink_mute_dirty, 1, __ATOMIC_RELEASE);
	if (os_atomic_load(&fa.running_thread, acquire)) {
		lck_mtx_lock(&fa_gpr_lock);
		thread_wakeup(&fa.gpr_count);
		lck_mtx_unlock(&fa_gpr_lock);
	}
	if (prev != norm && !fa_voice_audio_active) {
		printf("fuxi-voice: stored uplink mute -> %d (idle, applies on call start)\n", norm);
	}
}

static int
sysctl_fuxi_voice_uplink_mute(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int val = __atomic_load_n(&fa_voice_uplink_mute, __ATOMIC_ACQUIRE);
	int err = sysctl_handle_int(oidp, &val, 0, req);
	(void)arg1;
	(void)arg2;
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	fa_voice_set_uplink_mute(val != 0 ? 1 : 0);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, voice_uplink_mute, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_fuxi_voice_uplink_mute, "I", "fuxi voice uplink mic mute (0=unmuted, 1=muted)");

static int
fa_voice_vol_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
fa_voice_vol_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
fa_voice_vol_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	char buf[16];
	int pct = __atomic_load_n(&fa_voice_vol_pct, __ATOMIC_ACQUIRE);
	int len = snprintf(buf, sizeof(buf), "%d\n", pct);
	off_t off = uio_offset(uio);

	if (len <= 0 || off < 0 || off >= (off_t)len) {
		return 0;
	}
	user_ssize_t avail = (user_ssize_t)len - (user_ssize_t)off;
	user_ssize_t want = uio_resid(uio);
	if (want > avail) {
		want = avail;
	}
	return uiomove(buf + off, (int)want, uio);
}

static int
fa_voice_vol_dev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	char buf[32];
	user_ssize_t resid = uio_resid(uio);
	if (resid <= 0) {
		return 0;
	}
	int take = resid < (user_ssize_t)(sizeof(buf) - 1u) ? (int)resid : (int)(sizeof(buf) - 1u);
	int err = uiomove(buf, take, uio);
	if (err != 0) {
		return err;
	}
	buf[take] = '\0';

	/* 兼容 4 字节原生 int32_t (0..100) 与推荐文本 "<0..100>\n" / "vol <0..100>" */
	if (take == 4 && !(buf[0] >= '0' && buf[0] <= '9') && buf[0] != ' ' && buf[0] != 'v' && buf[0] != 'V') {
		int32_t raw = 0;
		memcpy(&raw, buf, sizeof(raw));
		if (raw >= 0 && raw <= 100) {
			fa_voice_set_volume_pct((int)raw);
			return 0;
		}
	}

	int idx = 0;
	while (idx < take && !(buf[idx] >= '0' && buf[idx] <= '9')) {
		idx++;
	}
	if (idx >= take) {
		return EINVAL;
	}
	int val = 0;
	while (idx < take && buf[idx] >= '0' && buf[idx] <= '9') {
		val = val * 10 + (buf[idx] - '0');
		if (val > 100) {
			val = 100;
		}
		idx++;
	}
	fa_voice_set_volume_pct(val);
	return 0;
}

static const struct cdevsw fa_voice_vol_cdevsw = {
	.d_open = fa_voice_vol_dev_open, .d_close = fa_voice_vol_dev_close,
	.d_read = fa_voice_vol_dev_read, .d_write = fa_voice_vol_dev_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool fa_voice_vol_dev_registered = false;

static void
fa_voice_vol_register_dev(void)
{
	if (fa_voice_vol_dev_registered) {
		return;
	}
	int major = cdevsw_add(-1, &fa_voice_vol_cdevsw);
	if (major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-voice-vol") != NULL) {
		fa_voice_vol_dev_registered = true;
		printf("fuxi-voice: /dev/hakios-voice-vol ready (0..100 realtime CS35L41 call volume, default=%d%%)\n",
		    __atomic_load_n(&fa_voice_vol_pct, __ATOMIC_ACQUIRE));
	} else {
		printf("fuxi-voice: failed to register /dev/hakios-voice-vol\n");
	}
}

static uint32_t __attribute__((unused))
ar_build_voice_graph_open(uint8_t *out, uint32_t cap, uint32_t token, uint32_t sg_id, uint32_t dir,
    const struct ar_mod_desc *mods, unsigned nmods,
    const struct ar_port_link_desc *links, unsigned nlinks,
    const struct ar_vcpm_tag_desc *tags, unsigned ntags)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_GRAPH_OPEN);
	uint32_t cmd = ar_cmd_start(&w);

	/* 1. Subgraph config: SCENARIO_VOICE_CALL (3) + PROP_SG_VSID (0x11C05000) */
	uint32_t at = ar_param_begin(&w, AR_APM_IID, PARAM_SG_CONFIG);
	ar_put32(&w, 1);
	ar_put32(&w, sg_id);
	ar_put32(&w, 4);
	ar_put32(&w, PROP_SG_PERF); ar_put32(&w, 4); ar_put32(&w, PERF_LOW_POWER);
	ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4); ar_put32(&w, dir);
	ar_put32(&w, PROP_SG_SCENARIO); ar_put32(&w, 4); ar_put32(&w, SCENARIO_VOICE_CALL);
	ar_put32(&w, PROP_SG_VSID); ar_put32(&w, 4); ar_put32(&w, VSID_SUB1);
	ar_param_end(&w, at);

	/* 2. Container config: 4 核心属性 + 16 KiB 栈 (0x3E80)，使含内联 VCPM 的整包精确为 468B <= 512B */
	at = ar_param_begin(&w, AR_APM_IID, PARAM_CONTAINER_CONFIG);
	ar_put32(&w, 1);
	ar_put32(&w, sg_id);
	ar_put32(&w, 4);
	ar_put32(&w, PROP_CONT_CAPS); ar_put32(&w, 8); ar_put32(&w, 1); ar_put32(&w, CONTAINER_GC);
	ar_put32(&w, PROP_CONT_POS); ar_put32(&w, 4); ar_put32(&w, POS_STREAM);
	ar_put32(&w, PROP_CONT_STACK); ar_put32(&w, 4); ar_put32(&w, 0x3E80u);
	ar_put32(&w, PROP_CONT_DOMAIN); ar_put32(&w, 4); ar_put32(&w, DOMAIN_ADSP);
	ar_param_end(&w, at);

	/* 3. Module list */
	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_LIST);
	ar_put32(&w, 1);
	ar_put32(&w, sg_id);
	ar_put32(&w, sg_id);
	ar_put32(&w, nmods);
	for (unsigned i = 0; i < nmods; i++) {
		ar_put32(&w, mods[i].mod);
		ar_put32(&w, mods[i].iid);
	}
	ar_param_end(&w, at);

	/* 4. Module port properties */
	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_PROP);
	ar_put32(&w, nmods);
	for (unsigned i = 0; i < nmods; i++) {
		ar_put32(&w, mods[i].iid);
		ar_put32(&w, 1);
		ar_put32(&w, PROP_PORT_INFO);
		ar_put32(&w, 8);
		ar_put32(&w, mods[i].ins);
		ar_put32(&w, mods[i].outs);
	}
	ar_param_end(&w, at);

	/* 5. Module connections with explicit port IDs (MAILBOX_RX out=3, MAILBOX_TX in=4) */
	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_CONN);
	ar_put32(&w, nlinks);
	for (unsigned i = 0; i < nlinks; i++) {
		ar_put32(&w, links[i].from_iid);
		ar_put32(&w, links[i].from_port);
		ar_put32(&w, links[i].to_iid);
		ar_put32(&w, links[i].to_port);
	}
	ar_param_end(&w, at);

	/* 6. 内联 VCPM_PARAM_ID_VOICE_CONFIG (miid=4)：按 vcpm_api.h 规范在 GRAPH_OPEN 瞬间注册给 VCPM 并触发 VCPM_EVENT_ID_GRAPH_OPEN 通知 Modem！ */
	if (ntags > 0) {
		at = ar_param_begin(&w, AR_VCPM_IID, PARAM_VCPM_VOICE_CFG);
		ar_put32(&w, 1);
		ar_put32(&w, sg_id);
		ar_put32(&w, 1);
		ar_put32(&w, VCPM_PROP_TAG_INFO);
		ar_put32(&w, 4u + ntags * 8u);
		ar_put32(&w, ntags);
		for (unsigned i = 0; i < ntags; i++) {
			ar_put32(&w, tags[i].tag_id);
			ar_put32(&w, tags[i].iid);
		}
		ar_param_end(&w, at);
	}

	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

/* OOB 共享内存单条全双工 Voice GRAPH_OPEN：严格对齐小米 13 Tutu_acdb_cal.acdb 原厂真实拓扑：
 * - 硬件后端 AR_SG_SPEAKER (DIR_RX) 与 AR_SG_MIC_BE (DIR_TX) 为 PERF_LOW_LATENCY + SCENARIO_DONT_CARE，不带 PROP_SG_VSID；
 * - RX 链路: MAILBOX_RX -> PH_DEC -> RX_MFC -> RX_PCM_CNV (AR_SG_VOICE_RX, GC) -> [AR_SG_VOICE_RX_PP (SC): SAMPLE_SLIP 0x07001035] -> SPEAKER_I2S；
 * - TX 链路:
 *   * 首选原厂 VFR 同步模式 (with_smart_sync=true): MIC_DMA -> AR_SG_VOICE_TX_SS (SC, POS_STR_DEV, VCPM_TAG_TX_SMART_SYNC): [SAMPLE_SLIP ->] TX_MFC -> SMART_SYNC -> AR_SG_VOICE_TX (GC): PH_ENC -> MAILBOX_TX；
 *   * 降级纯 GC 模式 (with_smart_sync=false): MIC_DMA -> AR_SG_VOICE_TX (GC): TX_CNV -> TX_MFC -> PH_ENC -> MAILBOX_TX；
 * - IMCL 控制链 (0x08001061，绝不把两个 drift provider HW_EP<->MBOX 直连 0x080010C2):
 *   bit0: SPEAKER_I2S:0x80000000 <-> MAILBOX_RX:0x80000000 (INTENT_ID_MODULE_INSTANCE_INFO 0x08001089)
 *   bit1: MIC_DMA:0x80000000     <-> MAILBOX_TX:0x80000001 (INTENT_ID_MODULE_INSTANCE_INFO 0x08001089)
 *   bit2 (需 with_rx_slip): RX_SLIP:0xC0000001 <-> MAILBOX_RX:0x80000004 & RX_SLIP:0xC0000003 <-> SPEAKER_I2S:0x80000001 (0x080010C2)
 *   bit3 (需 use_tx_slip):  TX_SLIP:0xC0000001 <-> MIC_DMA:0x80000001    & TX_SLIP:0xC0000003 <-> MAILBOX_TX:0x80000000  (0x080010C2) */
static bool
fa_voice_open_full_duplex_oob(bool include_hw_be, bool with_rx_slip, uint32_t trm_mode, bool with_tx_slip,
    bool with_smart_sync, bool with_rx_tap, bool with_tx_tap, bool has_mic_be, uint32_t ctrl_links_mask)
{
	if (fa.dma_va == NULL || fa.mem_handle == 0) {
		return false;
	}
	uint8_t *oob = fa.dma_va;
	struct ar_writer w = { .p = oob, .n = 0, .cap = 4096u, .bad = false };
	const bool use_ss = has_mic_be && with_smart_sync;
	const bool use_tx_slip = use_ss && with_tx_slip;
	const bool use_rx_trm = include_hw_be && with_rx_slip && (trm_mode != 0u);
	const bool trm_vcpm = use_rx_trm && (trm_mode == 2u);
	const bool use_rx_cnv = !with_rx_slip;
	const bool use_rx_tap = include_hw_be && with_rx_tap;
	const bool use_tx_tap = include_hw_be && has_mic_be && with_tx_tap;

	/* 1. Subgraph config: 严格对齐小米 13 Tutu_acdb_cal.acdb 原厂属性：
	 *    - RX_STREAM (GC): 仅 MAILBOX_RX -> PH_DEC (对齐 0xb0000040，无 RX_MFC/RX_CNV)
	 *    - RX_PP (SC, POS_STR_DEV): RX_MFC -> RX_SLIP (对齐 0xb00001d9，与已出声 TX SC 对称)
	 *    - RX_TRM (GC, POS_DEVICE): TRM (0x07001087，trm_mode=2 挂 VCPM_TAG_RX_TRM，trm_mode=1 按 ACDB 0xb0000045 非 VCPM)
	 *    - 硬件后端 SPEAKER / MIC_BE 与安全旁路监听 RX_TAP / TX_TAP 均为非 VCPM (PERF_LOW_LATENCY + SCENARIO_DONT_CARE) */
	uint32_t nsgs = (include_hw_be ? 1u : 0u) + 1u + (with_rx_slip ? 1u : 0u) + (use_rx_trm ? 1u : 0u) +
	    (use_rx_tap ? 1u : 0u) +
	    (has_mic_be ? ((include_hw_be ? 1u : 0u) + (use_ss ? 2u : 1u) + (use_tx_tap ? 1u : 0u)) : 0u);
	uint32_t at = ar_param_begin(&w, AR_APM_IID, PARAM_SG_CONFIG);
	ar_put32(&w, nsgs);
	if (include_hw_be) {
		ar_put32(&w, AR_SG_SPEAKER);
		ar_put32(&w, 3u);
		ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_LATENCY);
		ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_RX);
		ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_DONT_CARE);
	}
	ar_put32(&w, AR_SG_VOICE_RX);
	ar_put32(&w, 4u);
	ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_POWER);
	ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_RX);
	ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_VOICE_CALL);
	ar_put32(&w, PROP_SG_VSID);      ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
	if (with_rx_slip) {
		ar_put32(&w, AR_SG_VOICE_RX_PP);
		ar_put32(&w, 4u);
		ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_POWER);
		ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_RX);
		ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_VOICE_CALL);
		ar_put32(&w, PROP_SG_VSID);      ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
	}
	if (use_rx_trm) {
		ar_put32(&w, AR_SG_VOICE_RX_TRM);
		if (trm_vcpm) {
			ar_put32(&w, 4u);
			ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_POWER);
			ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_RX);
			ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_VOICE_CALL);
			ar_put32(&w, PROP_SG_VSID);      ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
		} else {
			ar_put32(&w, 3u);
			ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_LATENCY);
			ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_RX);
			ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_DONT_CARE);
		}
	}
	if (use_rx_tap) {
		/* 独立非 VCPM 下行旁路监听子图：绝不归 VCPM 托管，避免 r379 ADSP 重启 */
		ar_put32(&w, AR_SG_VOICE_RX_TAP);
		ar_put32(&w, 3u);
		ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_LATENCY);
		ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_RX);
		ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_DONT_CARE);
	}
	if (has_mic_be) {
		if (include_hw_be) {
			ar_put32(&w, AR_SG_MIC_BE);
			ar_put32(&w, 3u);
			ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_LATENCY);
			ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_TX);
			ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_DONT_CARE);
		}
		if (use_tx_tap) {
			/* 独立非 VCPM 上行麦克风旁路监听子图 */
			ar_put32(&w, AR_SG_VOICE_TX_TAP);
			ar_put32(&w, 3u);
			ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_LATENCY);
			ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_TX);
			ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_DONT_CARE);
		}
		ar_put32(&w, AR_SG_VOICE_TX);
		ar_put32(&w, 4u);
		ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_POWER);
		ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_TX);
		ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_VOICE_CALL);
		ar_put32(&w, PROP_SG_VSID);      ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
		if (use_ss) {
			ar_put32(&w, AR_SG_VOICE_TX_SS);
			ar_put32(&w, 4u);
			ar_put32(&w, PROP_SG_PERF);      ar_put32(&w, 4u); ar_put32(&w, PERF_LOW_POWER);
			ar_put32(&w, PROP_SG_DIRECTION); ar_put32(&w, 4u); ar_put32(&w, DIR_TX);
			ar_put32(&w, PROP_SG_SCENARIO);  ar_put32(&w, 4u); ar_put32(&w, SCENARIO_VOICE_CALL);
			ar_put32(&w, PROP_SG_VSID);      ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
		}
	}
	ar_param_end(&w, at);

	/* 2. Container config: 完整 7 项 ACDB 原厂属性（RX_MFC+RX_SLIP / TX_SLIP+TX_MFC+SMART_SYNC 均按 ACDB 置于 CONTAINER_SC + POS_STR_DEV） */
	uint32_t nconts = nsgs;
	at = ar_param_begin(&w, AR_APM_IID, PARAM_CONTAINER_CONFIG);
	ar_put32(&w, nconts);
	if (include_hw_be) {
		/* CONT SPEAKER HW EP (GC, POS_DEVICE=4) */
		ar_put32(&w, AR_CONT_VOICE_SPK_BE); ar_put32(&w, 7u);
		ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_GC);
		ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_DEVICE);
		ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x2000u);
		ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
		ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
		ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
		ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
	}
	/* CONT RX (GC) */
	ar_put32(&w, AR_CONT_VOICE_RX); ar_put32(&w, 7u);
	ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_GC);
	ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_STREAM);
	ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x3E80u);
	ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
	ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
	ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
	ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
	if (with_rx_slip) {
		/* CONT RX PP: RX_MFC -> RX_SLIP (SC, POS_STR_DEV=3, 严格对齐 ACDB b00001d9) */
		ar_put32(&w, AR_CONT_VOICE_RX_PP); ar_put32(&w, 7u);
		ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_SC);
		ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_STR_DEV);
		ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x4000u);
		ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
		ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
		ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
		ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
	}
	if (use_rx_trm) {
		/* CONT RX TRM (GC, POS_DEVICE=4, 对齐 ACDB 0xb0000045 0xe000017b) */
		ar_put32(&w, AR_CONT_VOICE_RX_TRM); ar_put32(&w, 7u);
		ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_GC);
		ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_DEVICE);
		ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x2000u);
		ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
		ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
		ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
		ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
	}
	if (use_rx_tap) {
		/* CONT RX_TAP (独立非 VCPM GC, POS_STREAM) */
		ar_put32(&w, AR_CONT_VOICE_RX_TAP); ar_put32(&w, 7u);
		ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_GC);
		ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_STREAM);
		ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x2000u);
		ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
		ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
		ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
		ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
	}
	if (has_mic_be) {
		if (include_hw_be) {
			/* CONT MIC HW EP (GC, POS_DEVICE=4) */
			ar_put32(&w, AR_CONT_VOICE_MIC_BE); ar_put32(&w, 7u);
			ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_GC);
			ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_DEVICE);
			ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x2000u);
			ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
			ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
			ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
			ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
		}
		if (use_tx_tap) {
			/* CONT TX_TAP (独立非 VCPM GC, POS_STREAM) */
			ar_put32(&w, AR_CONT_VOICE_TX_TAP); ar_put32(&w, 7u);
			ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_GC);
			ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_STREAM);
			ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x2000u);
			ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
			ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
			ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
			ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
		}
		/* CONT TX (GC) */
		ar_put32(&w, AR_CONT_VOICE_TX); ar_put32(&w, 7u);
		ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_GC);
		ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_STREAM);
		ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x3E80u);
		ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
		ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
		ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
		ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
		if (use_ss) {
			/* CONT TX SMART_SYNC (SC, POS_STR_DEV=3, 对齐 ACDB b00000e6/b000003e) */
			ar_put32(&w, AR_CONT_VOICE_TX_SS); ar_put32(&w, 7u);
			ar_put32(&w, PROP_CONT_CAPS);         ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, CONTAINER_SC);
			ar_put32(&w, PROP_CONT_POS);          ar_put32(&w, 4u); ar_put32(&w, POS_STR_DEV);
			ar_put32(&w, PROP_CONT_STACK);        ar_put32(&w, 4u); ar_put32(&w, 0x4000u);
			ar_put32(&w, PROP_CONT_DOMAIN);       ar_put32(&w, 4u); ar_put32(&w, DOMAIN_ADSP);
			ar_put32(&w, PROP_CONT_PARENT);       ar_put32(&w, 4u); ar_put32(&w, 0xFFFFFFFFu);
			ar_put32(&w, PROP_CONT_HEAP_ID);      ar_put32(&w, 4u); ar_put32(&w, 1u);
			ar_put32(&w, PROP_CONT_PEER_HEAP_ID); ar_put32(&w, 4u); ar_put32(&w, 1u);
		}
	}
	ar_param_end(&w, at);

	/* 3. Module list */
	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_LIST);
	ar_put32(&w, nconts);
	if (include_hw_be) {
		ar_put32(&w, AR_SG_SPEAKER);
		ar_put32(&w, AR_CONT_VOICE_SPK_BE);
		ar_put32(&w, 1u);
		ar_put32(&w, AR_MOD_I2S_SINK); ar_put32(&w, AR_IID_SPEAKER_I2S);
	}
	if (with_rx_slip) {
		/* 对齐原厂 ACDB 0xb0000040 + 0xb00001d9：STREAM 仅放 MAILBOX_RX -> PH_DEC，PP (SC) 放 RX_MFC -> RX_SLIP */
		ar_put32(&w, AR_SG_VOICE_RX);
		ar_put32(&w, AR_CONT_VOICE_RX);
		ar_put32(&w, 2u);
		ar_put32(&w, AR_MOD_MAILBOX_RX); ar_put32(&w, AR_IID_VOICE_RX_MBOX);
		ar_put32(&w, AR_MOD_PH_DEC);     ar_put32(&w, AR_IID_VOICE_DEC);

		ar_put32(&w, AR_SG_VOICE_RX_PP);
		ar_put32(&w, AR_CONT_VOICE_RX_PP);
		ar_put32(&w, 2u);
		ar_put32(&w, AR_MOD_MFC);         ar_put32(&w, AR_IID_VOICE_RX_MFC);
		ar_put32(&w, AR_MOD_SAMPLE_SLIP); ar_put32(&w, AR_IID_VOICE_RX_SLIP);
	} else {
		ar_put32(&w, AR_SG_VOICE_RX);
		ar_put32(&w, AR_CONT_VOICE_RX);
		ar_put32(&w, 4u);
		ar_put32(&w, AR_MOD_MAILBOX_RX); ar_put32(&w, AR_IID_VOICE_RX_MBOX);
		ar_put32(&w, AR_MOD_PH_DEC);     ar_put32(&w, AR_IID_VOICE_DEC);
		ar_put32(&w, AR_MOD_MFC);        ar_put32(&w, AR_IID_VOICE_RX_MFC);
		ar_put32(&w, AR_MOD_PCM_CNV);    ar_put32(&w, AR_IID_VOICE_RX_CNV);
	}
	if (use_rx_trm) {
		ar_put32(&w, AR_SG_VOICE_RX_TRM);
		ar_put32(&w, AR_CONT_VOICE_RX_TRM);
		ar_put32(&w, 1u);
		ar_put32(&w, AR_MOD_TRM); ar_put32(&w, AR_IID_VOICE_TRM);
	}
	if (use_rx_tap) {
		ar_put32(&w, AR_SG_VOICE_RX_TAP);
		ar_put32(&w, AR_CONT_VOICE_RX_TAP);
		ar_put32(&w, 3u);
		ar_put32(&w, AR_MOD_SPLITTER); ar_put32(&w, AR_IID_VOICE_RX_SPLIT);
		ar_put32(&w, AR_MOD_PCM_ENC);  ar_put32(&w, AR_IID_VOICE_RX_TAP_ENC);
		ar_put32(&w, AR_MOD_RD_SHMEM); ar_put32(&w, AR_IID_VOICE_RX_TAP_SHM);
	}
	if (has_mic_be) {
		if (include_hw_be) {
			ar_put32(&w, AR_SG_MIC_BE);
			ar_put32(&w, AR_CONT_VOICE_MIC_BE);
			ar_put32(&w, 1u);
			ar_put32(&w, AR_MOD_CODEC_DMA_SRC); ar_put32(&w, AR_IID_MIC_DMA);
		}
		if (use_tx_tap) {
			ar_put32(&w, AR_SG_VOICE_TX_TAP);
			ar_put32(&w, AR_CONT_VOICE_TX_TAP);
			ar_put32(&w, 3u);
			ar_put32(&w, AR_MOD_SPLITTER); ar_put32(&w, AR_IID_VOICE_TX_SPLIT);
			ar_put32(&w, AR_MOD_PCM_ENC);  ar_put32(&w, AR_IID_VOICE_TX_TAP_ENC);
			ar_put32(&w, AR_MOD_RD_SHMEM); ar_put32(&w, AR_IID_VOICE_TX_TAP_SHM);
		}
		if (use_ss) {
			/* ACDB 铁证：PCM_CNV 仅支持 GC 容器，SC 容器仅放 [SAMPLE_SLIP ->] MFC -> SMART_SYNC */
			ar_put32(&w, AR_SG_VOICE_TX_SS);
			ar_put32(&w, AR_CONT_VOICE_TX_SS);
			ar_put32(&w, use_tx_slip ? 3u : 2u);
			if (use_tx_slip) {
				ar_put32(&w, AR_MOD_SAMPLE_SLIP); ar_put32(&w, AR_IID_VOICE_TX_SLIP);
			}
			ar_put32(&w, AR_MOD_MFC);        ar_put32(&w, AR_IID_VOICE_TX_MFC);
			ar_put32(&w, AR_MOD_SMART_SYNC); ar_put32(&w, AR_IID_VOICE_TX_SS);

			ar_put32(&w, AR_SG_VOICE_TX);
			ar_put32(&w, AR_CONT_VOICE_TX);
			ar_put32(&w, 2u);
			ar_put32(&w, AR_MOD_PH_ENC);     ar_put32(&w, AR_IID_VOICE_ENC);
			ar_put32(&w, AR_MOD_MAILBOX_TX); ar_put32(&w, AR_IID_VOICE_TX_MBOX);
		} else {
			ar_put32(&w, AR_SG_VOICE_TX);
			ar_put32(&w, AR_CONT_VOICE_TX);
			ar_put32(&w, 4u);
			ar_put32(&w, AR_MOD_PCM_CNV);    ar_put32(&w, AR_IID_VOICE_TX_CNV);
			ar_put32(&w, AR_MOD_MFC);        ar_put32(&w, AR_IID_VOICE_TX_MFC);
			ar_put32(&w, AR_MOD_PH_ENC);     ar_put32(&w, AR_IID_VOICE_ENC);
			ar_put32(&w, AR_MOD_MAILBOX_TX); ar_put32(&w, AR_IID_VOICE_TX_MBOX);
		}
	}
	ar_param_end(&w, at);

	/* 4. Module port properties */
	struct ar_mod_desc all_mods[24];
	unsigned nmods = 0;
	if (include_hw_be) {
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_I2S_SINK, AR_IID_SPEAKER_I2S, 1, 0 };
	}
	all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_MAILBOX_RX, AR_IID_VOICE_RX_MBOX, 0, 1 };
	all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_PH_DEC,     AR_IID_VOICE_DEC,     1, 1 };
	all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_MFC,        AR_IID_VOICE_RX_MFC,  1, 1 };
	if (use_rx_cnv) {
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_PCM_CNV, AR_IID_VOICE_RX_CNV, 1, 1 };
	}
	if (with_rx_slip) {
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_SAMPLE_SLIP, AR_IID_VOICE_RX_SLIP, 1, 1 };
	}
	if (use_rx_trm) {
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_TRM, AR_IID_VOICE_TRM, 1, 1 };
	}
	if (use_rx_tap) {
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_SPLITTER, AR_IID_VOICE_RX_SPLIT,   1, 2 };
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_PCM_ENC,  AR_IID_VOICE_RX_TAP_ENC, 1, 1 };
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_RD_SHMEM, AR_IID_VOICE_RX_TAP_SHM, 1, 0 };
	}
	if (has_mic_be) {
		if (include_hw_be) {
			all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_CODEC_DMA_SRC, AR_IID_MIC_DMA, 0, 1 };
		}
		if (use_tx_tap) {
			all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_SPLITTER, AR_IID_VOICE_TX_SPLIT,   1, 2 };
			all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_PCM_ENC,  AR_IID_VOICE_TX_TAP_ENC, 1, 1 };
			all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_RD_SHMEM, AR_IID_VOICE_TX_TAP_SHM, 1, 0 };
		}
		if (use_ss) {
			if (use_tx_slip) {
				all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_SAMPLE_SLIP, AR_IID_VOICE_TX_SLIP, 1, 1 };
			}
			all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_MFC,        AR_IID_VOICE_TX_MFC, 1, 1 };
			all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_SMART_SYNC, AR_IID_VOICE_TX_SS,  1, 1 };
		} else {
			all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_PCM_CNV, AR_IID_VOICE_TX_CNV, 1, 1 };
			all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_MFC,     AR_IID_VOICE_TX_MFC, 1, 1 };
		}
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_PH_ENC,     AR_IID_VOICE_ENC,     1, 1 };
		all_mods[nmods++] = (struct ar_mod_desc){ AR_MOD_MAILBOX_TX, AR_IID_VOICE_TX_MBOX, 1, 0 };
	}
	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_PROP);
	ar_put32(&w, nmods);
	for (unsigned i = 0; i < nmods; i++) {
		ar_put32(&w, all_mods[i].iid);
		ar_put32(&w, 1u);
		ar_put32(&w, PROP_PORT_INFO);
		ar_put32(&w, 8u);
		ar_put32(&w, all_mods[i].ins);
		ar_put32(&w, all_mods[i].outs);
	}
	ar_param_end(&w, at);

	/* 5. Module data connections */
	struct ar_port_link_desc links[24];
	unsigned nlinks = 0;
	links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_RX_MBOX, 3u, AR_IID_VOICE_DEC,    2u };
	links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_DEC,     1u, AR_IID_VOICE_RX_MFC, 2u };
	uint32_t rx_tail = AR_IID_VOICE_RX_MFC;
	if (use_rx_cnv) {
		links[nlinks++] = (struct ar_port_link_desc){ rx_tail, 1u, AR_IID_VOICE_RX_CNV, 2u };
		rx_tail = AR_IID_VOICE_RX_CNV;
	}
	if (with_rx_slip) {
		links[nlinks++] = (struct ar_port_link_desc){ rx_tail, 1u, AR_IID_VOICE_RX_SLIP, 2u };
		rx_tail = AR_IID_VOICE_RX_SLIP;
	}
	if (use_rx_trm) {
		links[nlinks++] = (struct ar_port_link_desc){ rx_tail, 1u, AR_IID_VOICE_TRM, 2u };
		rx_tail = AR_IID_VOICE_TRM;
	}
	if (use_rx_tap) {
		/* SPLITTER 输出口 1 -> 主路扬声器，输出口 3 -> 旁路监听 RD_SHMEM (对齐 ACDB 奇偶口规范) */
		links[nlinks++] = (struct ar_port_link_desc){ rx_tail,                 1u, AR_IID_VOICE_RX_SPLIT,   2u };
		links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_RX_SPLIT,   1u, AR_IID_SPEAKER_I2S,      2u };
		links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_RX_SPLIT,   3u, AR_IID_VOICE_RX_TAP_ENC, 2u };
		links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_RX_TAP_ENC, 1u, AR_IID_VOICE_RX_TAP_SHM, 2u };
	} else {
		links[nlinks++] = (struct ar_port_link_desc){ rx_tail, 1u, AR_IID_SPEAKER_I2S, 2u };
	}
	if (has_mic_be) {
		uint32_t tx_src_iid = AR_IID_MIC_DMA;
		if (use_tx_tap) {
			links[nlinks++] = (struct ar_port_link_desc){ AR_IID_MIC_DMA,          1u, AR_IID_VOICE_TX_SPLIT,   2u };
			links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_TX_SPLIT,   3u, AR_IID_VOICE_TX_TAP_ENC, 2u };
			links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_TX_TAP_ENC, 1u, AR_IID_VOICE_TX_TAP_SHM, 2u };
			tx_src_iid = AR_IID_VOICE_TX_SPLIT;
		}
		if (use_ss) {
			if (use_tx_slip) {
				links[nlinks++] = (struct ar_port_link_desc){ tx_src_iid,           1u, AR_IID_VOICE_TX_SLIP, 2u };
				links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_TX_SLIP, 1u, AR_IID_VOICE_TX_MFC,  2u };
			} else {
				links[nlinks++] = (struct ar_port_link_desc){ tx_src_iid,           1u, AR_IID_VOICE_TX_MFC,  2u };
			}
			links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_TX_MFC, 1u, AR_IID_VOICE_TX_SS,  2u };
			links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_TX_SS,  1u, AR_IID_VOICE_ENC,    2u };
		} else {
			links[nlinks++] = (struct ar_port_link_desc){ tx_src_iid,          1u, AR_IID_VOICE_TX_CNV, 2u };
			links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_TX_CNV, 1u, AR_IID_VOICE_TX_MFC, 2u };
			links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_TX_MFC, 1u, AR_IID_VOICE_ENC,    2u };
		}
		links[nlinks++] = (struct ar_port_link_desc){ AR_IID_VOICE_ENC, 1u, AR_IID_VOICE_TX_MBOX, 4u };
	}
	at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_CONN);
	ar_put32(&w, nlinks);
	for (unsigned i = 0; i < nlinks; i++) {
		ar_put32(&w, links[i].from_iid);
		ar_put32(&w, links[i].from_port);
		ar_put32(&w, links[i].to_iid);
		ar_put32(&w, links[i].to_port);
	}
	ar_param_end(&w, at);

	/* 5b. IMCL 控制链 (0x08001061):
	 *     - 0x08001089 (MODULE_INSTANCE_INFO): HW_EP <-> MAILBOX 双向绑定
	 *     - 0x080010C2 (TIMER_DRIFT_INFO): 严格经 SAMPLE_SLIP (0xC0000001 上游 / 0xC0000003 下游) 桥接 */
	const bool en_rx_drift = with_rx_slip && ((ctrl_links_mask & 4u) != 0);
	const bool en_tx_drift = use_tx_slip && ((ctrl_links_mask & 8u) != 0);
	uint32_t nctrl = 0;
	if (ctrl_links_mask & 1u) nctrl += 1u;
	if (has_mic_be && (ctrl_links_mask & 2u)) nctrl += 1u;
	if (en_rx_drift) nctrl += 2u;
	if (en_tx_drift) nctrl += 2u;
	if (nctrl > 0) {
		at = ar_param_begin(&w, AR_APM_IID, PARAM_MODULE_CTRL_LINK_CFG);
		ar_put32(&w, nctrl);
		if (ctrl_links_mask & 1u) {
			ar_put32(&w, AR_IID_SPEAKER_I2S);   ar_put32(&w, 0x80000000u);
			ar_put32(&w, AR_IID_VOICE_RX_MBOX); ar_put32(&w, 0x80000000u);
			ar_put32(&w, 2u);
			ar_put32(&w, PROP_CTRL_LINK_INTENT_LIST); ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, INTENT_ID_MODULE_INSTANCE_INFO);
			ar_put32(&w, PROP_CTRL_LINK_PEER_DOMAIN); ar_put32(&w, 4u); ar_put32(&w, 1u);
		}
		if (has_mic_be && (ctrl_links_mask & 2u)) {
			ar_put32(&w, AR_IID_MIC_DMA);       ar_put32(&w, 0x80000000u);
			ar_put32(&w, AR_IID_VOICE_TX_MBOX); ar_put32(&w, 0x80000001u);
			ar_put32(&w, 2u);
			ar_put32(&w, PROP_CTRL_LINK_INTENT_LIST); ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, INTENT_ID_MODULE_INSTANCE_INFO);
			ar_put32(&w, PROP_CTRL_LINK_PEER_DOMAIN); ar_put32(&w, 4u); ar_put32(&w, 1u);
		}
		if (en_rx_drift) {
			/* RX 上游 VFR drift: MAILBOX_RX:0x80000004 <-> RX_SLIP:0xC0000001 */
			ar_put32(&w, AR_IID_VOICE_RX_MBOX); ar_put32(&w, 0x80000004u);
			ar_put32(&w, AR_IID_VOICE_RX_SLIP); ar_put32(&w, 0xC0000001u);
			ar_put32(&w, 2u);
			ar_put32(&w, PROP_CTRL_LINK_INTENT_LIST); ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, INTENT_ID_TIMER_DRIFT_INFO);
			ar_put32(&w, PROP_CTRL_LINK_PEER_DOMAIN); ar_put32(&w, 4u); ar_put32(&w, 1u);
			/* RX 下游 HW_EP drift: SPEAKER_I2S:0x80000001 <-> RX_SLIP:0xC0000003 */
			ar_put32(&w, AR_IID_SPEAKER_I2S);   ar_put32(&w, 0x80000001u);
			ar_put32(&w, AR_IID_VOICE_RX_SLIP); ar_put32(&w, 0xC0000003u);
			ar_put32(&w, 2u);
			ar_put32(&w, PROP_CTRL_LINK_INTENT_LIST); ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, INTENT_ID_TIMER_DRIFT_INFO);
			ar_put32(&w, PROP_CTRL_LINK_PEER_DOMAIN); ar_put32(&w, 4u); ar_put32(&w, 1u);
		}
		if (en_tx_drift) {
			/* TX 上游 MIC drift: TX_SLIP:0xC0000001 <-> MIC_DMA:0x80000001 */
			ar_put32(&w, AR_IID_VOICE_TX_SLIP); ar_put32(&w, 0xC0000001u);
			ar_put32(&w, AR_IID_MIC_DMA);       ar_put32(&w, 0x80000001u);
			ar_put32(&w, 2u);
			ar_put32(&w, PROP_CTRL_LINK_INTENT_LIST); ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, INTENT_ID_TIMER_DRIFT_INFO);
			ar_put32(&w, PROP_CTRL_LINK_PEER_DOMAIN); ar_put32(&w, 4u); ar_put32(&w, 1u);
			/* TX 下游 VFR drift: TX_SLIP:0xC0000003 <-> MAILBOX_TX:0x80000000 */
			ar_put32(&w, AR_IID_VOICE_TX_SLIP); ar_put32(&w, 0xC0000003u);
			ar_put32(&w, AR_IID_VOICE_TX_MBOX); ar_put32(&w, 0x80000000u);
			ar_put32(&w, 2u);
			ar_put32(&w, PROP_CTRL_LINK_INTENT_LIST); ar_put32(&w, 8u); ar_put32(&w, 1u); ar_put32(&w, INTENT_ID_TIMER_DRIFT_INFO);
			ar_put32(&w, PROP_CTRL_LINK_PEER_DOMAIN); ar_put32(&w, 4u); ar_put32(&w, 1u);
		}
		ar_param_end(&w, at);
	}

	/* 6. VCPM_PARAM_ID_VOICE_CONFIG (miid=4): 注册 Stream + [RX_TRM] + [TX SMART_SYNC] 标签 */
	uint32_t vcpm_nsgs = 1u + (trm_vcpm ? 1u : 0u) + (has_mic_be ? (use_ss ? 2u : 1u) : 0u);
	at = ar_param_begin(&w, AR_VCPM_IID, PARAM_VCPM_VOICE_CFG);
	ar_put32(&w, vcpm_nsgs);
	ar_put32(&w, AR_SG_VOICE_RX);
	ar_put32(&w, 1u);
	ar_put32(&w, VCPM_PROP_TAG_INFO);
	ar_put32(&w, 4u + 2u * 8u);
	ar_put32(&w, 2u);
	ar_put32(&w, VCPM_TAG_DECODER);    ar_put32(&w, AR_IID_VOICE_DEC);
	ar_put32(&w, VCPM_TAG_RX_MAILBOX); ar_put32(&w, AR_IID_VOICE_RX_MBOX);
	if (trm_vcpm) {
		ar_put32(&w, AR_SG_VOICE_RX_TRM);
		ar_put32(&w, 1u);
		ar_put32(&w, VCPM_PROP_TAG_INFO);
		ar_put32(&w, 4u + 1u * 8u);
		ar_put32(&w, 1u);
		ar_put32(&w, VCPM_TAG_RX_TRM); ar_put32(&w, AR_IID_VOICE_TRM);
	}
	if (has_mic_be) {
		ar_put32(&w, AR_SG_VOICE_TX);
		ar_put32(&w, 1u);
		ar_put32(&w, VCPM_PROP_TAG_INFO);
		ar_put32(&w, 4u + 2u * 8u);
		ar_put32(&w, 2u);
		ar_put32(&w, VCPM_TAG_ENCODER);    ar_put32(&w, AR_IID_VOICE_ENC);
		ar_put32(&w, VCPM_TAG_TX_MAILBOX); ar_put32(&w, AR_IID_VOICE_TX_MBOX);
		if (use_ss) {
			ar_put32(&w, AR_SG_VOICE_TX_SS);
			ar_put32(&w, 1u);
			ar_put32(&w, VCPM_PROP_TAG_INFO);
			ar_put32(&w, 4u + 1u * 8u);
			ar_put32(&w, 1u);
			ar_put32(&w, VCPM_TAG_TX_SMART_SYNC); ar_put32(&w, AR_IID_VOICE_TX_SS);
		}
	}
	ar_param_end(&w, at);

	if (w.bad || w.n == 0) {
		return false;
	}
	dcache_clean(oob, w.n);

	/* 发送 40 字节 Out-of-Band AR_OP_GRAPH_OPEN GPR 包，载荷位于已映射的 fa.dsp_addr */
	uint8_t b[GPR_MAX_PACKET];
	struct ar_writer g;
	ar_begin(&g, b, sizeof(b), AR_APM_IID, ++fa.gpr_token, AR_OP_GRAPH_OPEN);
	ar_put32(&g, (uint32_t)fa.dsp_addr);
	ar_put32(&g, (uint32_t)(fa.dsp_addr >> 32));
	ar_put32(&g, fa.mem_handle);
	ar_put32(&g, w.n);
	uint32_t gn = ar_finish(&g);
	bool ok = (gn > 0) && fa_ar_cmd(b, gn, AR_OP_GRAPH_OPEN);
	printf("fuxi-voice: OOB GRAPH_OPEN (hw_be=%d rx_slip=%d tx_slip=%d ss=%d mic=%d ctrl=%#x nctrl=%u oob_len=%u rx_tap=%d tx_tap=%d trm=%u) -> %s (status=%#x)\n",
	    (int)include_hw_be, (int)with_rx_slip, (int)use_tx_slip, (int)use_ss, (int)has_mic_be,
	    ctrl_links_mask, nctrl, w.n, (int)use_rx_tap, (int)use_tx_tap, use_rx_trm ? trm_mode : 0u,
	    ok ? "OK" : "FAIL", fa.last_status);
	return ok;
}

static uint32_t
ar_build_sg_list_cmd(uint8_t *out, uint32_t cap, uint32_t token, uint32_t opcode, const uint32_t *sgs, unsigned nsgs)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, opcode);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, AR_APM_IID, PARAM_SG_LIST);
	ar_put32(&w, nsgs);
	for (unsigned i = 0; i < nsgs; i++) {
		ar_put32(&w, sgs[i]);
	}
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

/* 独立 SET_CFG(VCPM_PARAM_ID_VSID)：严格按 SessionAlsaVoice.cpp & apm_proxy_vcpm_utils.c 先绑定 VSID 后再发 TX_CH_INFO/CAL_KEYS */
static uint32_t
ar_build_config_voice_vsid(uint8_t *out, uint32_t cap, uint32_t token, uint32_t vsid)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, AR_VCPM_IID, PARAM_VCPM_VSID);
	ar_put32(&w, vsid);
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

/* 独立发送 VCPM 语音控制参数 (miid=4)：严格对齐原厂 stock_voice_rxtx.txt，绝不与 RX_MFC 模块参数混装 */
static uint32_t
ar_build_config_voice_vcpm_params(uint8_t *out, uint32_t cap, uint32_t token)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);

	uint32_t at = ar_param_begin(&w, AR_VCPM_IID, PARAM_VCPM_TX_CH_INFO);
	ar_put32(&w, VSID_SUB1);
	ar_put32(&w, 1u);
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_VCPM_IID, PARAM_VCPM_NUM_VOL_STEPS);
	ar_put32(&w, VSID_SUB1);
	ar_put32(&w, 5u);
	ar_param_end(&w, at);

	at = ar_param_begin(&w, AR_VCPM_IID, PARAM_VCPM_CAL_KEYS);
	ar_put32(&w, VSID_SUB1);
	ar_put32(&w, 3u);
	/* SessionAlsaVoice.cpp L1435: 0 -> 100% 最大音量，5 -> 0% 静音！ */
	ar_put32(&w, VCPM_CAL_KEY_VOLUME_LEVEL); ar_put32(&w, 0u);
	ar_put32(&w, VCPM_CAL_KEY_VOL_BOOST);    ar_put32(&w, 0u);
	ar_put32(&w, VCPM_CAL_KEY_BWE);          ar_put32(&w, 0u);
	ar_param_end(&w, at);

	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

/* 独立发送纯模块 PARAM_ID_MFC_OUTPUT_MEDIA_FORMAT (0x08001024)，确保准确路由至 SC 容器内 RX_MFC/TX_MFC */
static uint32_t
ar_build_config_voice_mfc(uint8_t *out, uint32_t cap, uint32_t token,
    uint32_t mfc_iid, uint32_t rate, uint16_t channels)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);

	uint32_t at = ar_param_begin(&w, mfc_iid, PARAM_MFC_OUTPUT_MF);
	ar_put32(&w, rate);
	ar_put16(&w, 16u);
	ar_put16(&w, channels);
	for (uint16_t c = 0; c < channels; c++) {
		ar_put16(&w, (uint16_t)(c + 1u));
	}
	ar_param_end_exact(&w, at);

	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

/* 原厂 ACDB VCCD 必发参数：PARAM_ID_MODULE_ENABLE (0x08001026) */
static uint32_t
ar_build_config_mod_enable(uint8_t *out, uint32_t cap, uint32_t token, uint32_t miid, uint32_t enable)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, miid, PARAM_MODULE_ENABLE);
	ar_put32(&w, enable);
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

/* 保留原厂 ACDB 混音系数构建器备查；r387 默认不覆盖 MFC 内置 1ch->2ch 上混规则，避免自定义矩阵静音 */
static uint32_t __attribute__((unused))
ar_build_config_rx_mfc_chmixer(uint8_t *out, uint32_t cap, uint32_t token)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, AR_IID_VOICE_RX_MFC, PARAM_MFC_CHMIXER_COEFF);
	ar_put32(&w, 2u); /* num_rules = 2 */
	/* Rule 1: 1ch [FL=1] -> 2ch [FL=1, FR=2], coeffs=[0x4000, 0x4000], 4B 对齐 (16B) */
	ar_put16(&w, 1u); ar_put16(&w, 2u);
	ar_put16(&w, 1u);
	ar_put16(&w, 1u); ar_put16(&w, 2u);
	ar_put16(&w, 0x4000u); ar_put16(&w, 0x4000u);
	ar_put16(&w, 0u);
	/* Rule 2: 1ch [C=3]  -> 2ch [FL=1, FR=2], coeffs=[0x4000, 0x4000], 4B 对齐 (16B) */
	ar_put16(&w, 1u); ar_put16(&w, 2u);
	ar_put16(&w, 3u);
	ar_put16(&w, 1u); ar_put16(&w, 2u);
	ar_put16(&w, 0x4000u); ar_put16(&w, 0x4000u);
	ar_put16(&w, 0u);
	ar_param_end_exact(&w, at);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static void
fa_voice_probe_vcpm_sg_keys(const char *tag, uint32_t sg_id)
{
	uint8_t b[GPR_MAX_PACKET];
	struct ar_writer w;

	ar_begin(&w, b, sizeof(b), AR_APM_IID, ++fa.gpr_token, AR_OP_GET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, AR_VCPM_IID, PARAM_VCPM_ACTIVE_CAL_KEYS);
	ar_put32(&w, sg_id);
	ar_put32(&w, 8u); /* num_max_ckv_pairs */
	ar_put32(&w, 0u); /* num_ckv_pairs */
	for (unsigned i = 0; i < 8; i++) {
		ar_put32(&w, 0u);
		ar_put32(&w, 0u);
	}
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	uint32_t n = ar_finish(&w);
	if (n == 0 || !fa_gpr_send(b, n)) {
		return;
	}
	uint64_t end = now_ms() + 300;
	while (now_ms() < end && fa.wanted) {
		uint8_t rbuf[FA_GPR_MSG_MAX];
		uint32_t rlen = 0;
		lck_mtx_lock(&fa_gpr_lock);
		if (fa.gpr_count > 0) {
			struct fa_gpr_msg *m = &fa.gpr_ring[fa.gpr_head];
			rlen = m->length;
			memcpy(rbuf, m->data, rlen);
			fa.gpr_head = (fa.gpr_head + 1u) % FA_GPR_RING_SIZE;
			fa.gpr_count--;
			lck_mtx_unlock(&fa_gpr_lock);
			if (rlen >= GPR_HEADER_BYTES) {
				uint32_t op = ar_le32(rbuf + 20);
				if (op == AR_OP_RSP_GET_CFG || op == GPR_OP_BASIC_RESULT) {
					uint32_t d[12] = { 0 };
					for (unsigned i = 0; i < 12; i++) {
						if (24u + (i + 1u) * 4u <= rlen) {
							d[i] = ar_le32(rbuf + 24u + i * 4u);
						}
					}
					printf("fuxi-voice: VCPM ACTIVE_CAL_KEYS(%s sg=%#x) op=%#x len=%u d=[%#x %#x %#x %#x | %#x %#x %#x %#x | %#x %#x %#x %#x]\n",
					    tag, sg_id, op, rlen,
					    d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11]);
					return;
				}
				if (op == AR_OP_READ_DONE) {
					struct ar_answer ra;
					if (ar_parse_packet(rbuf, rlen, &ra)) {
						fa_voice_rx_tap_poll(&ra);
					}
				}
			}
			continue;
		}
		lck_mtx_unlock(&fa_gpr_lock);
		sleep_ms(20);
	}
	printf("fuxi-voice: VCPM ACTIVE_CAL_KEYS(%s sg=%#x) timeout\n", tag, sg_id);
}

static uint32_t
fa_voice_probe_mod_param(const char *tag, uint32_t miid, uint32_t param_id, uint32_t nwords)
{
	uint8_t b[GPR_MAX_PACKET];
	struct ar_writer w;

	ar_begin(&w, b, sizeof(b), AR_APM_IID, ++fa.gpr_token, AR_OP_GET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	uint32_t at = ar_param_begin(&w, miid, param_id);
	for (uint32_t i = 0; i < nwords; i++) {
		ar_put32(&w, 0u);
	}
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	uint32_t n = ar_finish(&w);
	if (n == 0 || !fa_gpr_send(b, n)) {
		return 0xffffffffu;
	}
	uint64_t end = now_ms() + 250;
	while (now_ms() < end && fa.wanted) {
		uint8_t rbuf[FA_GPR_MSG_MAX];
		uint32_t rlen = 0;
		lck_mtx_lock(&fa_gpr_lock);
		if (fa.gpr_count > 0) {
			struct fa_gpr_msg *m = &fa.gpr_ring[fa.gpr_head];
			rlen = m->length;
			memcpy(rbuf, m->data, rlen);
			fa.gpr_head = (fa.gpr_head + 1u) % FA_GPR_RING_SIZE;
			fa.gpr_count--;
			lck_mtx_unlock(&fa_gpr_lock);
			if (rlen >= GPR_HEADER_BYTES) {
				uint32_t op = ar_le32(rbuf + 20);
				if (op == AR_OP_RSP_GET_CFG || op == GPR_OP_BASIC_RESULT) {
					uint32_t d[8] = { 0 };
					for (unsigned i = 0; i < 8; i++) {
						if (24u + (i + 1u) * 4u <= rlen) {
							d[i] = ar_le32(rbuf + 24u + i * 4u);
						}
					}
					printf("fuxi-voice: PROBE(%s miid=%#x pid=%#x) op=%#x len=%u d=[%#x %#x %#x %#x | %#x %#x %#x %#x]\n",
					    tag, miid, param_id, op, rlen,
					    d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
					return (op == GPR_OP_BASIC_RESULT) ? d[1] : 0u;
				}
				if (op == AR_OP_READ_DONE) {
					struct ar_answer ra;
					if (ar_parse_packet(rbuf, rlen, &ra)) {
						fa_voice_rx_tap_poll(&ra);
					}
				}
			}
			continue;
		}
		lck_mtx_unlock(&fa_gpr_lock);
		sleep_ms(15);
	}
	return 0xfffffffeu;
}

static void
fa_voice_probe_vcpm_active_keys(void)
{
	fa_voice_probe_vcpm_sg_keys("RX", AR_SG_VOICE_RX);
	if (fa_voice_rx_trm_open) {
		fa_voice_probe_vcpm_sg_keys("RX_TRM", AR_SG_VOICE_RX_TRM);
	}
	if (fa_voice_tx_open) {
		fa_voice_probe_vcpm_sg_keys("TX", AR_SG_VOICE_TX);
	}
	(void)fa_voice_probe_mod_param("MBOX_RX_CFG", AR_IID_VOICE_RX_MBOX, PARAM_MAILBOX_CFG, 4u);
	fa_voice_ph_dec_st = (int)fa_voice_probe_mod_param("PH_DEC_REAL", AR_IID_VOICE_DEC, PARAM_REAL_MODULE_ID, 2u);
	if (fa_voice_tx_open) {
		(void)fa_voice_probe_mod_param("MBOX_TX_CFG", AR_IID_VOICE_TX_MBOX, PARAM_MAILBOX_CFG, 4u);
		fa_voice_ph_enc_st = (int)fa_voice_probe_mod_param("PH_ENC_REAL", AR_IID_VOICE_ENC, PARAM_REAL_MODULE_ID, 2u);
	}
}

static uint32_t
ar_build_voice_rx_tap_cfg(uint8_t *out, uint32_t cap, uint32_t token, bool with_cnv, bool with_tap)
{
	struct ar_writer w;

	if (!with_cnv && !with_tap) {
		return 0;
	}
	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	if (with_cnv) {
		ar_put_pcm_out(&w, AR_IID_VOICE_RX_CNV, DEINTERLEAVED_UNPACKED);
	}
	if (with_tap) {
		ar_put_pcm_out(&w, AR_IID_VOICE_RX_TAP_ENC, INTERLEAVED);
		uint32_t at = ar_param_begin(&w, AR_IID_VOICE_RX_TAP_SHM, PARAM_RD_SHMEM_CFG);
		ar_put32(&w, 1u); /* num_frames_per_buffer */
		ar_put32(&w, 0u); /* metadata_control_flags */
		ar_param_end(&w, at);
	}
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static uint32_t
ar_build_voice_tx_tap_cfg(uint8_t *out, uint32_t cap, uint32_t token)
{
	struct ar_writer w;

	ar_begin(&w, out, cap, AR_APM_IID, token, AR_OP_SET_CFG);
	uint32_t cmd = ar_cmd_start(&w);
	ar_put_pcm_out_mono(&w, AR_IID_VOICE_TX_TAP_ENC, INTERLEAVED);
	uint32_t at = ar_param_begin(&w, AR_IID_VOICE_TX_TAP_SHM, PARAM_RD_SHMEM_CFG);
	ar_put32(&w, 1u); /* num_frames_per_buffer */
	ar_put32(&w, 0u); /* metadata_control_flags */
	ar_param_end(&w, at);
	ar_cmd_end(&w, cmd);
	return ar_finish(&w);
}

static bool
fa_voice_rx_tap_submit(uint32_t slot)
{
	if (!fa_voice_rx_tap_open || fa_voice_tap_stopping || !fa.wanted || !hakios_adsp_gpr_up() ||
	    fa.dma_va == NULL || fa.mem_handle == 0 || fa_voice_tap_sent >= fa_voice_rx_tap_limit) {
		return false;
	}
	uint8_t b[GPR_MAX_PACKET];
	uint32_t off = FA_VOICE_RX_TAP_DMA_OFF + (slot % FA_VOICE_TAP_SLOTS) * FA_VOICE_TAP_SLOT_STRIDE;
	uint8_t *dst = fa.dma_va + off;
	uint32_t bytes = FA_PERIOD_BYTES; /* 480 frames * 2ch * 2B = 1920B (10ms) */

	bzero(dst, bytes);
	dcache_clean(dst, bytes);
	struct ar_writer w;
	ar_begin(&w, b, sizeof(b), AR_IID_VOICE_RX_TAP_SHM, ++fa.gpr_token, AR_OP_READ);
	ar_put32(&w, (uint32_t)(fa.dsp_addr + off));
	ar_put32(&w, (uint32_t)((fa.dsp_addr + off) >> 32));
	ar_put32(&w, fa.mem_handle);
	ar_put32(&w, bytes);
	ar_put32(&w, 0u); ar_put32(&w, 0u); ar_put32(&w, 0u); ar_put32(&w, 0u);
	uint32_t n = ar_finish(&w);
	if (n == 0 || !fa_gpr_send(b, n)) {
		return false;
	}
	fa_voice_tap_sent++;
	fa_voice_tap_in_flight++;
	return true;
}

static bool
fa_voice_tx_tap_submit(uint32_t slot)
{
	if (!fa_voice_tx_tap_open || fa_voice_tap_stopping || !fa.wanted || !hakios_adsp_gpr_up() ||
	    fa.dma_va == NULL || fa.mem_handle == 0 || fa_voice_tx_tap_sent >= fa_voice_tx_tap_limit) {
		return false;
	}
	uint8_t b[GPR_MAX_PACKET];
	uint32_t off = FA_VOICE_TX_TAP_DMA_OFF + (slot % FA_VOICE_TAP_SLOTS) * FA_VOICE_TAP_SLOT_STRIDE;
	uint8_t *dst = fa.dma_va + off;
	uint32_t bytes = FA_MIC_PERIOD_BYTES; /* 960 frames * 1ch * 2B = 1920B (20ms) */

	bzero(dst, bytes);
	dcache_clean(dst, bytes);
	struct ar_writer w;
	ar_begin(&w, b, sizeof(b), AR_IID_VOICE_TX_TAP_SHM, ++fa.gpr_token, AR_OP_READ);
	ar_put32(&w, (uint32_t)(fa.dsp_addr + off));
	ar_put32(&w, (uint32_t)((fa.dsp_addr + off) >> 32));
	ar_put32(&w, fa.mem_handle);
	ar_put32(&w, bytes);
	ar_put32(&w, 0u); ar_put32(&w, 0u); ar_put32(&w, 0u); ar_put32(&w, 0u);
	uint32_t n = ar_finish(&w);
	if (n == 0 || !fa_gpr_send(b, n)) {
		return false;
	}
	fa_voice_tx_tap_sent++;
	fa_voice_tx_tap_in_flight++;
	return true;
}

static void
fa_voice_rx_tap_poll(const struct ar_answer *a)
{
	if ((!fa_voice_rx_tap_open && !fa_voice_tx_tap_open) || !fa_voice_audio_active) {
		return;
	}
	if (a != NULL && a->opcode == AR_OP_READ_DONE) {
		uint32_t rx_base = (uint32_t)(fa.dsp_addr + FA_VOICE_RX_TAP_DMA_OFF);
		uint32_t tx_base = (uint32_t)(fa.dsp_addr + FA_VOICE_TX_TAP_DMA_OFF);
		uint32_t span = FA_VOICE_TAP_SLOTS * FA_VOICE_TAP_SLOT_STRIDE;
		bool is_tx = fa_voice_tx_tap_open && ((uint32_t)(a->addr_lsw - tx_base) < span);
		if (is_tx) {
			if (fa_voice_tx_tap_in_flight > 0) {
				fa_voice_tx_tap_in_flight--;
			}
			fa_voice_tx_tap_reads++;
			if (a->status == 0 && fa.dma_va != NULL && a->data_size >= 4u) {
				uint32_t slot = (uint32_t)(a->addr_lsw - tx_base) / FA_VOICE_TAP_SLOT_STRIDE;
				uint8_t *buf = fa.dma_va + FA_VOICE_TX_TAP_DMA_OFF + slot * FA_VOICE_TAP_SLOT_STRIDE;
				uint32_t got = a->data_size < FA_MIC_PERIOD_BYTES ? a->data_size : FA_MIC_PERIOD_BYTES;
				dcache_inval(buf, got);
				const int16_t *s = (const int16_t *)buf;
				uint32_t nsamp = got / 2u;
				uint32_t peak = 0, zcr = 0;
				int64_t sum = 0;
				uint64_t sq = 0;
				int16_t prev = 0;
				for (uint32_t i = 0; i < nsamp; i++) {
					int32_t v = s[i];
					uint32_t av = (uint32_t)(v < 0 ? -v : v);
					if (av > peak) peak = av;
					if ((prev < 0 && v > 0) || (prev > 0 && v < 0)) zcr++;
					prev = (int16_t)v;
					sum += v;
					sq += (uint64_t)av * (uint64_t)av;
				}
				if ((int)peak > fa_voice_tx_pcm_peak) {
					fa_voice_tx_pcm_peak = (int)peak;
				}
				if (fa_voice_tx_tap_logged < 10u && (fa_voice_tx_tap_reads == 1 || fa_voice_tx_tap_reads == 10 ||
				    fa_voice_tx_tap_reads == 50 || fa_voice_tx_tap_reads == 150 || fa_voice_tx_tap_reads == 400 ||
				    (peak > 500u && fa_voice_tx_tap_logged < 5u))) {
					fa_voice_tx_tap_logged++;
					printf("fuxi-voice: TX_TAP #%d bytes=%u peak=%u max_peak=%d mean=%lld mean_sq=%llu zcr=%u s=[%d %d %d %d]\n",
					    fa_voice_tx_tap_reads, got, peak, fa_voice_tx_pcm_peak,
					    nsamp ? (sum / (int64_t)nsamp) : 0LL,
					    nsamp ? (sq / nsamp) : 0ULL, zcr,
					    nsamp > 0 ? s[0] : 0, nsamp > 1 ? s[1] : 0, nsamp > 2 ? s[2] : 0, nsamp > 3 ? s[3] : 0);
				}
			} else if (a->status != 0 && fa_voice_tx_tap_logged < 10u) {
				fa_voice_tx_tap_logged++;
				printf("fuxi-voice: TX_TAP #%d err status=%#x size=%u\n", fa_voice_tx_tap_reads, a->status, a->data_size);
			}
		} else if (fa_voice_rx_tap_open) {
			if (fa_voice_tap_in_flight > 0) {
				fa_voice_tap_in_flight--;
			}
			fa_voice_rx_tap_reads++;
			if (a->status == 0 && fa.dma_va != NULL && a->data_size >= 4u) {
				uint32_t rel = a->addr_lsw - rx_base;
				uint32_t slot = (rel < span)
				    ? (rel / FA_VOICE_TAP_SLOT_STRIDE)
				    : ((uint32_t)(fa_voice_rx_tap_reads - 1) % FA_VOICE_TAP_SLOTS);
				uint8_t *buf = fa.dma_va + FA_VOICE_RX_TAP_DMA_OFF + slot * FA_VOICE_TAP_SLOT_STRIDE;
				uint32_t got = a->data_size < FA_PERIOD_BYTES ? a->data_size : FA_PERIOD_BYTES;
				dcache_inval(buf, got);
				const int16_t *s = (const int16_t *)buf;
				uint32_t nsamp = got / 2u;
				uint32_t l_peak = 0, r_peak = 0, zcr = 0;
				uint64_t sq = 0;
				int16_t prev_l = 0;
				for (uint32_t i = 0; i < nsamp; i++) {
					int32_t v = s[i];
					uint32_t av = (uint32_t)(v < 0 ? -v : v);
					if ((i & 1u) == 0u) {
						if (av > l_peak) l_peak = av;
						if ((prev_l < 0 && v > 0) || (prev_l > 0 && v < 0)) zcr++;
						prev_l = (int16_t)v;
					} else {
						if (av > r_peak) r_peak = av;
					}
					sq += (uint64_t)av * (uint64_t)av;
				}
				uint32_t peak = l_peak > r_peak ? l_peak : r_peak;
				bool new_peak = ((int)peak > fa_voice_rx_pcm_peak);
				if ((int)l_peak > fa_voice_rx_l_peak) {
					fa_voice_rx_l_peak = (int)l_peak;
				}
				if ((int)r_peak > fa_voice_rx_r_peak) {
					fa_voice_rx_r_peak = (int)r_peak;
				}
				if (new_peak) {
					fa_voice_rx_pcm_peak = (int)peak;
				}
				if (fa_voice_tap_logged < 20u && (fa_voice_rx_tap_reads == 1 || fa_voice_rx_tap_reads == 5 ||
				    fa_voice_rx_tap_reads == 20 || fa_voice_rx_tap_reads == 50 ||
				    fa_voice_rx_tap_reads == 150 || fa_voice_rx_tap_reads == 300 ||
				    fa_voice_rx_tap_reads == 500 || fa_voice_rx_tap_reads == 800 ||
				    fa_voice_rx_tap_reads == 1200 || (new_peak && peak > 50u))) {
					fa_voice_tap_logged++;
					printf("fuxi-voice: RX_TAP #%d bytes=%u l_peak=%u r_peak=%u max_l=%d max_r=%d mean_sq=%llu zcr=%u s=[%d %d %d %d]\n",
					    fa_voice_rx_tap_reads, got, l_peak, r_peak, fa_voice_rx_l_peak, fa_voice_rx_r_peak,
					    nsamp ? (sq / nsamp) : 0ULL, zcr,
					    nsamp > 0 ? s[0] : 0, nsamp > 1 ? s[1] : 0, nsamp > 2 ? s[2] : 0, nsamp > 3 ? s[3] : 0);
				}
			} else if (a->status != 0 && fa_voice_tap_logged < 20u) {
				fa_voice_tap_logged++;
				printf("fuxi-voice: RX_TAP #%d err status=%#x size=%u\n", fa_voice_rx_tap_reads, a->status, a->data_size);
			}
		}
	}
	/* 仅在有界窗口内续发 AR_OP_READ（接通后自动延长至 +1500/+250 帧），采满后自收口使 in_flight=0，严防关机/unmap 残留 */
	while (!fa_voice_tap_stopping && fa.wanted && hakios_adsp_gpr_up() &&
	    fa_voice_rx_tap_open && fa_voice_tap_in_flight < FA_VOICE_TAP_SLOTS &&
	    fa_voice_tap_sent < fa_voice_rx_tap_limit) {
		if (!fa_voice_rx_tap_submit(fa_voice_tap_sent)) {
			break;
		}
	}
	while (!fa_voice_tap_stopping && fa.wanted && hakios_adsp_gpr_up() &&
	    fa_voice_tx_tap_open && fa_voice_tx_tap_in_flight < FA_VOICE_TAP_SLOTS &&
	    fa_voice_tx_tap_sent < fa_voice_tx_tap_limit) {
		if (!fa_voice_tx_tap_submit(fa_voice_tx_tap_sent)) {
			break;
		}
	}
	if (!fa_voice_tap_done_logged && !fa_voice_tap_stopping &&
	    (!fa_voice_rx_tap_open || (fa_voice_tap_sent >= fa_voice_rx_tap_limit && fa_voice_tap_in_flight == 0)) &&
	    (!fa_voice_tx_tap_open || (fa_voice_tx_tap_sent >= fa_voice_tx_tap_limit && fa_voice_tx_tap_in_flight == 0))) {
		fa_voice_tap_done_logged = true;
		printf("fuxi-voice: TAP window done (rx_reads=%d rx_peak=%d l_peak=%d r_peak=%d tx_reads=%d tx_peak=%d inflight=%u/%u)\n",
		    fa_voice_rx_tap_reads, fa_voice_rx_pcm_peak, fa_voice_rx_l_peak, fa_voice_rx_r_peak,
		    fa_voice_tx_tap_reads, fa_voice_tx_pcm_peak,
		    fa_voice_tap_in_flight, fa_voice_tx_tap_in_flight);
	}
}

static void
fa_voice_reopen_media_play(void)
{
	if (!fa_voice_play_suspended && !fa_voice_spk_be_voice) {
		return;
	}
	uint8_t b[GPR_MAX_PACKET];
	bool spk_ok = true;
	if (fa_voice_spk_be_voice) {
		static const struct ar_mod_desc spk_mods[] = {
			{ AR_MOD_I2S_SINK, AR_IID_SPEAKER_I2S, 1, 0 },
		};
		uint32_t sn = ar_build_graph_open(b, sizeof(b), ++fa.gpr_token, AR_SG_SPEAKER, DIR_TX, spk_mods, 1, NULL, 0);
		spk_ok = fa_ar_cmd(b, sn, AR_OP_GRAPH_OPEN) &&
		    fa_ar_cmd(b, ar_build_config_speaker(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
		fa_voice_spk_be_voice = false;
		printf("fuxi-voice: restored media speaker BE AR_SG_SPEAKER -> %s (status=%#x)\n",
		    spk_ok ? "OK" : "FAIL", fa.last_status);
	}
	if (!fa_voice_play_suspended) {
		return;
	}
	static const struct ar_mod_desc play_mods[] = {
		{ AR_MOD_WR_SHMEM, AR_IID_PLAY_SHMEM, 0, 1 },
		{ AR_MOD_PCM_DEC,  AR_IID_PLAY_DEC,   1, 1 },
		{ AR_MOD_PCM_CNV,  AR_IID_PLAY_CNV,   1, 1 },
	};
	static const struct ar_link_desc play_links[] = {
		{ AR_IID_PLAY_SHMEM, AR_IID_PLAY_DEC },
		{ AR_IID_PLAY_DEC,   AR_IID_PLAY_CNV },
		{ AR_IID_PLAY_CNV,   AR_IID_SPEAKER_I2S },
	};
	uint32_t n = ar_build_graph_open(b, sizeof(b), ++fa.gpr_token, AR_SG_PLAY, DIR_RX, play_mods, 3, play_links, 3);
	bool ok = spk_ok && fa_ar_cmd(b, n, AR_OP_GRAPH_OPEN) &&
	    fa_ar_cmd(b, ar_build_config_stream(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG) &&
	    fa_ar_cmd(b, ar_build_config_shmem(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
	fa_voice_play_suspended = false;
	printf("fuxi-voice: restored media playback graph AR_SG_PLAY -> %s (status=%#x)\n",
	    ok ? "OK" : "FAIL", fa.last_status);
}

static void
fa_voice_reopen_mic_fe(void)
{
	if (!fa_voice_mic_suspended && !fa_voice_mic_be_voice) {
		return;
	}
	uint8_t b[GPR_MAX_PACKET];
	bool be_ok = true;
	if (fa_voice_mic_be_voice) {
		static const struct ar_mod_desc be_mods[] = {
			{ AR_MOD_CODEC_DMA_SRC, AR_IID_MIC_DMA, 0, 1 },
		};
		uint32_t bn = ar_build_graph_open_ex(b, sizeof(b), ++fa.gpr_token, AR_SG_MIC_BE, DIR_TX, SCENARIO_RECORD, be_mods, 1, NULL, 0);
		be_ok = fa_ar_cmd(b, bn, AR_OP_GRAPH_OPEN) &&
		    fa_ar_cmd(b, ar_build_config_mic_be(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
		fa_voice_mic_be_voice = false;
		printf("fuxi-voice: restored media mic BE AR_SG_MIC_BE -> %s (status=%#x)\n",
		    be_ok ? "OK" : "FAIL", fa.last_status);
	}
	if (!fa_voice_mic_suspended) {
		return;
	}
	static const struct ar_mod_desc fe_mods[] = {
		{ AR_MOD_PCM_CNV,  AR_IID_MIC_CNV,   1, 1 },
		{ AR_MOD_PCM_ENC,  AR_IID_MIC_ENC,   1, 1 },
		{ AR_MOD_RD_SHMEM, AR_IID_MIC_SHMEM, 1, 0 },
	};
	static const struct ar_link_desc fe_links[] = {
		{ AR_IID_MIC_DMA, AR_IID_MIC_CNV },
		{ AR_IID_MIC_CNV, AR_IID_MIC_ENC },
		{ AR_IID_MIC_ENC, AR_IID_MIC_SHMEM },
	};
	uint32_t n = ar_build_graph_open_ex(b, sizeof(b), ++fa.gpr_token, AR_SG_MIC_FE, DIR_TX, SCENARIO_RECORD, fe_mods, 3, fe_links, 3);
	bool ok = be_ok && fa_ar_cmd(b, n, AR_OP_GRAPH_OPEN) &&
	    fa_ar_cmd(b, ar_build_config_mic_fe(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
	fa_voice_mic_suspended = false;
	printf("fuxi-voice: restored mic capture graph AR_SG_MIC_FE -> %s (status=%#x)\n",
	    ok ? "OK" : "FAIL", fa.last_status);
}

/* 通话态麦克风去直流 HPF + 洪亮清晰增益调节与硬件自检：
 * r385 实测 WCD_ANA_TX_CH1=12 + TX1_VOL_CTL=0x0C 对面已能听到，但存在 32767->-10359 直流偏置且声音偏小；
 * r386 切增益前先静音并启用 TX_MACRO 150Hz 语音高通滤波 (HPF=2) + SEC2 复位 25ms 泄放直流，同时提至模拟 24 dB(16)+数字 +16 dB(0x10) */
static void
fa_voice_mic_apply_gain(bool in_call)
{
	if (!fa_mic.hw_ready || fa_mic.tx_macro.va == 0) {
		return;
	}
	uint8_t ana_gain = in_call ? 16u : 6u;
	uint32_t dig_vol = in_call ? 0x10u : 0x00u;
	if (in_call) {
		swr_rmw(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG0, 0x0fu, 0x01u);
		swr_rmw(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG1, 0x03u, 0x01u);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x3fu, 0x34u); /* 48 kHz + muted + DEC1 clk on */
	}
	if (fa_mic.va_swr.va != 0 && fa_mic.codec_dev != 0) {
		(void)fa_wcd_bits(WCD_ANA_TX_CH1, 0x1fu, ana_gain);
	}
	mmio_wr(fa_mic.tx_macro.va, TX1_VOL_CTL, dig_vol);
	if (in_call) {
		/* 启用 150Hz 语音高通滤波 (bit5..6 = 2) 并脉冲复位 HPF，彻底消灭直流偏置吞噬动态范围 */
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CFG0, 0x60u, 2u << 5);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_SEC2, 0x03u, 0x02u);
		sleep_us(25u);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_SEC2, 0x03u, 0x01u);
		sleep_ms(25u);
		int uplink_muted = (__atomic_load_n(&fa_voice_uplink_mute, __ATOMIC_ACQUIRE) != 0) ? 1 : 0;
		__atomic_store_n(&fa_voice_uplink_mute_dirty, 0, __ATOMIC_RELEASE);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x3fu, uplink_muted ? 0x34u : 0x24u); /* 48 kHz + DEC1 clk on + 可选上行硬件静音 */
		uint8_t micb1_rb = 0, ch1_rb = 0;
		uint32_t swr_st = 0;
		if (fa_mic.va_swr.va != 0) {
			swr_st = mmio_rd(fa_mic.va_swr.va, SWRM_V2_0_LINK_STATUS);
			if (fa_mic.codec_dev != 0) {
				(void)fa_swr_read(fa_mic.codec_dev, WCD_ANA_MICB1, &micb1_rb);
				(void)fa_swr_read(fa_mic.codec_dev, WCD_ANA_TX_CH1, &ch1_rb);
			}
		}
		printf("fuxi-voice: MIC TX1_PATH_CTL enabled+%s -> %#x (vol=%#x cfg0=%#x mux=%#x/%#x wcd_micb1=%#x wcd_ch1=%#x swrm=%#x)\n",
		    uplink_muted ? "muted" : "unmuted",
		    mmio_rd(fa_mic.tx_macro.va, TX1_PATH_CTL),
		    mmio_rd(fa_mic.tx_macro.va, TX1_VOL_CTL),
		    mmio_rd(fa_mic.tx_macro.va, TX1_PATH_CFG0),
		    mmio_rd(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG0),
		    mmio_rd(fa_mic.tx_macro.va, TX_ADC_MUX1_CFG1),
		    micb1_rb, ch1_rb, swr_st);
	} else {
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CTL, 0x10u, 0x00u);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_CFG0, 0x60u, (uint32_t)fa_mic.hpf_saved << 5);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_SEC2, 0x03u, 0x02u);
		sleep_us(25u);
		swr_rmw(fa_mic.tx_macro.va, TX1_PATH_SEC2, 0x03u, 0x01u);
	}
}

/* 在启动后探测间隙持续排空并续发 RX_TAP/TX_TAP，防止死睡期间 SPLITTER 监听支路无 buffer 反压 */
static void
fa_voice_drain_for(uint32_t ms)
{
	uint64_t end = now_ms() + ms;
	while (fa.wanted && now_ms() < end) {
		struct ar_answer a;
		if (fa_next_answer(&a, 20)) {
			if (a.opcode == AR_OP_READ_DONE) {
				fa_voice_rx_tap_poll(&a);
			}
		} else {
			fa_voice_rx_tap_poll(NULL);
		}
	}
}

static void
fa_voice_call_stop_ex(bool reopen_media)
{
	uint8_t b[GPR_MAX_PACKET];

	if (!fa_voice_audio_active && !fa_voice_rx_open && !fa_voice_tx_open) {
		return;
	}
	printf("fuxi-voice: tearing down ADSP Modem Voice graphs (rx=%d tx=%d tap_reads=%d rx_peak=%d rx_l=%d rx_r=%d tx_reads=%d tx_peak=%d reopen=%d)\n",
	    (int)fa_voice_rx_open, (int)fa_voice_tx_open, fa_voice_rx_tap_reads, fa_voice_rx_pcm_peak,
	    fa_voice_rx_l_peak, fa_voice_rx_r_peak,
	    fa_voice_tx_tap_reads, fa_voice_tx_pcm_peak, (int)reopen_media);
	fa_voice_tap_stopping = true;
	fa_power_down_amps();
	fa_voice_mic_apply_gain(false);
	if (hakios_adsp_gpr_up()) {
		/* 严格两阶段拆图铁律：先全量 STOP (TAP -> VOICE -> HW_BE)，仅在 fa.wanted 时排空在飞 READ_DONE 至 in_flight==0，
		 * 再全量 CLOSE (TAP -> VOICE -> HW_BE)，绝不在上下游子图仍处于 STARTED 态时 CLOSE 中间 SPLITTER 子图 */
		uint32_t tap_sgs[2];
		unsigned ntap = 0;
		if (fa_voice_rx_tap_open) tap_sgs[ntap++] = AR_SG_VOICE_RX_TAP;
		if (fa_voice_tx_tap_open) tap_sgs[ntap++] = AR_SG_VOICE_TX_TAP;

		/* 阶段 1: 全量 STOP */
		if (ntap > 0) {
			(void)fa_ar_cmd(b, ar_build_sg_list_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_STOP, tap_sgs, ntap), AR_OP_GRAPH_STOP);
		}
		if (fa_voice_rx_open) {
			(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_STOP, AR_SG_VOICE_RX), AR_OP_GRAPH_STOP);
			if (fa_voice_rx_pp_open) {
				(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_STOP, AR_SG_VOICE_RX_PP), AR_OP_GRAPH_STOP);
			}
			if (fa_voice_rx_trm_open) {
				(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_STOP, AR_SG_VOICE_RX_TRM), AR_OP_GRAPH_STOP);
			}
			(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_STOP, AR_SG_SPEAKER), AR_OP_GRAPH_STOP);
		}
		if (fa_voice_tx_open) {
			if (fa_voice_tx_ss_open) {
				(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_STOP, AR_SG_VOICE_TX_SS), AR_OP_GRAPH_STOP);
			}
			(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_STOP, AR_SG_VOICE_TX), AR_OP_GRAPH_STOP);
			(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_STOP, AR_SG_MIC_BE), AR_OP_GRAPH_STOP);
		}

		/* 仅在正常运行期排空在飞 READ_DONE 至 in_flight==0 (上限 80ms)；关机 fa.wanted=false 时直接跳过 */
		if (fa.wanted && (fa_voice_tap_in_flight > 0 || fa_voice_tx_tap_in_flight > 0)) {
			uint64_t drain_end = now_ms() + 80ULL;
			while (fa.wanted && (fa_voice_tap_in_flight > 0 || fa_voice_tx_tap_in_flight > 0) && now_ms() < drain_end) {
				struct ar_answer da;
				if (fa_next_answer(&da, 15u) && da.opcode == AR_OP_READ_DONE) {
					fa_voice_rx_tap_poll(&da);
				}
			}
		}

		/* 阶段 2: 全量 CLOSE (TAP -> VOICE -> HW_BE) */
		if (ntap > 0) {
			(void)fa_ar_cmd(b, ar_build_sg_list_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, tap_sgs, ntap), AR_OP_GRAPH_CLOSE);
			fa_voice_rx_tap_open = false;
			fa_voice_tx_tap_open = false;
		}
		if (fa_voice_rx_open) {
			if (fa_voice_rx_pp_open) {
				(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_VOICE_RX_PP), AR_OP_GRAPH_CLOSE);
				fa_voice_rx_pp_open = false;
			}
			if (fa_voice_rx_trm_open) {
				(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_VOICE_RX_TRM), AR_OP_GRAPH_CLOSE);
				fa_voice_rx_trm_open = false;
			}
			(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_VOICE_RX), AR_OP_GRAPH_CLOSE);
			if (fa_voice_spk_be_voice) {
				(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER), AR_OP_GRAPH_CLOSE);
			}
			fa_voice_rx_open = false;
			fa_voice_rx_tap_open = false;
		}
		if (fa_voice_tx_open) {
			if (fa_voice_tx_ss_open) {
				(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_VOICE_TX_SS), AR_OP_GRAPH_CLOSE);
				fa_voice_tx_ss_open = false;
			}
			(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_VOICE_TX), AR_OP_GRAPH_CLOSE);
			if (fa_voice_mic_be_voice) {
				(void)fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_MIC_BE), AR_OP_GRAPH_CLOSE);
			}
			fa_voice_tx_open = false;
			fa_voice_tx_tap_open = false;
		}
	} else {
		fa_voice_rx_open = false;
		fa_voice_rx_trm_open = false;
		fa_voice_rx_pp_open = false;
		fa_voice_rx_tap_open = false;
		fa_voice_tx_open = false;
		fa_voice_tx_ss_open = false;
		fa_voice_tx_tap_open = false;
		fa_voice_spk_be_voice = false;
		fa_voice_mic_be_voice = false;
	}
	fa_voice_audio_active = 0;
	fa_voice_tap_stopping = false;
	fa_voice_post_bound = false;
	fa_voice_rx_trm_is_vcpm = false;
	fa_voice_rx_cnv_open = false;
	fa_voice_tap_done_logged = false;
	fa_voice_tap_in_flight = 0;
	fa_voice_tap_sent = 0;
	fa_voice_tx_tap_in_flight = 0;
	fa_voice_tx_tap_sent = 0;
	lck_mtx_lock(&fa_ring_lock);
	fa.pacing.ring_rd = fa.pacing.ring_wr;
	fa.pacing.first_buffered_ms = 0;
	lck_mtx_unlock(&fa_ring_lock);
	if (reopen_media && fa.wanted && hakios_adsp_gpr_up()) {
		fa_voice_reopen_media_play();
		fa_voice_reopen_mic_fe();
	}
	if (!fa_mic.stream_active && __atomic_load_n(&fa_mic.darwin_wants, __ATOMIC_ACQUIRE) == 0u &&
	    hakios_k57_audio_should_mic_power_down(fa_k57_idle_sleep_en, fa_mic.hw_ready,
	    fa_voice_audio_active != 0, __atomic_load_n(&fa_voice_want, __ATOMIC_ACQUIRE) != 0)) {
		if (fa_mic.graphs_open && hakios_adsp_gpr_up()) {
			(void)fa_mic_graphs_op(AR_OP_GRAPH_CLOSE);
			fa_mic.graphs_open = false;
		}
		fa_mic_hw_down();
		fa_mic_prm_off();
		printf("fuxi-audio: r954-k57 voice-end mic-idle hw/prm powered down\n");
	}
}

static void
fa_voice_call_start(void)
{
	static const struct ar_mod_desc rx_mods[] = {
		{ AR_MOD_MAILBOX_RX, AR_IID_VOICE_RX_MBOX, 0, 1 },
		{ AR_MOD_PH_DEC,     AR_IID_VOICE_DEC,     1, 1 },
		{ AR_MOD_MFC,        AR_IID_VOICE_RX_MFC,  1, 1 },
	};
	static const struct ar_port_link_desc rx_links[] = {
		{ AR_IID_VOICE_RX_MBOX, 3u, AR_IID_VOICE_DEC,    2u },
		{ AR_IID_VOICE_DEC,     1u, AR_IID_VOICE_RX_MFC, 2u },
		{ AR_IID_VOICE_RX_MFC,  1u, AR_IID_SPEAKER_I2S,  2u },
	};
	static const struct ar_vcpm_tag_desc rx_tags[] = {
		{ VCPM_TAG_DECODER,    AR_IID_VOICE_DEC },
		{ VCPM_TAG_RX_MAILBOX, AR_IID_VOICE_RX_MBOX },
	};
	static const struct ar_mod_desc tx_mods[] = {
		{ AR_MOD_MFC,        AR_IID_VOICE_TX_MFC,  1, 1 },
		{ AR_MOD_PH_ENC,     AR_IID_VOICE_ENC,     1, 1 },
		{ AR_MOD_MAILBOX_TX, AR_IID_VOICE_TX_MBOX, 1, 0 },
	};
	static const struct ar_port_link_desc tx_links[] = {
		{ AR_IID_MIC_DMA,      1u, AR_IID_VOICE_TX_MFC,  2u },
		{ AR_IID_VOICE_TX_MFC, 1u, AR_IID_VOICE_ENC,     2u },
		{ AR_IID_VOICE_ENC,    1u, AR_IID_VOICE_TX_MBOX, 4u },
	};
	static const struct ar_vcpm_tag_desc tx_tags[] = {
		{ VCPM_TAG_ENCODER,    AR_IID_VOICE_ENC },
		{ VCPM_TAG_TX_MAILBOX, AR_IID_VOICE_TX_MBOX },
	};
	uint8_t b[GPR_MAX_PACKET];
	uint32_t n;

	if (fa_voice_audio_active || !fa.graphs_open || !fa.wanted || !hakios_adsp_gpr_up()) {
		return;
	}
	fa_voice_audio_err = 0;
	fa_voice_rx_pcm_peak = 0;
	fa_voice_rx_l_peak = 0;
	fa_voice_rx_r_peak = 0;
	fa_voice_rx_tap_reads = 0;
	fa_voice_tx_pcm_peak = 0;
	fa_voice_tx_tap_reads = 0;
	fa_voice_ph_dec_st = -1;
	fa_voice_ph_enc_st = -1;
	fa_voice_tap_stopping = false;
	fa_voice_post_bound = false;
	fa_voice_rx_trm_is_vcpm = false;
	fa_voice_rx_cnv_open = false;
	fa_voice_tap_done_logged = false;
	fa_voice_tap_in_flight = 0;
	fa_voice_tap_sent = 0;
	fa_voice_tap_logged = 0;
	fa_voice_rx_tap_limit = FA_VOICE_RX_TAP_MAX_READS;
	fa_voice_tx_tap_in_flight = 0;
	fa_voice_tx_tap_sent = 0;
	fa_voice_tx_tap_logged = 0;
	fa_voice_tx_tap_limit = FA_VOICE_TX_TAP_MAX_READS;

	/* 1. 暂停并关闭媒体前端 AR_SG_PLAY + 媒体后端 AR_SG_SPEAKER (原为 DIR_TX/PLAYBACK)，准备以 SCENARIO_VOICE_CALL+DIR_RX 重开 */
	fa_stop_stream();
	if (fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_PLAY), AR_OP_GRAPH_CLOSE)) {
		fa_voice_play_suspended = true;
	} else {
		printf("fuxi-voice: close AR_SG_PLAY failed (status=%#x)\n", fa.last_status);
		fa_voice_audio_err = (int)fa.last_status;
		return;
	}
	bool closed_spk_be = fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER), AR_OP_GRAPH_CLOSE);
	if (closed_spk_be) {
		fa_voice_spk_be_voice = true;
	}
	if (!fa.wanted || !hakios_adsp_gpr_up()) return;

	bool has_mic_be = false;
	bool closed_mic_be = false;
	if (!fa_mic.hw_ready) {
		(void)fa_mic_hw_up();
	}
	if (!fa_mic.graphs_open) {
		(void)fa_mic_open_graphs();
	}
	if (fa_mic.graphs_open && fa.wanted && hakios_adsp_gpr_up()) {
		fa_mic_stop_stream();
		if (fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_MIC_FE), AR_OP_GRAPH_CLOSE)) {
			fa_voice_mic_suspended = true;
			has_mic_be = true;
			if (closed_spk_be && fa_ar_cmd(b, ar_build_sg_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_CLOSE, AR_SG_MIC_BE), AR_OP_GRAPH_CLOSE)) {
				closed_mic_be = true;
				fa_voice_mic_be_voice = true;
			}
		}
	}
	if (!fa.wanted || !hakios_adsp_gpr_up()) return;

	/* 2. 单条全双工 OOB GRAPH_OPEN（r389 恢复 rx_slip=1 刚需 + 保持 trm=0 + 对齐 ACDB 0xb00001d9 对称 SC 结构）：
	 *    - Tier 1a (首选): RX (GC STREAM: MBOX_RX->PH_DEC; SC PP: RX_MFC->RX_SLIP; 无 TRM) + 6 条全双工 IMCL (ctrl=0xf)
	 *                      + 100% 保持已通关 TX (SC: TX_SLIP->TX_MFC->SMART_SYNC) + 独立非 VCPM 双向 TAP
	 *    - Tier 1b: 剥离双向 TAP，保留 RX SC(RX_MFC->RX_SLIP) + TX SMART_SYNC
	 *    - Tier 1c/1d: 纯 GC RX 兜底降级；严禁在 VCPM 语音容器内塞入 RD_SHMEM */
	bool include_hw = closed_spk_be && (!has_mic_be || closed_mic_be);
	bool used_rx_slip = false;
	uint32_t used_trm_mode = 0;
	bool used_tx_slip = false;
	bool used_ss = false;
	bool used_rx_tap = false;
	bool used_tx_tap = false;
	bool open_ok = false;
	if (include_hw) {
		if (fa_voice_open_full_duplex_oob(true, true, 0u, true, true, true, has_mic_be, has_mic_be, 0xFu)) {
			open_ok = true; used_rx_slip = true; used_trm_mode = 0u; used_tx_slip = has_mic_be; used_ss = has_mic_be;
			used_rx_tap = true; used_tx_tap = has_mic_be;
		} else if (fa_voice_open_full_duplex_oob(true, true, 0u, true, true, false, false, has_mic_be, 0xFu)) {
			open_ok = true; used_rx_slip = true; used_trm_mode = 0u; used_tx_slip = has_mic_be; used_ss = has_mic_be;
		} else if (fa_voice_open_full_duplex_oob(true, false, 0u, true, true, true, has_mic_be, has_mic_be, 0xBu)) {
			open_ok = true; used_rx_slip = false; used_trm_mode = 0u; used_tx_slip = has_mic_be; used_ss = has_mic_be;
			used_rx_tap = true; used_tx_tap = has_mic_be;
		} else if (fa_voice_open_full_duplex_oob(true, false, 0u, true, true, false, false, has_mic_be, 0xBu)) {
			open_ok = true; used_rx_slip = false; used_trm_mode = 0u; used_tx_slip = has_mic_be; used_ss = has_mic_be;
		} else if (has_mic_be && fa_voice_open_full_duplex_oob(true, false, 0u, false, true, false, false, has_mic_be, 0x3u)) {
			open_ok = true; used_rx_slip = false; used_tx_slip = false; used_ss = true;
		} else if (fa_voice_open_full_duplex_oob(true, false, 0u, false, false, false, false, has_mic_be, 0x3u)) {
			open_ok = true; used_rx_slip = false; used_tx_slip = false; used_ss = false;
		} else if (fa_voice_open_full_duplex_oob(true, false, 0u, false, false, false, false, has_mic_be, 0x0u)) {
			open_ok = true; used_rx_slip = false; used_tx_slip = false; used_ss = false;
		}
		if (!open_ok) {
			/* 若硬件端点切入 VOICE_CALL 失败，立即恢复原媒体 SPEAKER/MIC_BE 并降级为仅打开 Stream 子图 */
			include_hw = false;
			if (fa_voice_spk_be_voice) {
				static const struct ar_mod_desc spk_mods[] = {
					{ AR_MOD_I2S_SINK, AR_IID_SPEAKER_I2S, 1, 0 },
				};
				uint32_t sn = ar_build_graph_open(b, sizeof(b), ++fa.gpr_token, AR_SG_SPEAKER, DIR_TX, spk_mods, 1, NULL, 0);
				(void)fa_ar_cmd(b, sn, AR_OP_GRAPH_OPEN);
				(void)fa_ar_cmd(b, ar_build_config_speaker(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
				fa_voice_spk_be_voice = false;
			}
			if (fa_voice_mic_be_voice) {
				static const struct ar_mod_desc be_mods[] = {
					{ AR_MOD_CODEC_DMA_SRC, AR_IID_MIC_DMA, 0, 1 },
				};
				uint32_t bn = ar_build_graph_open_ex(b, sizeof(b), ++fa.gpr_token, AR_SG_MIC_BE, DIR_TX, SCENARIO_RECORD, be_mods, 1, NULL, 0);
				(void)fa_ar_cmd(b, bn, AR_OP_GRAPH_OPEN);
				(void)fa_ar_cmd(b, ar_build_config_mic_be(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
				fa_voice_mic_be_voice = false;
			}
		}
	}
	if (!open_ok) {
		if (fa_voice_open_full_duplex_oob(false, false, 0u, false, false, false, false, has_mic_be, 0x3u)) {
			open_ok = true;
		} else if (fa_voice_open_full_duplex_oob(false, false, 0u, false, false, false, false, has_mic_be, 0x0u)) {
			open_ok = true;
		}
	}
	if (!open_ok) {
		/* 兜底恢复原后端 */
		fa_voice_reopen_media_play();
		fa_voice_reopen_mic_fe();
		fa_voice_audio_err = (int)(fa.last_status ? fa.last_status : 0xDEAD01u);
		return;
	}
	fa_voice_rx_open = true;
	fa_voice_rx_trm_open = (used_trm_mode != 0u);
	fa_voice_rx_trm_is_vcpm = (used_trm_mode == 2u);
	fa_voice_rx_cnv_open = !used_rx_slip;
	fa_voice_rx_pp_open = used_rx_slip;
	fa_voice_rx_tap_open = used_rx_tap;
	fa_voice_tx_open = has_mic_be;
	fa_voice_tx_ss_open = used_ss;
	fa_voice_tx_tap_open = used_tx_tap;
	if (!fa.wanted || !hakios_adsp_gpr_up()) return;

	/* 3a. 若硬件端点已按 VOICE_CALL 重开，立即下发硬件端点 I2S/CODEC_DMA 配置 */
	if (include_hw) {
		bool spk_cfg = fa_ar_cmd(b, ar_build_config_speaker(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
		bool mic_cfg = (!has_mic_be) || fa_ar_cmd(b, ar_build_config_mic_be(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
		printf("fuxi-voice: CFG VOICE HW_EP (spk=%d mic=%d last_status=%#x)\n", (int)spk_cfg, (int)mic_cfg, fa.last_status);
	}

	/* 3b. 独立发送 SET_CFG(VCPM_PARAM_ID_VSID = 0x11C05000)，让 APM+VCPM 先把 0xFFFFFFFF 绑定为真实 VSID */
	n = ar_build_config_voice_vsid(b, sizeof(b), ++fa.gpr_token, VSID_SUB1);
	bool vsid_ok = (n > 0) && fa_ar_cmd(b, n, AR_OP_SET_CFG);
	printf("fuxi-voice: CFG VCPM VSID=%#x (len=%u) -> %s (status=%#x)\n",
	    VSID_SUB1, n, vsid_ok ? "OK" : "FAIL", fa.last_status);

	/* 3c. 分包独立下发：先发纯 VCPM 参数 (TX_CH_INFO + NUM_VOL_STEPS + CAL_KEYS VOL=0)，再独立发纯 RX_MFC (48k 2ch) 避免与 miid=4 混装 */
	n = ar_build_config_voice_vcpm_params(b, sizeof(b), ++fa.gpr_token);
	bool vcpm_cfg_ok = (n > 0) && fa_ar_cmd(b, n, AR_OP_SET_CFG);
	uint32_t vcpm_cfg_st = fa.last_status;
	n = ar_build_config_voice_mfc(b, sizeof(b), ++fa.gpr_token, AR_IID_VOICE_RX_MFC, FA_RATE, FA_CHANNELS);
	bool rx_mfc_ok = (n > 0) && fa_ar_cmd(b, n, AR_OP_SET_CFG);
	uint32_t rx_mfc_st = fa.last_status;
	bool cnv_cfg_ok = true;
	if (fa_voice_rx_cnv_open || fa_voice_rx_tap_open) {
		uint32_t cn = ar_build_voice_rx_tap_cfg(b, sizeof(b), ++fa.gpr_token, fa_voice_rx_cnv_open, fa_voice_rx_tap_open);
		cnv_cfg_ok = (cn > 0) && fa_ar_cmd(b, cn, AR_OP_SET_CFG);
	}
	bool dec_en_ok = fa_ar_cmd(b, ar_build_config_mod_enable(b, sizeof(b), ++fa.gpr_token, AR_IID_VOICE_DEC, 1u), AR_OP_SET_CFG);
	uint32_t dec_en_st = fa.last_status;
	printf("fuxi-voice: CFG VCPM=%d(%#x) RX_MFC(48k 2ch)=%d(%#x) RX_TAP_CFG=%d(cnv=%d tap=%d trm=%u) CHMIX=default DEC_EN=%d(%#x)\n",
	    (int)vcpm_cfg_ok, vcpm_cfg_st, (int)rx_mfc_ok, rx_mfc_st, (int)cnv_cfg_ok,
	    (int)fa_voice_rx_cnv_open, (int)fa_voice_rx_tap_open, used_trm_mode,
	    (int)dec_en_ok, dec_en_st);
	if (fa_voice_tx_open) {
		bool tx_cnv_ok = true;
		if (!fa_voice_tx_ss_open) {
			/* 纯 GC 降级模式配置 TX_CNV (SC 模式下 CODEC_DMA_SRC 直入 SAMPLE_SLIP/MFC，不含 TX_CNV) */
			struct ar_writer cw;
			ar_begin(&cw, b, sizeof(b), AR_APM_IID, ++fa.gpr_token, AR_OP_SET_CFG);
			uint32_t ccmd = ar_cmd_start(&cw);
			ar_put_pcm_out_mono(&cw, AR_IID_VOICE_TX_CNV, DEINTERLEAVED_UNPACKED);
			ar_cmd_end(&cw, ccmd);
			tx_cnv_ok = fa_ar_cmd(b, ar_finish(&cw), AR_OP_SET_CFG);
		}
		bool tx_tap_cfg_ok = true;
		if (fa_voice_tx_tap_open) {
			tx_tap_cfg_ok = fa_ar_cmd(b, ar_build_voice_tx_tap_cfg(b, sizeof(b), ++fa.gpr_token), AR_OP_SET_CFG);
		}

		uint32_t tx_rate = __atomic_load_n(&fa_voice_codec_rate, __ATOMIC_ACQUIRE);
		if (tx_rate != 8000u && tx_rate != 16000u && tx_rate != 32000u && tx_rate != 48000u) {
			tx_rate = 8000u;
		}
		n = ar_build_config_voice_mfc(b, sizeof(b), ++fa.gpr_token, AR_IID_VOICE_TX_MFC, tx_rate, 1u);
		bool tx_cfg_ok = (n > 0) && fa_ar_cmd(b, n, AR_OP_SET_CFG);
		uint32_t tx_mfc_st = fa.last_status;
		bool enc_en_ok = fa_ar_cmd(b, ar_build_config_mod_enable(b, sizeof(b), ++fa.gpr_token, AR_IID_VOICE_ENC, 1u), AR_OP_SET_CFG);
		uint32_t enc_en_st = fa.last_status;
		fa_voice_applied_rate = tx_rate;
		printf("fuxi-voice: CFG TX_CNV=%d(ss=%d tx_tap=%d/%d) TX_MFC (len=%u, %uHz 1ch) -> %s (%#x) ENC_EN=%d(%#x)\n",
		    (int)tx_cnv_ok, (int)fa_voice_tx_ss_open, (int)fa_voice_tx_tap_open, (int)tx_tap_cfg_ok,
		    n, tx_rate, tx_cfg_ok ? "OK" : "FAIL", tx_mfc_st, (int)enc_en_ok, enc_en_st);
	}
	if (!fa.wanted || !hakios_adsp_gpr_up()) return;

	/* 4. 按原厂顺序：先独立 PREPARE+START 非 VCPM 子图 (SPEAKER + [非VCPM TRM] + RX_TAP + MIC_BE + TX_TAP)，再 PREPARE+START VCPM 语音流子图 */
	uint32_t hw_sgs[6];
	unsigned nhw = 0;
	hw_sgs[nhw++] = AR_SG_SPEAKER;
	if (fa_voice_rx_trm_open && !fa_voice_rx_trm_is_vcpm) {
		hw_sgs[nhw++] = AR_SG_VOICE_RX_TRM;
	}
	if (fa_voice_rx_tap_open) {
		hw_sgs[nhw++] = AR_SG_VOICE_RX_TAP;
	}
	if (fa_voice_tx_open) {
		hw_sgs[nhw++] = AR_SG_MIC_BE;
		if (fa_voice_tx_tap_open) {
			hw_sgs[nhw++] = AR_SG_VOICE_TX_TAP;
		}
	}
	bool hw_prep = fa_ar_cmd(b, ar_build_sg_list_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_PREPARE, hw_sgs, nhw), AR_OP_GRAPH_PREPARE);
	bool hw_start = hw_prep && fa_ar_cmd(b, ar_build_sg_list_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_START, hw_sgs, nhw), AR_OP_GRAPH_START);
	uint32_t vsgs[6];
	unsigned nvsgs = 0;
	if (fa_voice_rx_trm_open && fa_voice_rx_trm_is_vcpm) {
		vsgs[nvsgs++] = AR_SG_VOICE_RX_TRM;
	}
	if (fa_voice_rx_pp_open) {
		vsgs[nvsgs++] = AR_SG_VOICE_RX_PP;
	}
	vsgs[nvsgs++] = AR_SG_VOICE_RX;
	if (fa_voice_tx_open) {
		if (fa_voice_tx_ss_open) {
			vsgs[nvsgs++] = AR_SG_VOICE_TX_SS;
		}
		vsgs[nvsgs++] = AR_SG_VOICE_TX;
	}
	bool v_prep = hw_start && fa_ar_cmd(b, ar_build_sg_list_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_PREPARE, vsgs, nvsgs), AR_OP_GRAPH_PREPARE);
	bool v_start = v_prep && fa_ar_cmd(b, ar_build_sg_list_cmd(b, sizeof(b), ++fa.gpr_token, AR_OP_GRAPH_START, vsgs, nvsgs), AR_OP_GRAPH_START);
	bool start_all = hw_start && v_start;
	printf("fuxi-voice: HW_BE PREP/START(n=%u)=(%d,%d) + VOICE PREP/START(n=%u)=(%d,%d) last_status=%#x\n",
	    nhw, (int)hw_prep, (int)hw_start, nvsgs, (int)v_prep, (int)v_start, fa.last_status);
	if (start_all && fa_voice_tx_open) {
		fa_voice_mic_apply_gain(true);
	}

	if (start_all) {
		fa_voice_audio_active = 1;
		fa_voice_audio_err = 0;
		/* 立即预填 RX_TAP/TX_TAP 读缓冲，防止 SPLITTER 输出口 3 阻塞主通路 */
		fa_voice_rx_tap_poll(NULL);
		sleep_ms(15);
		fa_power_up_amps();
		fa_apply_active_volume();
		fa_voice_drain_for(60u);
		fa_log_amp_status();
		printf("fuxi-voice: SM8550 ADSP Modem Voice RX/TX ACTIVE (VSID=0x%x hw_be=%d rx_slip=%d trm=%u tx_slip=%d ss=%d rx_tap=%d tx_tap=%d rx=1 tx=%d route=%d)\n",
		    VSID_SUB1, (int)include_hw, (int)used_rx_slip, used_trm_mode, (int)used_tx_slip, (int)used_ss,
		    (int)fa_voice_rx_tap_open, (int)fa_voice_tx_tap_open, (int)fa_voice_tx_open, fa_voice_route);
		fa_voice_drain_for(300u);
		fa_voice_probe_vcpm_active_keys();
		if (fa.wanted && __atomic_load_n(&fa_voice_want, __ATOMIC_ACQUIRE)) {
			fa_voice_drain_for(1200u);
			fa_voice_probe_vcpm_active_keys();
		}
		fa_voice_probed_gen = __atomic_load_n(&fa_voice_rate_gen, __ATOMIC_ACQUIRE);
		fa_voice_last_reprobe_ms = now_ms();
		fa_voice_reprobe_cnt = 0;
	} else {
		fa_voice_audio_err = (int)(fa.last_status ? fa.last_status : 0xDEAD02u);
		fa_voice_call_stop_ex(true);
	}
	(void)rx_mods; (void)rx_links; (void)rx_tags; (void)tx_mods; (void)tx_links; (void)tx_tags;
}

static void
fa_voice_sync_tx_rate(void)
{
	if (!fa_voice_audio_active) {
		return;
	}
	uint32_t cur_rate = __atomic_load_n(&fa_voice_codec_rate, __ATOMIC_ACQUIRE);
	uint32_t gen = __atomic_load_n(&fa_voice_rate_gen, __ATOMIC_ACQUIRE);
	/* r389 铁证：在 STARTED 态直接对 SC 容器内 TX_MFC 热改采样率 (8kHz->16kHz) 会反压卡死整条 TX 链 (tx_reads 死锁 202/450)；
	 * r390 根治：当 IND(0x0053) 实际编解码器速率与建图初始速率不一致时，直接执行两阶段安全拆图并按精确速率无缝重建，
	 * 使去电 (state=1 提前建图后变速) 与来电 (16kHz 起手) 拥有字节级一致的纯净 TX_MFC/SMART_SYNC 时序 */
	if (fa_voice_tx_open && cur_rate != fa_voice_applied_rate &&
	    (cur_rate == 8000u || cur_rate == 16000u || cur_rate == 32000u || cur_rate == 48000u)) {
		if (fa_voice_rebuild_cnt < 3u) {
			fa_voice_rebuild_cnt++;
			printf("fuxi-voice: codec rate mismatch (%u -> %u Hz), cleanly rebuilding voice graphs (rebuild=#%u)\n",
			    fa_voice_applied_rate, cur_rate, fa_voice_rebuild_cnt);
			fa_voice_call_stop_ex(true);
			if (fa.wanted && hakios_adsp_gpr_up() && __atomic_load_n(&fa_voice_want, __ATOMIC_ACQUIRE)) {
				fa_voice_call_start();
			}
			return;
		}
		uint8_t rb[GPR_MAX_PACKET];
		uint32_t rn = ar_build_config_voice_mfc(rb, sizeof(rb), ++fa.gpr_token,
		    AR_IID_VOICE_TX_MFC, cur_rate, 1u);
		bool rok = (rn > 0) && fa_ar_cmd(rb, rn, AR_OP_SET_CFG);
		uint32_t tx_st = fa.last_status;
		uint32_t rxn = ar_build_config_voice_mfc(rb, sizeof(rb), ++fa.gpr_token,
		    AR_IID_VOICE_RX_MFC, FA_RATE, FA_CHANNELS);
		bool rxok = (rxn > 0) && fa_ar_cmd(rb, rxn, AR_OP_SET_CFG);
		uint32_t rx_st = fa.last_status;
		fa_voice_applied_rate = cur_rate;
		printf("fuxi-voice: fallback live-sync TX_MFC -> %uHz 1ch (%s, %#x) + RX_MFC -> 48k 2ch (%s, %#x)\n",
		    cur_rate, rok ? "OK" : "FAIL", tx_st, rxok ? "OK" : "FAIL", rx_st);
	}

	/* 接通收到 IND(0x0053) 或初始探早导致 ph_dec/ph_enc!=3 时补探一次真实编解码器状态 */
	bool need_reprobe = (gen != fa_voice_probed_gen);
	if (!need_reprobe && (fa_voice_ph_dec_st != 3 || (fa_voice_tx_open && fa_voice_ph_enc_st != 3)) &&
	    fa_voice_reprobe_cnt < 4u && (now_ms() - fa_voice_last_reprobe_ms) >= 800ULL) {
		need_reprobe = true;
	}
	if (need_reprobe) {
		fa_voice_probed_gen = gen;
		fa_voice_last_reprobe_ms = now_ms();
		fa_voice_reprobe_cnt++;
		fa_voice_ph_dec_st = (int)fa_voice_probe_mod_param("PH_DEC_REAL", AR_IID_VOICE_DEC, PARAM_REAL_MODULE_ID, 2u);
		if (fa_voice_tx_open) {
			fa_voice_ph_enc_st = (int)fa_voice_probe_mod_param("PH_ENC_REAL", AR_IID_VOICE_ENC, PARAM_REAL_MODULE_ID, 2u);
		}
	}

	/* 一旦 Modem 替换真实语音解码器/编码器 (st==3)：
	 * 1) 独立重发纯 RX_MFC 48kHz 2ch（不发自定义 CHMIXER，使用 MFC 原生 1ch->2ch 上混），防止接通切 8k/16k 时 RX_MFC 未锁 48kHz；
	 * 2) 放宽 RX_TAP/TX_TAP 采样上限至接通后 +1500/+250 帧（仍保持有界自动归零），实证接通后连续真实语音波形 */
	if (!fa_voice_post_bound && (fa_voice_ph_dec_st == 3 || fa_voice_ph_enc_st == 3)) {
		uint8_t eb[GPR_MAX_PACKET];
		fa_voice_post_bound = true;
		uint32_t rn = ar_build_config_voice_mfc(eb, sizeof(eb), ++fa.gpr_token,
		    AR_IID_VOICE_RX_MFC, FA_RATE, FA_CHANNELS);
		bool rmfc = (rn > 0) && fa_ar_cmd(eb, rn, AR_OP_SET_CFG);
		uint32_t rmfc_st = fa.last_status;
		if (fa_voice_rx_tap_open) {
			uint32_t want = fa_voice_tap_sent + 1500u;
			if (want > 2000u) want = 2000u;
			if (want > fa_voice_rx_tap_limit) fa_voice_rx_tap_limit = want;
		}
		if (fa_voice_tx_tap_open) {
			uint32_t want = fa_voice_tx_tap_sent + 250u;
			if (want > 500u) want = 500u;
			if (want > fa_voice_tx_tap_limit) fa_voice_tx_tap_limit = want;
		}
		fa_voice_tap_done_logged = false;
		fa_voice_rx_tap_poll(NULL);
		printf("fuxi-voice: post-bind RX_MFC(48k 2ch)=%d(%#x) CHMIX=default tap_limit=%u/%u\n",
		    (int)rmfc, rmfc_st, fa_voice_rx_tap_limit, fa_voice_tx_tap_limit);
	}
}

void
hakios_fuxi_audio_set_voice_rate(uint32_t rate)
{
	if (rate != 8000u && rate != 16000u && rate != 32000u && rate != 48000u) {
		return;
	}
	__atomic_store_n(&fa_voice_codec_rate, rate, __ATOMIC_RELEASE);
	__atomic_add_fetch(&fa_voice_rate_gen, 1u, __ATOMIC_RELEASE);
	if (os_atomic_load(&fa.running_thread, acquire)) {
		lck_mtx_lock(&fa_gpr_lock);
		thread_wakeup(&fa.gpr_count);
		lck_mtx_unlock(&fa_gpr_lock);
	}
	printf("fuxi-voice: modem speech codec rate -> %u Hz\n", rate);
}

void
hakios_fuxi_audio_set_voice_call(bool active)
{
	if (!active) {
		__atomic_store_n(&fa_voice_uplink_mute, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&fa_voice_uplink_mute_dirty, 0, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&fa_voice_want, active ? 1 : 0, __ATOMIC_RELEASE);
	if (os_atomic_load(&fa.running_thread, acquire)) {
		lck_mtx_lock(&fa_gpr_lock);
		thread_wakeup(&fa.gpr_count);
		lck_mtx_unlock(&fa_gpr_lock);
	}
}

static bool fa_voice_route_hw_init;

int
hakios_fuxi_audio_set_voice_route(int mode)
{
	if (mode < 0 || mode > 2) {
		return EINVAL;
	}
	if (fa_voice_route_hw_init && fa_voice_route == mode) {
		return 0;
	}
	struct fa_mmio rcv;
	if (!fa_mmio_map(FUXI_TLMM_BASE + (uint64_t)GPIO_RCV_SWITCH * 0x1000ULL, 0x1000, &rcv)) {
		return EIO;
	}
	/* GPIO68: TLMM_GPIO_IN_OUT (offset +4) bit1=OUT; 0=speaker mode, 2(high)=earpiece receiver mode */
	mmio_wr(rcv.va, 4, (mode == 1) ? 2u : 0u);
	mmio_wr(rcv.va, 0, 1u << 9);
	fa_mmio_unmap(&rcv);
	fa_voice_route_hw_init = true;
	if (fa_voice_route != mode) {
		fa_voice_route = mode;
		__atomic_store_n(&fa_voice_route_dirty, 1, __ATOMIC_RELEASE);
		if (os_atomic_load(&fa.running_thread, acquire)) {
			lck_mtx_lock(&fa_gpr_lock);
			thread_wakeup(&fa.gpr_count);
			lck_mtx_unlock(&fa_gpr_lock);
		}
	}
	printf("fuxi-audio: voice duplex route -> %s (gpio68=%u, speaker_ready=%d, mic_ready=%d)\n",
	    mode == 1 ? "earpiece" : mode == 2 ? "speakerphone" : "speaker",
	    (mode == 1) ? 1u : 0u, (int)fa.hw_ready, (int)fa_mic.hw_ready);
	return 0;
}

/* ---- hooks called by hakios.adsp.c ------------------------------------------------------------------ */

void
hakios_sound_dsp_up(void)
{
	uint32_t mode = 0, atten = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("fuxi_audio", &mode, sizeof(mode)) || mode == 0) {
		return;
	}
	if (os_atomic_load(&fa.running_thread, acquire)) {
		return;
	}
	PE_parse_boot_argn("fuxi_audio_atten", &atten, sizeof(atten));
	(void)PE_parse_boot_argn("fuxi_audio_xray", &fa_xray_detail, sizeof(fa_xray_detail));
	{
		uint32_t wb1 = 1u;
		(void)PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
		(void)PE_parse_boot_argn("fuxi_audio_idle_sleep", &fa_k57_idle_sleep_en, sizeof(fa_k57_idle_sleep_en));
		if (wb1 == 0u) { fa_k57_idle_sleep_en = 0u; }
	}
	if (atten > 60) {
		atten = 60;
	}
	fa.mode = mode;
	fa.atten_db = atten;
	fa.wanted = true;
	os_atomic_store(&fa.running_thread, true, release);
	if (kernel_thread_start_priority(fa_thread, NULL, FA_AUDIO_THREAD_PRI, &thread) != KERN_SUCCESS) {
		fa.wanted = false;
		os_atomic_store(&fa.running_thread, false, release);
		printf("fuxi-audio: failed to start audio thread\n");
		return;
	}
	thread_deallocate(thread);
}

void
hakios_sound_dsp_down(void)
{
	if (!os_atomic_load(&fa.running_thread, acquire)) {
		return;
	}
	fa.wanted = false;
	lck_mtx_lock(&fa_gpr_lock);
	thread_wakeup(&fa.gpr_count);
	lck_mtx_unlock(&fa_gpr_lock);
	for (unsigned ms = 0; ms < 4000 && os_atomic_load(&fa.running_thread, acquire); ms += 10) {
		sleep_ms(10);
	}
}

/* Panic / immediate exit path: no sleep, no lock — mute & hold both CS35L41 chips in reset. */
extern void hakios_fuxi_bt_quiesce(void) __attribute__((weak));

void
hakios_sound_quiesce(void)
{
	fa.wanted = false;
	fa.hw_ready = false;
	if (fa.rst_top.va != 0) {
		mmio_wr(fa.rst_top.va, 4, 0u);
	}
	if (fa.rst_bot.va != 0) {
		mmio_wr(fa.rst_bot.va, 4, 0u);
	}
	(void)fa_teardown_smmu(true);
	if (hakios_fuxi_bt_quiesce != NULL) {
		hakios_fuxi_bt_quiesce();
	}
}
