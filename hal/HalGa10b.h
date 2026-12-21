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
constexpr uint32_t GA10B_BUS_INTR_0                 = 0x00001100U;
constexpr uint32_t GA10B_BUS_BIND_STATUS            = 0x00001710U;
constexpr uint32_t GA10B_BUS_BAR2_BLOCK             = 0x00001714U;
constexpr uint32_t GA10B_TIMER_TIME_0               = 0x00009400U;
constexpr uint32_t GA10B_TIMER_TIME_1               = 0x00009410U;
constexpr uint32_t GA10B_FB_NISO_FLUSH_SYSMEM_ADDR  = 0x00100c10U;
constexpr uint32_t GA10B_FB_MMU_CTRL                = 0x00100c80U;
constexpr uint32_t GA10B_FB_MMU_DEBUG_CTRL          = 0x00100cc4U;
constexpr uint32_t GA10B_FB_MMU_DEBUG_WR            = 0x00100cc8U;
constexpr uint32_t GA10B_FB_MMU_DEBUG_RD            = 0x00100cccU;
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_LO(uint32_t i)   { return 0x00100e24U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_HI(uint32_t i)   { return 0x00100e28U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_GET(uint32_t i)  { return 0x00100e2cU + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_PUT(uint32_t i)  { return 0x00100e30U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_FAULT_BUF_SIZE(uint32_t i) { return 0x00100e34U + i * 20U; }
constexpr uint32_t GA10B_FB_MMU_NUM_ACTIVE_LTCS     = 0x00100ec0U;
constexpr uint32_t GA10B_PRI_RINGMASTER_CMD         = 0x0012004cU;
constexpr uint32_t GA10B_LTC_CBC_CTRL1              = 0x0017e26cU;
constexpr uint32_t GA10B_FB_MMU_WPR_ALLOW_READ      = 0x001fa814U;
constexpr uint32_t GA10B_FB_MMU_WPR_ALLOW_WRITE     = 0x001fa818U;
constexpr uint32_t GA10B_FB_MMU_WPR1_ADDR_LO        = 0x001fa81cU;
constexpr uint32_t GA10B_FB_MMU_WPR1_ADDR_HI        = 0x001fa820U;
constexpr uint32_t GA10B_FB_MMU_WPR2_ADDR_LO        = 0x001fa824U;
constexpr uint32_t GA10B_FB_MMU_WPR2_ADDR_HI        = 0x001fa828U;
constexpr uint32_t GA10B_CTRL_DOORBELL(uint32_t i)  { return 0x00b64000U + i * 8U; }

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
constexpr uint32_t GA10B_RUNLIST_SUBMIT_BASE_LO     = 0x00000080U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT_BASE_HI     = 0x00000084U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT             = 0x00000088U;
constexpr uint32_t GA10B_RUNLIST_SUBMIT_INFO        = 0x0000008cU;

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

	// Submit a runlist base/count via runlist PRI base (`hw_runlist_ga10b.h`).
	int submitRunlist(
		const NvidiaMmioOps &mmio,
		uint32_t runlistPriBase,
		uint64_t runlistPhys,
		uint32_t numEntries);

	// RMW NV_PMC_ENABLE (`mc_ga10b_fusa.c:142-157`) with readback verification.
	int setMcEnableMask(const NvidiaMmioOps &mmio, uint32_t unitMask, bool enable);

	uint32_t activeLtcs() const { return activeLtcs_; }
	uint32_t mcBoot0() const { return mcBoot0_; }

private:
	NativeNvidiaCaps caps_{};
	Ga10bBpmpOps bpmp_{};
	bool hasBpmp_ = false;
	uint32_t activeLtcs_ = 0U;
	uint32_t mcBoot0_ = 0U;
};

} // namespace unixnu::nv

#endif /* UNIXNU_HAL_GA10B_H */
