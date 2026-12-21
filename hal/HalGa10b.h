// SPDX-License-Identifier: BSD-2-Clause-Patent
// Orin GA10B (0x17b, SM87) bare-metal HAL derived from nv-tegra jetson_39.2.2_GA
// linux-nvgpu (`hw_*_ga10b.h`, `fb_ga10b_fusa.c`, `acr_sw_ga10b.c`,
// `nvgpu_acr_interface_v2.h`), tegra234-soc-overlay.dtsi, and TegraBpmp.h.

#ifndef UNIXNU_HAL_GA10B_H
#define UNIXNU_HAL_GA10B_H

#include "NvidiaHal.h"

namespace unixnu::nv {

// Verified live Orin DT `gpu@17000000` MMIO ranges (`tegra234-soc-overlay.dtsi:363-387`).
constexpr uint64_t GA10B_BAR0_PHYS       = 0x17000000ULL;
constexpr uint64_t GA10B_BAR0_SIZE       = 0x01000000ULL;
constexpr uint64_t GA10B_BAR1_PHYS       = 0x18000000ULL;
constexpr uint64_t GA10B_BAR1_SIZE       = 0x01000000ULL;
constexpr uint64_t GA10B_CTRL_PHYS       = 0x03b41000ULL;
constexpr uint64_t GA10B_CTRL_SIZE       = 0x00001000ULL;

// Verified live Orin DT GICv3 SPIs (`tegra234-soc-overlay.dtsi:369-373`).
constexpr uint32_t GA10B_IRQ_STALL0      = 0x44U; // 68
constexpr uint32_t GA10B_IRQ_STALL1      = 0x46U; // 70
constexpr uint32_t GA10B_IRQ_STALL2      = 0x47U; // 71
constexpr uint32_t GA10B_IRQ_NONSTALL    = 0x43U; // 67

// Verified Orin GA10B hardware register offsets (`hw_*_ga10b.h`).
constexpr uint32_t GA10B_MC_BOOT_0                  = 0x00000000U;
constexpr uint32_t GA10B_MC_ENABLE                  = 0x00000200U;
constexpr uint32_t GA10B_MC_ELPG_ENABLE             = 0x0000020cU;
constexpr uint32_t GA10B_MC_DEVICE_ENABLE(uint32_t i) { return 0x00000600U + i * 4U; }
constexpr uint32_t GA10B_BUS_INTR_0                 = 0x00001100U;
constexpr uint32_t GA10B_BUS_BIND_STATUS            = 0x00001710U;
constexpr uint32_t GA10B_BUS_BAR2_BLOCK             = 0x00001714U;
constexpr uint32_t GA10B_TIMER_PRI_TIMEOUT_SAVE_0   = 0x00009084U;
constexpr uint32_t GA10B_TIMER_PRI_TIMEOUT_SAVE_1   = 0x00009088U;
constexpr uint32_t GA10B_TIMER_TIME_0               = 0x00009400U;
constexpr uint32_t GA10B_TIMER_TIME_1               = 0x00009410U;
constexpr uint32_t GA10B_TOP_NUM_GPCS               = 0x00022430U;
constexpr uint32_t GA10B_TOP_NUM_LTCS               = 0x00022454U;
constexpr uint32_t GA10B_TOP_DEVICE_INFO_CFG        = 0x000224fcU;
constexpr uint32_t GA10B_TOP_DEVICE_INFO2(uint32_t i) { return 0x00022800U + i * 4U; }
constexpr uint32_t GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(uint32_t i) { return 0x00004c20U + i * 8192U; }
constexpr uint32_t GA10B_FB_HSHUB_PRG_CONFIG(uint32_t i)      { return 0x00004c7cU + i * 8192U; }
constexpr uint32_t GA10B_FB_FBHUB_NUM_ACTIVE_LTCS   = 0x00100800U;
constexpr uint32_t GA10B_FB_NISO_FLUSH_SYSMEM_ADDR  = 0x00100c10U;
constexpr uint32_t GA10B_FB_MMU_CTRL                = 0x00100c80U;
constexpr uint32_t GA10B_FB_MMU_INVALIDATE_PDB      = 0x00100cb8U;
constexpr uint32_t GA10B_FB_MMU_INVALIDATE          = 0x00100cbcU;
constexpr uint32_t GA10B_FB_MMU_DEBUG_CTRL          = 0x00100cc4U;
constexpr uint32_t GA10B_FB_MMU_DEBUG_WR            = 0x00100cc8U;
constexpr uint32_t GA10B_FB_MMU_DEBUG_RD            = 0x00100cccU;
constexpr uint32_t GA10B_FB_PRIV_MMU_PHY_SECURE     = 0x00100ce4U;
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_LO(uint32_t i)   { return 0x00100e24U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_HI(uint32_t i)   { return 0x00100e28U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_GET(uint32_t i)  { return 0x00100e2cU + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_PUT(uint32_t i)  { return 0x00100e30U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_SIZE(uint32_t i) { return 0x00100e34U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_NUM_ACTIVE_LTCS     = 0x00100ec0U;
constexpr uint32_t GA10B_CE_LCE_INTR_EN(uint32_t i)          { return 0x0010440cU + i * 128U; }
constexpr uint32_t GA10B_CE_INTR_STATUS(uint32_t i)          { return 0x00104410U + i * 128U; }
constexpr uint32_t GA10B_CE_LCE_INTR_NOTIFY_CTRL(uint32_t i) { return 0x00104424U + i * 128U; }
constexpr uint32_t GA10B_CE_LCE_INTR_CTRL(uint32_t i)        { return 0x0010442cU + i * 128U; }
constexpr uint32_t GA10B_PGSP_FALCON_BASE           = 0x00110000U;
constexpr uint32_t GA10B_PGSP_FALCON_ENGINE         = 0x001103c0U;
constexpr uint32_t GA10B_PGSP_FBIF_TRANSCFG(uint32_t i) { return 0x00110600U + i * 4U; }
constexpr uint32_t GA10B_PGSP_FALCON2_BASE          = 0x00111000U;
constexpr uint32_t GA10B_PRI_RINGMASTER_CMD         = 0x0012004cU;
constexpr uint32_t GA10B_PRI_RINGMASTER_START_RESULTS = 0x00120050U;
constexpr uint32_t GA10B_PRI_RINGMASTER_INTR_STATUS0  = 0x00120058U;
constexpr uint32_t GA10B_PRI_SYS_PRIV_ERROR_ADR       = 0x00122120U;
constexpr uint32_t GA10B_PRI_SYS_PRIV_ERROR_WRDAT     = 0x00122124U;
constexpr uint32_t GA10B_PRI_SYS_PRIV_ERROR_INFO      = 0x00122128U;
constexpr uint32_t GA10B_PRI_SYS_PRIV_ERROR_CODE      = 0x0012212cU;
constexpr uint32_t GA10B_LTC_CBC_CTRL1              = 0x0017e26cU;
constexpr uint32_t GA10B_GR_FECS_BASE               = 0x00409000U;
constexpr uint32_t GA10B_GR_GPCCS_BASE              = 0x0041a000U;
constexpr uint32_t GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL = 0x0041a610U;
constexpr uint32_t GA10B_GR_GPC0_GPCCS_ENGINE_RESET_CTL = 0x00502610U;
constexpr uint32_t GA10B_FB_MMU_WPR_ALLOW_READ      = 0x001fa814U;
constexpr uint32_t GA10B_FB_MMU_WPR_ALLOW_WRITE     = 0x001fa818U;
constexpr uint32_t GA10B_FB_MMU_WPR1_ADDR_LO        = 0x001fa81cU;
constexpr uint32_t GA10B_FB_MMU_WPR1_ADDR_HI        = 0x001fa820U;
constexpr uint32_t GA10B_FB_MMU_WPR2_ADDR_LO        = 0x001fa824U;
constexpr uint32_t GA10B_FB_MMU_WPR2_ADDR_HI        = 0x001fa828U;
constexpr uint32_t GA10B_CTRL_DOORBELL(uint32_t i)  { return 0x00b64000U + i * 8U; }
// Actual GA10B usermode doorbell (`hal_ga10b.c:1359` -> `tu104_usermode_ring_doorbell`):
// `BAR0 + func_full_phys_offset_v(0x00b80000) + func_doorbell_r(0x00030090)` (`hw_func_ga10b.h:44-48`).
constexpr uint32_t GA10B_FUNC_DOORBELL_BAR0         = 0x00bb0090U;
constexpr uint32_t GA10B_FUNC_PRIV_INTR_LEAF(uint32_t i)        { return 0x00b81000U + i * 4U; }
constexpr uint32_t GA10B_FUNC_PRIV_INTR_LEAF_EN_SET(uint32_t i) { return 0x00b81200U + i * 4U; }
constexpr uint32_t GA10B_FUNC_PRIV_INTR_TOP(uint32_t i)         { return 0x00b81600U + i * 4U; }
constexpr uint32_t GA10B_FUNC_PRIV_INTR_TOP_EN_SET(uint32_t i)  { return 0x00b81608U + i * 4U; }

// Falcon offsets relative to falcon base (`hw_falcon_ga10b.h`).
constexpr uint32_t GA10B_FALCON_IRQSTAT             = 0x00000008U;
constexpr uint32_t GA10B_FALCON_MAILBOX0            = 0x00000040U;
constexpr uint32_t GA10B_FALCON_MAILBOX1            = 0x00000044U;
constexpr uint32_t GA10B_FALCON_HWCFG2              = 0x000000f4U;
constexpr uint32_t GA10B_FALCON_CPUCTL              = 0x00000100U;
constexpr uint32_t GA10B_FALCON_HWCFG               = 0x00000108U;
constexpr uint32_t GA10B_FALCON_IMEMC(uint32_t p)   { return 0x00000180U + p * 16U; }
constexpr uint32_t GA10B_FALCON_IMEMD(uint32_t p)   { return 0x00000184U + p * 16U; }
constexpr uint32_t GA10B_FALCON_IMEMT(uint32_t p)   { return 0x00000188U + p * 16U; }
constexpr uint32_t GA10B_FALCON_DMEMC(uint32_t p)   { return 0x000001c0U + p * 8U; }
constexpr uint32_t GA10B_FALCON_DMEMD(uint32_t p)   { return 0x000001c4U + p * 8U; }

// PRISCV offsets relative to falcon/GSP base (`hw_priscv_ga10b.h`).
constexpr uint32_t GA10B_PRISCV_BOOT_VEC_LO         = 0x00000380U;
constexpr uint32_t GA10B_PRISCV_BOOT_VEC_HI         = 0x00000384U;
constexpr uint32_t GA10B_PRISCV_CPUCTL              = 0x00000388U;
constexpr uint32_t GA10B_PRISCV_IRQMASK             = 0x00000528U;
constexpr uint32_t GA10B_PRISCV_IRQDEST             = 0x0000052cU;
constexpr uint32_t GA10B_PRISCV_BR_RETCODE          = 0x0000065cU;
constexpr uint32_t GA10B_PRISCV_BCR_CTRL            = 0x00000668U;
constexpr uint32_t GA10B_PRISCV_BCR_DMACFG          = 0x0000066cU;
constexpr uint32_t GA10B_PRISCV_BCR_PKCPARAM_LO     = 0x00000670U;
constexpr uint32_t GA10B_PRISCV_BCR_PKCPARAM_HI     = 0x00000674U;
constexpr uint32_t GA10B_PRISCV_BCR_FMCCODE_LO      = 0x00000678U;
constexpr uint32_t GA10B_PRISCV_BCR_FMCCODE_HI      = 0x0000067cU;
constexpr uint32_t GA10B_PRISCV_BCR_FMCDATA_LO      = 0x00000680U;
constexpr uint32_t GA10B_PRISCV_BCR_FMCDATA_HI      = 0x00000684U;

// Runlist registers relative to runlist PRI base (`hw_runlist_ga10b.h`).
constexpr uint32_t GA10B_RUNLIST_CH_CONFIG          = 0x00000004U;
constexpr uint32_t GA10B_RUNLIST_DB_CONFIG          = 0x00000008U;
constexpr uint32_t GA10B_RUNLIST_PBDMA_CONFIG(uint32_t i) { return 0x00000010U + i * 4U; }
constexpr uint32_t GA10B_RUNLIST_USERD_WRITEBACK    = 0x00000028U;
constexpr uint32_t GA10B_RUNLIST_ENGINE_STATUS1(uint32_t i) { return 0x00000038U + i * 8U; }
constexpr uint32_t GA10B_RUNLIST_SUBMIT_BASE_LO     = 0x00000080U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT_BASE_HI     = 0x00000084U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT             = 0x00000088U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT_INFO        = 0x0000008cU;
constexpr uint32_t GA10B_RUNLIST_SCHED_DISABLE      = 0x00000094U;
constexpr uint32_t GA10B_RUNLIST_INTR_0             = 0x00000100U;
constexpr uint32_t GA10B_RUNLIST_INTR_0_EN_SET_TREE(uint32_t i) { return 0x00000120U + i * 8U; }
constexpr uint32_t GA10B_RUNLIST_ENGINE_STATUS0(uint32_t i) { return 0x00000200U + i * 64U; }
constexpr uint32_t GA10B_RUNLIST_VIRTUAL_CHANNEL_CFG(uint32_t i) { return 0x00000300U + i * 4U; }

// PBDMA registers relative to `pbdma_bar0_offset` (`hw_pbdma_ga10b.h`).
constexpr uint32_t GA10B_PBDMA_GP_PUT               = 0x00000000U;
constexpr uint32_t GA10B_PBDMA_GP_GET               = 0x00000014U;
constexpr uint32_t GA10B_PBDMA_GP_FETCH             = 0x00000050U;
constexpr uint32_t GA10B_PBDMA_PB_HEADER            = 0x00000084U;
constexpr uint32_t GA10B_PBDMA_METHOD0              = 0x000000c0U;
constexpr uint32_t GA10B_PBDMA_INTR_0               = 0x00000108U;
constexpr uint32_t GA10B_PBDMA_GP_SHADOW_0          = 0x00000110U;
constexpr uint32_t GA10B_PBDMA_GP_SHADOW_1          = 0x00000114U;
constexpr uint32_t GA10B_PBDMA_INTR_1               = 0x00000148U;
constexpr uint32_t GA10B_PBDMA_STATUS_SCHED         = 0x0000015cU;

// Channel RAM offsets relative to CHRAM BAR0 base (`hw_runlist_ga10b.h:84-121`).
constexpr uint32_t GA10B_CHRAM_CHANNEL(uint32_t i)  { return i * 4U; }
constexpr uint32_t GA10B_CHRAM_UPDATE_ENABLE        = 0x00000002U;
constexpr uint32_t GA10B_CHRAM_UPDATE_DISABLE       = 0x00000003U;
constexpr uint32_t GA10B_CHRAM_UPDATE_CLEAR         = 0xFFFFFFFFU;

// Device type enums (`nvgpu/device.h`).
constexpr uint32_t GA10B_DEVTYPE_GRAPHICS           = 0U;
constexpr uint32_t GA10B_DEVTYPE_LCE                = 19U;

// Subchannel and NVC7B5 copy engine method IDs (verified in `pushbuf-nvidia/src/lib.rs`).
constexpr uint32_t GA10B_SUBCH_COPY                 = 4U;
constexpr uint32_t GA10B_CE_SET_OBJECT              = 0x0000U;
constexpr uint32_t GA10B_CE_SET_SEMAPHORE_A         = 0x0240U;
constexpr uint32_t GA10B_CE_LAUNCH_DMA              = 0x0300U;
constexpr uint32_t GA10B_CE_OFFSET_IN_UPPER         = 0x0400U;
constexpr uint32_t GA10B_CE_XFER_NONE               = 0U;
constexpr uint32_t GA10B_CE_XFER_NON_PIPELINED      = 2U;
constexpr uint32_t GA10B_CE_FLUSH_ENABLE            = 1U << 2U;
constexpr uint32_t GA10B_CE_SEM_RELEASE_ONE_WORD    = 1U << 3U;
constexpr uint32_t GA10B_CE_SRC_PITCH               = 1U << 7U;
constexpr uint32_t GA10B_CE_DST_PITCH               = 1U << 8U;

// Parsed `top_device_info2` entry (`top_ga10b_fusa.c`).
struct Ga10bTopDevice {
	uint32_t typeEnum;
	uint32_t instId;
	uint32_t faultId;
	uint32_t resetId;
	uint32_t priBase;
	uint32_t rlPriBase;
	uint32_t rlengId;
	uint32_t runlistId;
	uint32_t chramBar0Offset;
	uint32_t intrId;
	bool isEngine;
};

// LSF WPR header wrapper (`nvgpu_acr_interface.h` + `nvgpu_acr_interface_v2.h`).
constexpr uint32_t GA10B_WPR_HDR_ID_LSF_WPR_HDR     = 2U;
constexpr uint32_t GA10B_LSF_WPR_HDR_VER_2          = 2U;
constexpr uint32_t GA10B_LSF_IMAGE_STATUS_COPY      = 1U;
// Falcon IDs verified verbatim from `include/nvgpu/falcon.h:102-134`.
constexpr uint32_t GA10B_FALCON_ID_GSPLITE          = 1U;
constexpr uint32_t GA10B_FALCON_ID_FECS             = 2U;
constexpr uint32_t GA10B_FALCON_ID_GPCCS            = 3U;
constexpr uint32_t GA10B_FALCON_ID_PMU_NEXT_CORE    = 13U;
constexpr uint32_t GA10B_FALCON_ID_PMU_RISCV_EB     = 26U;

struct Ga10bLsfWprHeader {
	uint32_t falconId;
	uint32_t lsbOffset;
	uint32_t bootstrapOwner;
	uint32_t lazyBootstrap;
	uint32_t binVersion;
	uint32_t status;
};

struct Ga10bLsfWprHeaderWrapper {
	uint16_t identifier;
	uint16_t version;
	uint32_t size;
	Ga10bLsfWprHeader hdr;
};
static_assert(sizeof(Ga10bLsfWprHeaderWrapper) == 32, "LSF_WPR_HEADER_WRAPPER must be 32 bytes");

struct Ga10bLsfBlobItem {
	uint32_t falconId;
	uint32_t binVersion;
	const uint8_t *image;
	uint32_t imageSize;
	const uint8_t *sig;
	uint32_t sigSize;
	uint32_t lazyBootstrap;
};

// Non-safety `acr-gsp.*.prod` structs (`nvgpu_acr_interface.h`, `acr_blob_construct.c`).
constexpr uint32_t GA10B_LSF_UCODE_DESC_WRAPPER_B = 2248U;
constexpr uint32_t GA10B_LSF_FLAG_FORCE_PRIV_LOAD = (1U << 3U);

struct Ga10bCtxswBlDesc {
	uint32_t startOffset;
	uint32_t size;
	uint32_t imemOffset;
	uint32_t entryPoint;
};
static_assert(sizeof(Ga10bCtxswBlDesc) == 16, "nvgpu_ctxsw_bootloader_desc must be 16 bytes");

struct Ga10bLsfLsbHeaderV1 {
	uint8_t signature[GA10B_LSF_UCODE_DESC_WRAPPER_B];
	uint32_t ucodeOff;
	uint32_t ucodeSize;
	uint32_t dataSize;
	uint32_t blCodeSize;
	uint32_t blImemOff;
	uint32_t blDataOff;
	uint32_t blDataSize;
	uint32_t appCodeOff;
	uint32_t appCodeSize;
	uint32_t appDataOff;
	uint32_t appDataSize;
	uint32_t flags;
};
static_assert(sizeof(Ga10bLsfLsbHeaderV1) == 2296, "lsf_lsb_header_v1 must be 2296 bytes");

struct Ga10bFlcnBlDmemDesc {
	uint32_t reserved[4];
	uint32_t signature[4];
	uint32_t ctxDma;
	uint32_t codeDmaBaseLo;
	uint32_t codeDmaBaseHi;
	uint32_t nonSecCodeOff;
	uint32_t nonSecCodeSize;
	uint32_t secCodeOff;
	uint32_t secCodeSize;
	uint32_t codeEntryPoint;
	uint32_t dataDmaBaseLo;
	uint32_t dataDmaBaseHi;
	uint32_t dataSize;
	uint32_t argc;
	uint32_t argv;
};
static_assert(sizeof(Ga10bFlcnBlDmemDesc) == 84, "flcn_bl_dmem_desc must be 84 bytes");

struct Ga10bFlcnAcrRegionProp {
	uint32_t startAddr;
	uint32_t endAddr;
	uint32_t regionId;
	uint32_t readMask;
	uint32_t writeMask;
	uint32_t clientMask;
	uint32_t shadowMemStartAddress;
};
static_assert(sizeof(Ga10bFlcnAcrRegionProp) == 28, "flcn_acr_region_prop must be 28 bytes");

struct Ga10bFlcnAcrRegions {
	uint32_t noRegions;
	Ga10bFlcnAcrRegionProp regionProps[2];
};

struct Ga10bFlcn2AcrDesc {
	uint32_t wprRegionId;
	uint32_t wprOffset;
	Ga10bFlcnAcrRegions regions;
	uint32_t nonWprUcodeBlobSize;
	uint64_t nonWprUcodeBlobStart;
	uint64_t lsPmuDesc;
	uint32_t gpuMode;
};
static_assert(sizeof(Ga10bFlcn2AcrDesc) == 96, "flcn2_acr_desc must be 96 bytes");

struct Ga10bNetlistCtxswSegments {
	const uint8_t *fecsCode;
	uint32_t fecsCodeSize;
	const uint8_t *fecsData;
	uint32_t fecsDataSize;
	const uint8_t *gpccsCode;
	uint32_t gpccsCodeSize;
	const uint8_t *gpccsData;
	uint32_t gpccsDataSize;
};

struct Ga10bNonSafetyLsfItem {
	uint32_t falconId;
	bool isPrivLoad;
	bool lazyBootstrap;
	const uint8_t *blFw;      // *_encrypt_prod.bin (16B desc + BL code)
	uint32_t blFwSize;
	const uint8_t *code;      // NETC region *_INST
	uint32_t codeSize;
	const uint8_t *data;      // NETC region *_DATA
	uint32_t dataSize;
	const uint8_t *sigFw;     // *_pkc_sig_encrypt.bin (2248B lsf_ucode_desc_wrapper)
	uint32_t sigFwSize;
};

// Tegra234 BPMP power-domain, reset, and clock IDs (`TegraBpmp.h`).
constexpr uint32_t GA10B_BPMP_PD_GPU                = 0x23U;
constexpr uint32_t GA10B_BPMP_RESET_GPU             = 0x13U;
constexpr uint32_t GA10B_BPMP_CLK_GPU_SYS           = 0x130U;
constexpr uint32_t GA10B_BPMP_CLK_GPU_GPC0          = 0x29U;
constexpr uint32_t GA10B_BPMP_CLK_GPU_GPC1          = 0xecU;

// ACR generic header & RISC-V descriptor wrapper (`nvgpu_acr_interface_v2.h`).
constexpr uint32_t GA10B_WPR_HDR_ID_ACR_DESC        = 5U;
constexpr uint32_t GA10B_ACR_DESC_HDR_VER_1         = 1U;

struct Ga10bAcrGenericHeader {
	uint16_t identifier;
	uint16_t version;
	uint32_t size;
};
static_assert(sizeof(Ga10bAcrGenericHeader) == 8, "acr_generic_header must be 8 bytes");

struct Ga10bRmRiscvAcrRegionDesc {
	uint32_t regionId;
	uint32_t startAddress;
	uint32_t endAddress;
	uint64_t nonWprBlobStart;
	uint32_t nonWprBlobSize;
	uint32_t reserved[4];
};

struct Ga10bRmRiscvAcrDescV1 {
	Ga10bRmRiscvAcrRegionDesc regionDesc[2];
	uint32_t mode;
	uint32_t reserved[16];
};

struct Ga10bRmRiscvAcrDescWrapper {
	Ga10bAcrGenericHeader genericHdr;
	Ga10bRmRiscvAcrDescV1 riscvAcrDescV1;
};
static_assert(sizeof(Ga10bRmRiscvAcrDescWrapper) == 176, "RM_RISCV_ACR_DESC_WRAPPER must be 176 bytes");

struct Ga10bBpmpOps {
	void *ctx;
	int (*pgSetState)(void *ctx, uint32_t pdId, uint32_t state);
	int (*resetAssert)(void *ctx, uint32_t resetId);
	int (*resetDeassert)(void *ctx, uint32_t resetId);
	int (*clkEnable)(void *ctx, uint32_t clkId);
};

// Golden ctxsw firmware image metadata descriptors (populated from NET{A,B,C,D}).
struct Ga10bCtxswImages {
	uint64_t fecsCodePa;
	uint32_t fecsCodeSize;
	uint64_t gpccsCodePa;
	uint32_t gpccsCodeSize;
	uint64_t netBundlePa;
	uint32_t netBundleSize;
};

class HalGa10b final : public NvidiaHal {
public:
	explicit HalGa10b(const Ga10bBpmpOps *bpmp = nullptr);

	const char *name() const override { return "ga10b"; }
	const NativeNvidiaCaps &caps() const override { return caps_; }
	// Live Orin DT `/proc/device-tree/bus@0/gpu@17000000/dma-coherent` is set.
	bool isIoCoherent() const override { return true; }
	uint32_t pageTableLevels() const override { return 5U; }

	uint32_t barCount() const override { return 3U; }
	NvidiaBarRegion barRegion(uint32_t index) const override;
	NvidiaIrqInfo irqInfo() const override;

	size_t firmwareCount() const override;
	const NvidiaFirmwareSpec *firmwareList() const override;

	int powerAndReset(const NvidiaMmioOps &mmio) override;
	int readWprWindow(const NvidiaMmioOps &mmio, uint64_t *baseOut, uint64_t *sizeOut) override;
	int initFaultBuffer(const NvidiaMmioOps &mmio, uint64_t faultBufPhys, uint32_t sizeBytes) override;
	int initMemoryAndRings(const NvidiaMmioOps &mmio) override;
	int ringDoorbell(const NvidiaMmioOps &mmio, uint32_t runlistId, uint32_t token) override;
	uint64_t readGpuTimerNs(const NvidiaMmioOps &mmio) override;
	void acknowledgeFault(const NvidiaMmioOps &mmio, uint32_t newGetPtr) override;

	// Build ACR RISC-V descriptor wrapper for WPR1 authentication (`acr_sw_ga10b.c:135`).
	static void buildAcrDesc(
		Ga10bRmRiscvAcrDescWrapper *out,
		uint64_t nonWprBlobPhys,
		uint32_t nonWprBlobSize,
		uint32_t regionId = 1U);

	// Build non-safety `flcn2_acr_desc` for `acr-gsp.*.prod` (`acr_sw_ga10b.c:205-350`).
	static void buildFlcn2AcrDesc(
		Ga10bFlcn2AcrDesc *out,
		uint64_t nonWprBlobPhys,
		uint32_t nonWprBlobSize,
		uint64_t lsPmuDescPhys = 0ULL);

	// Parse FECS/GPCCS encrypted code+data slices from `NETC_img_prod_encrypted.bin`.
	static int parseNetlistCtxswSegments(
		const uint8_t *netData,
		size_t netSize,
		Ga10bNetlistCtxswSegments *out);

	// Build exact non-safety LSF WPR blob (`acr_blob_construct.c`: lsf_wpr_header + lsf_lsb_header_v1 + bl_dmem_desc).
	static int buildNonSafetyLsfWprBlob(
		uint64_t wprBase,
		const Ga10bNonSafetyLsfItem *items,
		size_t itemCount,
		uint8_t *outBuf,
		size_t outCapacity,
		uint32_t *outSize);

	// Submit a runlist base/count via runlist PRI base (`hw_runlist_ga10b.h`).
	int submitRunlist(
		const NvidiaMmioOps &mmio,
		uint32_t runlistPriBase,
		uint64_t runlistPhys,
		uint32_t numEntries);

	// RMW NV_PMC_ENABLE (`mc_ga10b_fusa.c:142-157`) with readback verification.
	int setMcEnableMask(const NvidiaMmioOps &mmio, uint32_t unitMask, bool enable);

	// Enumerate & start PRIV ring with completion poll + connectivity check (`priv_ring_gm20b_fusa.c:68-95`).
	int enablePrivRing(
		const NvidiaMmioOps &mmio,
		uint32_t *startResultsOut = nullptr,
		uint32_t *intrStatus0Out = nullptr);

	// Bring GR (with GPCS reset) and LCE engines out of reset via NV_PMC_DEVICE_ENABLE(0)
	// (`gr.c:637-657`, `gr_init_ga10b_fusa.c:427-444`, `mc_ga10b_fusa.c:181-258`).
	int enableEngines(
		const NvidiaMmioOps &mmio,
		const Ga10bTopDevice *devs,
		size_t devCount,
		uint32_t *devEnReadbackOut = nullptr) const;

	// Parse `top_device_info2` 3-row table (`top_ga10b_fusa.c`).
	int parseTopDevices(
		const NvidiaMmioOps &mmio,
		Ga10bTopDevice *out,
		size_t maxCount,
		size_t *countOut) const;

	// Program FB_MMU_CTRL + FBHUB/HSHUB atomic RMW mode (`fb_ga10b_fusa.c:19-72`).
	int configureFbAtomicMode(const NvidiaMmioOps &mmio) const;

	// Trigger MMU TLB invalidate for all VAs + PDB (`hw_fb_ga10b.h:59-68`).
	int invalidateMmuTlb(const NvidiaMmioOps &mmio, uint64_t pdbPhys) const;

	// Configure CE stall/nonstall interrupts, usermode virtual_channel_cfg, and runlist scheduling.
	int initCeAndRunlistHw(
		const NvidiaMmioOps &mmio,
		const Ga10bTopDevice *devs,
		size_t devCount) const;

	// Enable/disable/clear a channel slot via CHRAM BAR0 offset (`channel_ga10b_fusa.c:43-59`).
	int enableChannel(
		const NvidiaMmioOps &mmio,
		uint32_t chramBar0Offset,
		uint32_t chid,
		bool enable) const;

	// Pack LSF WPR header wrappers + aligned image/signature payloads into non-WPR sysmem.
	static int buildLsfWprBlob(
		const Ga10bLsfBlobItem *items,
		size_t itemCount,
		uint8_t *outBuf,
		size_t outCapacity,
		uint32_t *outSize);

	// Reset GSP RISC-V Falcon2, load IMEM/DMEM + manifest, start CPU, poll BROM & halt (`riscv.c:42-102`).
	int bootstrapGspRiscvAcr(
		const NvidiaMmioOps &mmio,
		const void *manifest,
		uint32_t manifestSize,
		const void *code,
		uint32_t codeSize,
		const void *data,
		uint32_t dataSize,
		uint64_t acrDescPhys,
		uint32_t timeoutMs,
		uint32_t *bromRetcodeOut = nullptr,
		uint32_t *mailbox0Out = nullptr,
		uint32_t *mailbox1Out = nullptr) const;

	// Populate GA10B RAMFC fields matching `ramfc_ga10b_fusa.c:46-112` + `hw_pbdma_ga10b.h`.
	static void setupGa10bRamfc(
		uint32_t *raminW,
		uint64_t gpfifoVa,
		uint32_t gpfifoEntries,
		uint32_t chid,
		uint32_t subctxId,
		uint32_t rlengId,
		uint32_t engIntrVector,
		bool privileged);

	// Encode NVC7B5 SET_OBJECT + linear copy + 64-bit semaphore release (matching `pushbuf-nvidia`).
	static int buildCeCopyAndSem64Pushbuf(
		uint32_t *outWords,
		size_t maxWords,
		uint64_t srcVa,
		uint64_t dstVa,
		uint32_t lenBytes,
		uint64_t semVa,
		uint64_t semValue,
		uint32_t *wordsOut);

	uint32_t activeLtcs() const { return activeLtcs_; }
	uint32_t mcBoot0() const { return mcBoot0_; }
	uint32_t priStartResults() const { return priStartResults_; }
	uint32_t priIntrStatus0() const { return priIntrStatus0_; }
	const char *lastStep() const { return lastStep_; }
	int lastRc() const { return lastRc_; }
	uint32_t lastReg() const { return lastReg_; }

private:
	void recordStep(const char *step, int rc, uint32_t reg) {
		lastStep_ = step;
		lastRc_   = rc;
		lastReg_  = reg;
	}

	NativeNvidiaCaps caps_{};
	Ga10bBpmpOps bpmp_{};
	bool hasBpmp_ = false;
	uint32_t activeLtcs_ = 0U;
	uint32_t mcBoot0_ = 0U;
	uint32_t priStartResults_ = 0U;
	uint32_t priIntrStatus0_ = 0U;
	const char *lastStep_ = "init";
	int lastRc_ = 0;
	uint32_t lastReg_ = 0U;
};

} // namespace unixnu::nv

#endif /* UNIXNU_HAL_GA10B_H */
