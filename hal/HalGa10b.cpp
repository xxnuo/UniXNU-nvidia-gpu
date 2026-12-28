// SPDX-License-Identifier: BSD-2-Clause-Patent
// Orin GA10B (0x17b, SM87) bare-metal HAL implementation.

#include "HalGa10b.h"

#include <string.h>

namespace unixnu::nv {

// Exact 17 prod/encrypted firmware blobs inventoried in `UniXNU-orin/proprietary-files.txt`
// from `/lib/firmware/nvidia/ga10b/`.
static const NvidiaFirmwareSpec kGa10bFirmwareList[] = {
	{"nvidia/ga10b/acr-gsp.data.encrypt.bin.prod",                  9472U},
	{"nvidia/ga10b/acr-gsp.manifest.encrypt.bin.out.bin.prod",      2048U},
	{"nvidia/ga10b/acr-gsp.text.encrypt.bin.prod",                 28672U},
	{"nvidia/ga10b/fecs_encrypt_prod.bin",                           272U},
	{"nvidia/ga10b/fecs_pkc_sig_encrypt.bin",                       2248U},
	{"nvidia/ga10b/gpccs_encrypt_prod.bin",                          272U},
	{"nvidia/ga10b/gpccs_pkc_sig_encrypt.bin",                      2248U},
	{"nvidia/ga10b/gpmu_ucode_next_prod_desc.bin",                    92U},
	{"nvidia/ga10b/gpmu_ucode_next_prod_image.bin",               172032U},
	{"nvidia/ga10b/NETA_img_prod_encrypted.bin",                  142960U},
	{"nvidia/ga10b/NETB_img_prod_encrypted.bin",                  142960U},
	{"nvidia/ga10b/NETC_img_prod_encrypted.bin",                  134000U},
	{"nvidia/ga10b/NETD_img_prod_encrypted.bin",                  142960U},
	{"nvidia/ga10b/pmu_pkc_prod_sig.bin",                           2248U},
	{"nvidia/ga10b/safety-scheduler.data.encrypt.bin.prod",         3072U},
	{"nvidia/ga10b/safety-scheduler.manifest.encrypt.bin.out.bin.prod", 2048U},
	{"nvidia/ga10b/safety-scheduler.text.encrypt.bin.prod",        13824U},
};

HalGa10b::HalGa10b(const Ga10bBpmpOps *bpmp) {
	caps_.abiVersion      = NATIVE_NV_ABI_VERSION;
	caps_.chipId          = NATIVE_NV_CHIP_GA10B;
	caps_.smVersion       = 87U;
	caps_.ioCoherent      = 1U;
	caps_.classGpfifo     = 0xC76FU; // AMPERE_CHANNEL_GPFIFO_B (verified live)
	caps_.class3d         = 0xC797U; // AMPERE_B (verified live)
	caps_.classCompute    = 0xC7C0U; // AMPERE_COMPUTE_B (verified live)
	caps_.classCopy       = 0xC7B5U; // AMPERE_DMA_COPY_B (verified live)
	caps_.qmdSizeBytes    = 256U;
	caps_.sphSizeBytes    = 128U; // SPH v4 (32 dwords) for sm >= 73 (Mesa nak/sph.rs)
	caps_.numGpc          = 2U;      // Verified live via GET_CHARACTERISTICS
	caps_.numTpcPerGpc    = 4U;      // 8 TPCs / 16 SMs
	caps_.pageTableLevels = 5U;
	caps_.bigPageSize     = 65536U;
	caps_.vaRangeStart    = 0x0000000100000000ULL;
	caps_.vaRangeEnd      = 0x0000002000000000ULL;

	if (bpmp != nullptr) {
		bpmp_ = *bpmp;
		hasBpmp_ = true;
	}
}

NvidiaBarRegion HalGa10b::barRegion(uint32_t index) const {
	switch (index) {
	case 0: return {GA10B_BAR0_PHYS, GA10B_BAR0_SIZE};
	case 1: return {GA10B_BAR1_PHYS, GA10B_BAR1_SIZE};
	case 2: return {GA10B_CTRL_PHYS, GA10B_CTRL_SIZE};
	default: return {0ULL, 0ULL};
	}
}

NvidiaIrqInfo HalGa10b::irqInfo() const {
	return {GA10B_IRQ_STALL0, GA10B_IRQ_STALL1, GA10B_IRQ_STALL2, GA10B_IRQ_NONSTALL};
}

size_t HalGa10b::firmwareCount() const {
	return sizeof(kGa10bFirmwareList) / sizeof(kGa10bFirmwareList[0]);
}

const NvidiaFirmwareSpec *HalGa10b::firmwareList() const {
	return kGa10bFirmwareList;
}

int HalGa10b::powerAndReset(const NvidiaMmioOps &mmio) {
	if (!mmio.read32 || !mmio.write32) {
		recordStep("powerAndReset.args", NNV_ERR_INVALID_ARG, 0U);
		return NNV_ERR_INVALID_ARG;
	}

	if (hasBpmp_) {
		if (bpmp_.pgSetState) {
			int prc = bpmp_.pgSetState(bpmp_.ctx, GA10B_BPMP_PD_GPU, 1U);
			if (prc != 0) {
				recordStep("pg_on", prc, GA10B_BPMP_PD_GPU);
				return NNV_ERR_HW_FAULT;
			}
		}
		// Match `linux-nvgpu` `ga10b_tegra_unrailgate` & `platform_ga10b_tegra.c:66-72,314-316`:
		// unrailgate PD 0x23, enable clocks (`fuse`, `sysclk`, `gpc0clk`, `gpc1clk`),
		// and lock GPU clock rates to matched frequency.
		if (bpmp_.clkEnable) {
			const uint32_t clks[4] = {
				GA10B_BPMP_CLK_FUSE,
				GA10B_BPMP_CLK_GPU_SYS,
				GA10B_BPMP_CLK_GPU_GPC0,
				GA10B_BPMP_CLK_GPU_GPC1,
			};
			const char *names[4] = {"clk_fuse", "clk_sys", "clk_gpc0", "clk_gpc1"};
			for (size_t i = 0U; i < 4U; ++i) {
				int prc = bpmp_.clkEnable(bpmp_.ctx, clks[i]);
				if (prc != 0) {
					recordStep(names[i], prc, clks[i]);
					return NNV_ERR_HW_FAULT;
				}
			}
		}
		if (bpmp_.clkSetRate) {
			const uint32_t rateClks[3] = {
				GA10B_BPMP_CLK_GPU_SYS,
				GA10B_BPMP_CLK_GPU_GPC0,
				GA10B_BPMP_CLK_GPU_GPC1,
			};
			bool allOk = true;
			int64_t gpc0Actual = 0;
			for (size_t i = 0U; i < 3U; ++i) {
				int64_t actual = 0;
				if (bpmp_.clkSetRate(bpmp_.ctx, rateClks[i], GA10B_BPMP_DEFAULT_CLK_HZ, &actual) != 0) {
					allOk = false;
				} else if (rateClks[i] == GA10B_BPMP_CLK_GPU_GPC0 && actual > 0) {
					gpc0Actual = actual;
				}
			}
			if (allOk) {
				currentClkHz_ = (gpc0Actual > 0)
					? static_cast<uint64_t>(gpc0Actual)
					: static_cast<uint64_t>(GA10B_BPMP_DEFAULT_CLK_HZ);
			}
		}
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, 20U);
		}
		// Note: Tegra234 production BPMP-FW rejects MRQ_RESET(0x13) with -BPMP_EACCES (-13);
		// PD 0x23 unrailgate + clocks already bring GA10B out of reset cleanly (MC_BOOT_0=0xb7b000a1).
	}

	// Read MC_BOOT_0; avoid clobbering reserved or perfmon bits in MC_ENABLE
	// (explicit unit resets go through setMcEnableMask with RMW + readback).
	mcBoot0_ = mmio.read32(mmio.ctx, 0U, GA10B_MC_BOOT_0);
	if (mmio.delayUs) {
		mmio.delayUs(mmio.ctx, 10U);
	}
	recordStep("mc_boot0", NNV_OK, mcBoot0_);
	return NNV_OK;
}

int HalGa10b::setGpuClockRateHz(uint64_t rateHz, uint64_t *appliedHzOut) {
	if (rateHz == 0ULL || rateHz > 0x7FFFFFFFFFFFFFFFULL) {
		return NNV_ERR_INVALID_ARG;
	}
	if (!hasBpmp_ || !bpmp_.clkSetRate) {
		return NNV_ERR_UNSUPPORTED;
	}

	uint64_t prevHz = currentClkHz_;
	if (prevHz == 0ULL && bpmp_.clkGetRate) {
		int64_t queried = 0;
		if (bpmp_.clkGetRate(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC0, &queried) == 0 && queried > 0) {
			prevHz = static_cast<uint64_t>(queried);
			currentClkHz_ = prevHz;
		}
	}
	if (prevHz != 0ULL && rateHz == prevHz) {
		if (appliedHzOut) {
			*appliedHzOut = prevHz;
		}
		return NNV_OK;
	}

	// Keep sysclk >= gpcclk throughout the glitchless NAFLL transition window:
	//   Scale UP:   GPU_SYS (0x130) -> GPU_GPC0 (0x29) -> GPU_GPC1 (0xec)
	//   Scale DOWN: GPU_GPC1 (0xec) -> GPU_GPC0 (0x29) -> GPU_SYS (0x130)
	const bool scaleDown = (prevHz != 0ULL && rateHz < prevHz);
	const uint32_t orderUp[3] = {
		GA10B_BPMP_CLK_GPU_SYS,
		GA10B_BPMP_CLK_GPU_GPC0,
		GA10B_BPMP_CLK_GPU_GPC1,
	};
	const uint32_t orderDown[3] = {
		GA10B_BPMP_CLK_GPU_GPC1,
		GA10B_BPMP_CLK_GPU_GPC0,
		GA10B_BPMP_CLK_GPU_SYS,
	};
	const uint32_t *clks = scaleDown ? orderDown : orderUp;

	int64_t gpc0Actual = 0;
	for (size_t i = 0U; i < 3U; ++i) {
		int64_t actual = 0;
		const int rc = bpmp_.clkSetRate(bpmp_.ctx, clks[i], static_cast<int64_t>(rateHz), &actual);
		if (rc != 0) {
			// Roll back already-modified clocks in reverse order so sysclk >= gpcclk holds during rollback too.
			if (prevHz != 0ULL) {
				for (size_t j = i; j > 0U; --j) {
					(void)bpmp_.clkSetRate(bpmp_.ctx, clks[j - 1U], static_cast<int64_t>(prevHz), nullptr);
				}
			}
			recordStep("setGpuClockRateHz", rc, clks[i]);
			return NNV_ERR_HW_FAULT;
		}
		if (clks[i] == GA10B_BPMP_CLK_GPU_GPC0 && actual > 0) {
			gpc0Actual = actual;
		}
	}

	const uint64_t applied = (gpc0Actual > 0) ? static_cast<uint64_t>(gpc0Actual) : rateHz;
	currentClkHz_ = applied;
	if (appliedHzOut) {
		*appliedHzOut = applied;
	}
	return NNV_OK;
}

size_t HalGa10b::buildValidatedOppTable(
	uint64_t *outOppsHz,
	size_t maxOpps,
	uint64_t *bootRateHzOut) const {
	if (!outOppsHz || maxOpps == 0U || !hasBpmp_ || !bpmp_.clkSetRate) {
		return 0U;
	}

	int64_t bootHz = 0;
	if (bpmp_.clkGetRate) {
		if (bpmp_.clkGetRate(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC0, &bootHz) != 0 || bootHz <= 0) {
			return 0U;
		}
		if (bootRateHzOut) {
			*bootRateHzOut = static_cast<uint64_t>(bootHz);
		}
	} else if (currentClkHz_ != 0ULL) {
		bootHz = static_cast<int64_t>(currentClkHz_);
		if (bootRateHzOut) {
			*bootRateHzOut = currentClkHz_;
		}
	} else {
		return 0U;
	}

	if (bpmp_.clkGetFlags) {
		uint32_t flags = 0U;
		if (bpmp_.clkGetFlags(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC0, &flags) == 0) {
			if ((flags & GA10B_BPMP_CLK_RATE_PARENT_CHG_DENIED) != 0U ||
			    (flags & GA10B_BPMP_CLK_HAS_SET_RATE) == 0U) {
				return 0U;
			}
		}
	}

	static const uint64_t kCandidates[GA10B_DVFS_DEFAULT_OPP_COUNT] = {
		GA10B_DVFS_OPP_306_MHZ,
		GA10B_DVFS_OPP_510_MHZ,
		GA10B_DVFS_OPP_714_MHZ,
		GA10B_DVFS_OPP_918_MHZ,
		GA10B_DVFS_OPP_1122_MHZ,
		GA10B_DVFS_OPP_1300P5_MHZ,
	};

	uint64_t minHz = 114750000ULL;
	uint64_t maxHz = GA10B_DVFS_OPP_1300P5_MHZ;
	if (static_cast<uint64_t>(bootHz) > maxHz) {
		maxHz = static_cast<uint64_t>(bootHz);
	}

	if (bpmp_.clkRoundRate) {
		int64_t rMin = 0;
		int64_t rMax = 0;
		if (bpmp_.clkRoundRate(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC0, 0LL, &rMin) == 0 && rMin > 0) {
			minHz = static_cast<uint64_t>(rMin);
		}
		int rcMax = bpmp_.clkRoundRate(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC0, 0x7FFFFFFFFFFFFFFFLL, &rMax);
		if (rcMax != 0 || rMax <= 0) {
			rcMax = bpmp_.clkRoundRate(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC0, GA10B_BPMP_DEFAULT_CLK_HZ, &rMax);
			if (rcMax != 0 || rMax <= 0) {
				return 0U;
			}
		}
		maxHz = static_cast<uint64_t>(rMax);
		if (maxHz < minHz) {
			minHz = maxHz;
		}
	}

	size_t count = 0U;
	auto appendUniqueSorted = [&](uint64_t hz) {
		if (hz == 0ULL) {
			return;
		}
		constexpr uint64_t kDedupTolHz = 1000000ULL; // 1 MHz NAFLL step dedup tolerance
		for (size_t i = 0U; i < count; ++i) {
			const uint64_t diff = (outOppsHz[i] > hz) ? (outOppsHz[i] - hz) : (hz - outOppsHz[i]);
			if (diff <= kDedupTolHz) {
				return;
			}
		}
		if (count >= maxOpps) {
			return;
		}
		size_t pos = count;
		while (pos > 0U && outOppsHz[pos - 1U] > hz) {
			outOppsHz[pos] = outOppsHz[pos - 1U];
			--pos;
		}
		outOppsHz[pos] = hz;
		++count;
	};

	for (size_t i = 0U; i < GA10B_DVFS_DEFAULT_OPP_COUNT; ++i) {
		uint64_t req = kCandidates[i];
		if (req < minHz) req = minHz;
		if (req > maxHz) req = maxHz;
		uint64_t eff = req;
		if (bpmp_.clkRoundRate) {
			int64_t rounded = 0;
			if (bpmp_.clkRoundRate(bpmp_.ctx, GA10B_BPMP_CLK_GPU_GPC0, static_cast<int64_t>(req), &rounded) != 0 ||
			    rounded <= 0) {
				continue;
			}
			eff = static_cast<uint64_t>(rounded);
			if (eff < minHz) eff = minHz;
			if (eff > maxHz) eff = maxHz;
		}
		appendUniqueSorted(eff);
	}
	if (bpmp_.clkRoundRate) {
		appendUniqueSorted(maxHz);
	}
	return count;
}

int HalGa10b::setMcEnableMask(const NvidiaMmioOps &mmio, uint32_t unitMask, bool enable) {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	constexpr uint32_t kMcPerfmonBit = (1U << 28U);
	if ((unitMask & kMcPerfmonBit) != 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	if (enable && mmio.delayUs) {
		mmio.delayUs(mmio.ctx, 20U);
	}
	uint32_t cur = mmio.read32(mmio.ctx, 0U, GA10B_MC_ENABLE);
	uint32_t want = enable ? (cur | unitMask) : (cur & ~unitMask);
	mmio.write32(mmio.ctx, 0U, GA10B_MC_ENABLE, want);
	uint32_t got = mmio.read32(mmio.ctx, 0U, GA10B_MC_ENABLE);
	if (mmio.delayUs) {
		mmio.delayUs(mmio.ctx, 20U);
	}
	return (got == want) ? NNV_OK : NNV_ERR_HW_FAULT;
}

int HalGa10b::readWprWindow(const NvidiaMmioOps &mmio, uint64_t *baseOut, uint64_t *sizeOut) {
	if (!mmio.read32 || !baseOut || !sizeOut) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact decoding from `fb_ga10b_fusa.c:163-183` (val bits [31:4] shifted left 12).
	uint32_t loVal = (mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_WPR1_ADDR_LO) >> 4U) & 0x0FFFFFFFU;
	uint32_t hiVal = (mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_WPR1_ADDR_HI) >> 4U) & 0x0FFFFFFFU;
	uint64_t start = static_cast<uint64_t>(loVal) << 12U;
	uint64_t end   = static_cast<uint64_t>(hiVal) << 12U;
	if (end < start) {
		return NNV_ERR_HW_FAULT;
	}
	*baseOut = start;
	*sizeOut = end - start;
	return NNV_OK;
}

int HalGa10b::initFaultBuffer(const NvidiaMmioOps &mmio, uint64_t faultBufPhys, uint32_t sizeBytes) {
	if (!mmio.write32 || (faultBufPhys & 0xFFFULL) != 0ULL || sizeBytes < 4096U || (sizeBytes % 32U) != 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	// Program non-replayable fault buffer index 0 (`hw_fb_ga10b.h:189-213`).
	uint32_t lo = static_cast<uint32_t>((faultBufPhys >> 12U) & 0xFFFFFU) << 12U;
	uint32_t hi = static_cast<uint32_t>(faultBufPhys >> 32U);
	uint32_t entries = sizeBytes / 32U;

	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_LO(0U), lo);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_HI(0U), hi);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_GET(0U), 0U);
	// Enable fault buffer (bit 31) and overflow interrupt (bit 29).
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_SIZE(0U),
	             (entries & 0xFFFFFU) | (1U << 29U) | (1U << 31U));
	return NNV_OK;
}

int HalGa10b::enablePrivRing(
	const NvidiaMmioOps &mmio,
	uint32_t *startResultsOut,
	uint32_t *intrStatus0Out) {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	constexpr uint32_t kMaxRetries = 60U;
	constexpr uint32_t kPollDelayUs = 500U;

	mmio.write32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_CMD, 0x00000004U);
	uint32_t retry = 0U;
	while (mmio.read32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_CMD) != 0U && retry < kMaxRetries) {
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, kPollDelayUs);
		}
		++retry;
	}
	uint32_t startRes = mmio.read32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_START_RESULTS);
	uint32_t intr0 = mmio.read32(mmio.ctx, 0U, GA10B_PRI_RINGMASTER_INTR_STATUS0);
	priStartResults_ = startRes;
	priIntrStatus0_ = intr0;
	if (startResultsOut) *startResultsOut = startRes;
	if (intrStatus0Out) *intrStatus0Out = intr0;
	if (retry == kMaxRetries) {
		return NNV_ERR_TIMEOUT;
	}
	return ((startRes & 0x1U) != 0U) ? NNV_OK : NNV_ERR_HW_FAULT;
}

static int pollMcDeviceEnable(const NvidiaMmioOps &mmio, uint32_t want) {
	constexpr uint32_t kMaxPolls = 50U;
	constexpr uint32_t kPollUs = 10U;
	uint32_t got = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
	for (uint32_t i = 0U; i < kMaxPolls && got != want; ++i) {
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, kPollUs);
		}
		got = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
	}
	return (got == want) ? NNV_OK : NNV_ERR_TIMEOUT;
}

int HalGa10b::enableEngines(
	const NvidiaMmioOps &mmio,
	const Ga10bTopDevice *devs,
	size_t devCount,
	uint32_t *devEnReadbackOut) const {
	if (!mmio.read32 || !mmio.write32 || !devs) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t grMask = 0U;
	uint32_t lceMask = 0U;
	for (size_t i = 0U; i < devCount; ++i) {
		const Ga10bTopDevice &d = devs[i];
		if (!d.isEngine || d.resetId >= 32U) {
			continue;
		}
		if (d.typeEnum == GA10B_DEVTYPE_GRAPHICS) {
			grMask |= (1U << d.resetId);
		} else if (d.typeEnum == GA10B_DEVTYPE_LCE) {
			lceMask |= (1U << d.resetId);
		}
	}

	int rc = NNV_OK;
	// Match `nvgpu_gr_enable_hw` (`gr.c:637-657`) + `ga10b_gr_init_reset_gpcs` (`gr_init_ga10b_fusa.c:427-444`)
	// before ACR accesses FECS/GPCCS.
	if (grMask != 0U) {
		uint32_t cur = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
		uint32_t dis = cur & ~grMask;
		mmio.write32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U), dis);
		int drc = pollMcDeviceEnable(mmio, dis);
		if (drc != NNV_OK) {
			rc = drc;
		}

		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL, 0U);
		(void)mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL);
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, 20U);
		}
		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL, 1U);
		(void)mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_ENGINE_RESET_CTL);
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, 20U);
		}
		for (uint32_t g = 0U; g < caps_.numGpc; ++g) {
			uint32_t gpcRstReg = GA10B_GR_GPC0_GPCCS_ENGINE_RESET_CTL + g * GA10B_GR_GPC_STRIDE;
			for (uint32_t retry = 0U; retry < 10U; ++retry) {
				if ((mmio.read32(mmio.ctx, 0U, gpcRstReg) & 0x1U) == 1U) {
					break;
				}
				if (mmio.delayUs) {
					mmio.delayUs(mmio.ctx, 10U);
				}
			}
		}

		cur = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
		uint32_t en = cur | grMask;
		mmio.write32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U), en);
		int erc = pollMcDeviceEnable(mmio, en);
		if (erc != NNV_OK) {
			rc = erc;
		}
	}

	if (lceMask != 0U) {
		uint32_t cur = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
		uint32_t en = cur | lceMask;
		mmio.write32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U), en);
		int erc = pollMcDeviceEnable(mmio, en);
		if (erc != NNV_OK) {
			rc = erc;
		}
		// Extra CE PRI read per `ga10b_ce_request_idle` (`ce_ga10b_fusa.c:253-260`) exits RESET0.
		for (size_t i = 0U; i < devCount; ++i) {
			if (devs[i].typeEnum == GA10B_DEVTYPE_LCE) {
				(void)mmio.read32(mmio.ctx, 0U, GA10B_CE_INTR_STATUS(devs[i].instId));
			}
		}
	}

	if (devEnReadbackOut) {
		*devEnReadbackOut = mmio.read32(mmio.ctx, 0U, GA10B_MC_DEVICE_ENABLE(0U));
	}
	return rc;
}

int HalGa10b::initMemoryAndRings(const NvidiaMmioOps &mmio) {
	if (!mmio.read32 || !mmio.write32) {
		recordStep("initMemoryAndRings.args", NNV_ERR_INVALID_ARG, 0U);
		return NNV_ERR_INVALID_ARG;
	}
	// Read active LTC count field bits [4:0] (`hw_fb_ga10b.h:281` `fb_mmu_num_active_ltcs_count_v`).
	activeLtcs_ = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_NUM_ACTIVE_LTCS) & 0x1FU;
	int prc = enablePrivRing(mmio, &priStartResults_, &priIntrStatus0_);
	if (prc != NNV_OK) {
		recordStep("priv_ring", prc, priStartResults_);
		return prc;
	}
	// Note: `configureFbAtomicMode` runs AFTER ACR boot per `nvgpu_init.c:989-995` (Bug 3268664).
	// Clear any pending bus interrupt status.
	mmio.write32(mmio.ctx, 0U, GA10B_BUS_INTR_0, 0xFFFFFFFFU);
	recordStep("initMemoryAndRings.ok", NNV_OK, activeLtcs_);
	return NNV_OK;
}

int HalGa10b::ringDoorbell(const NvidiaMmioOps &mmio, uint32_t runlistId, uint32_t token) {
	if (!mmio.write32 || runlistId > 0x7FU) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact GA10B path (`hal_ga10b.c:1359` -> `tu104_usermode_ring_doorbell`):
	// write `ctrl_doorbell_vector_f(chid) | ctrl_doorbell_runlist_id_f(runlistId)`
	// to `BAR0 + func_full_phys_offset(0x00b80000) + func_doorbell(0x00030090)`.
	uint32_t val = (token & 0xFFFU) | ((runlistId & 0x7FU) << 16U);
	mmio.write32(mmio.ctx, 0U, GA10B_FUNC_DOORBELL_BAR0, val);
	return NNV_OK;
}

uint64_t HalGa10b::readGpuTimerNs(const NvidiaMmioOps &mmio) {
	if (!mmio.read32) {
		return 0ULL;
	}
	// Safe high-low-high read against 32-bit rollover (`hw_timer_ga10b.h`).
	uint32_t hi1, lo, hi2;
	do {
		hi1 = mmio.read32(mmio.ctx, 0U, GA10B_TIMER_TIME_1);
		lo  = mmio.read32(mmio.ctx, 0U, GA10B_TIMER_TIME_0);
		hi2 = mmio.read32(mmio.ctx, 0U, GA10B_TIMER_TIME_1);
	} while (hi1 != hi2);
	return (static_cast<uint64_t>(hi1) << 32U) | lo;
}

void HalGa10b::acknowledgeFault(const NvidiaMmioOps &mmio, uint32_t newGetPtr) {
	if (!mmio.write32) {
		return;
	}
	// Write updated GET pointer and clear overflow/corrupted bits (31/30).
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_BUF_GET(0U),
	             (newGetPtr & 0xFFFFFU) | (1U << 30U) | (1U << 31U));
}

void HalGa10b::buildAcrDesc(
	Ga10bRmRiscvAcrDescWrapper *out,
	uint64_t nonWprBlobPhys,
	uint32_t nonWprBlobSize,
	uint32_t regionId) {
	memset(out, 0, sizeof(*out));
	out->genericHdr.identifier = GA10B_WPR_HDR_ID_ACR_DESC;
	out->genericHdr.version    = GA10B_ACR_DESC_HDR_VER_1;
	out->genericHdr.size       = static_cast<uint32_t>(sizeof(*out));
	out->riscvAcrDescV1.regionDesc[0].regionId        = regionId;
	out->riscvAcrDescV1.regionDesc[0].nonWprBlobStart = nonWprBlobPhys;
	out->riscvAcrDescV1.regionDesc[0].nonWprBlobSize  = nonWprBlobSize;
}

int HalGa10b::submitRunlist(
	const NvidiaMmioOps &mmio,
	uint32_t runlistPriBase,
	uint64_t runlistPhys,
	uint32_t numEntries) {
	if (!mmio.write32 || (runlistPhys & 0x3FFULL) != 0ULL || numEntries == 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	if (mmio.read32) {
		bool ready = false;
		for (uint32_t i = 0U; i < 2000U; ++i) {
			if ((mmio.read32(mmio.ctx, 0U, runlistPriBase + GA10B_RUNLIST_SUBMIT_INFO) &
			     GA10B_RUNLIST_SUBMIT_INFO_PENDING) == 0U) {
				ready = true;
				break;
			}
			if (mmio.delayUs) mmio.delayUs(mmio.ctx, 2U);
		}
		if (!ready) {
			return NNV_ERR_TIMEOUT;
		}
	}
	// Exact `hw_runlist_ga10b.h:122-134` + `runlist_fifo_ga10b_fusa.c:39-76`:
	// align shift = 10, target bits [1:0] = sys_mem_coherent(2) / noncoherent(3), hi[7:0].
	uint32_t target = isIoCoherent() ? 0x2U : 0x3U;
	uint32_t lo = ((static_cast<uint32_t>(runlistPhys >> 10U) & 0x3FFFFFU) << 10U) | target;
	uint32_t hi = static_cast<uint32_t>(runlistPhys >> 32U) & 0xFFU;
	mmio.write32(mmio.ctx, 0U, runlistPriBase + GA10B_RUNLIST_SUBMIT_BASE_LO, lo);
	mmio.write32(mmio.ctx, 0U, runlistPriBase + GA10B_RUNLIST_SUBMIT_BASE_HI, hi);
	// Submit count in [15:0] (HW runlist submission).
	mmio.write32(mmio.ctx, 0U, runlistPriBase + GA10B_RUNLIST_SUBMIT, numEntries & 0xFFFFU);
	if (mmio.read32) {
		bool done = false;
		for (uint32_t i = 0U; i < 2000U; ++i) {
			if ((mmio.read32(mmio.ctx, 0U, runlistPriBase + GA10B_RUNLIST_SUBMIT_INFO) &
			     GA10B_RUNLIST_SUBMIT_INFO_PENDING) == 0U) {
				done = true;
				break;
			}
			if (mmio.delayUs) mmio.delayUs(mmio.ctx, 2U);
		}
		if (!done) {
			return NNV_ERR_TIMEOUT;
		}
	}
	return NNV_OK;
}

static inline uint32_t alignUpU32(uint32_t v, uint32_t a) {
	return (v + (a - 1U)) & ~(a - 1U);
}

static inline uint32_t log2Pow2U32(uint32_t v) {
	uint32_t r = 0U;
	while ((v >>= 1U) != 0U) ++r;
	return r;
}

static inline uint32_t pbHdrInc(uint32_t subch, uint32_t mthd, uint32_t count) {
	return (1U << 29U) | ((count & 0x1FFFU) << 16U) | ((subch & 0x7U) << 13U) | ((mthd >> 2U) & 0x0FFFU);
}

int HalGa10b::parseTopDevices(
	const NvidiaMmioOps &mmio,
	Ga10bTopDevice *out,
	size_t maxCount,
	size_t *countOut) const {
	if (!mmio.read32 || !out || !countOut || maxCount == 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t cfg = mmio.read32(mmio.ctx, 0U, GA10B_TOP_DEVICE_INFO_CFG);
	uint32_t ver = cfg & 0xFU;
	uint32_t numRows = (cfg >> 20U) & 0xFFFU;
	if (ver != 2U) {
		return NNV_ERR_HW_FAULT;
	}
	size_t count = 0U;
	uint32_t tok = 0U;
	while (tok < numRows && count < maxCount) {
		uint32_t rows[3] = {0U, 0U, 0U};
		while (tok < numRows) {
			rows[0] = mmio.read32(mmio.ctx, 0U, GA10B_TOP_DEVICE_INFO2(tok++));
			if (rows[0] != 0U) break;
		}
		if (rows[0] == 0U) {
			break;
		}
		// Require chain bit on row 0 (`top_ga10b_fusa.c:49-56`).
		if (((rows[0] >> 31U) & 0x1U) == 0U || tok >= numRows) {
			break;
		}
		rows[1] = mmio.read32(mmio.ctx, 0U, GA10B_TOP_DEVICE_INFO2(tok++));
		if (((rows[1] >> 31U) & 0x1U) != 0U && tok < numRows) {
			rows[2] = mmio.read32(mmio.ctx, 0U, GA10B_TOP_DEVICE_INFO2(tok++));
		}
		Ga10bTopDevice d{};
		d.typeEnum  = (rows[0] >> 24U) & 0x7FU;
		d.instId    = (rows[0] >> 16U) & 0xFFU;
		d.faultId   = rows[0] & 0x7FFU;
		d.resetId   = rows[1] & 0xFFU;
		d.priBase   = ((rows[1] >> 8U) & 0xFFFFU) << 8U;
		d.isEngine  = ((rows[1] >> 30U) & 0x1U) != 0U;
		d.rlengId   = rows[2] & 0x3U;
		d.rlPriBase = ((rows[2] >> 10U) & 0xFFFFU) << 10U;
		if (d.isEngine && d.rlPriBase != 0U) {
			uint32_t dbCfg = mmio.read32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_DB_CONFIG);
			d.runlistId = (dbCfg >> 16U) & 0xFFFFU;
			uint32_t chCfg = mmio.read32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_CH_CONFIG);
			d.chramBar0Offset = ((chCfg >> 4U) & 0x0FFFFFFFU) << 4U;
			uint32_t st1 = mmio.read32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_ENGINE_STATUS1(d.rlengId));
			d.intrId = (st1 >> 16U) & 0x1FU;
		}
		out[count++] = d;
	}
	*countOut = count;
	return NNV_OK;
}

int HalGa10b::configureFbAtomicMode(const NvidiaMmioOps &mmio) const {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact `ga10b_fb_set_atomic_mode` (`fb_ga10b_fusa.c:26-68`).
	uint32_t mmuCtrl = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL);
	mmuCtrl &= ~((0x3U << 24U) | (1U << 27U));
	mmuCtrl |= (0x2U << 24U);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL, mmuCtrl);

	uint32_t fbhub = mmio.read32(mmio.ctx, 0U, GA10B_FB_FBHUB_NUM_ACTIVE_LTCS);
	fbhub |= (1U << 25U); // HUB_SYS_ATOMIC_MODE = USE_RMW
	mmio.write32(mmio.ctx, 0U, GA10B_FB_FBHUB_NUM_ACTIVE_LTCS, fbhub);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(0U), fbhub);

	uint32_t hshubCfg = mmio.read32(mmio.ctx, 0U, GA10B_FB_HSHUB_PRG_CONFIG(0U));
	uint32_t numHshubs = (hshubCfg >> 1U) & 0x3U;
	for (uint32_t i = 0U; i < numHshubs; ++i) {
		if (mmio.read32(mmio.ctx, 0U, GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(i)) != fbhub) {
			mmio.write32(mmio.ctx, 0U, GA10B_FB_HSHUB_NUM_ACTIVE_LTCS(i), fbhub);
		}
	}

	// Match `ga10b_ltc_init_fs_state` (`ltc_ga10b_fusa.c:41-57`): disable Post-L2 Compression.
	uint32_t mgmt1 = mmio.read32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_1);
	mgmt1 &= ~((1U << 7U) | (1U << 29U));
	mmio.write32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_1, mgmt1);

	// Match `ga10b_set_default_l2_max_ways_evict_last` (`ltc_ga10b_fusa.c:98-115`):
	// set max_evict_last=16 only when unconfigured (0) so existing fuse/HW defaults stay intact.
	uint32_t mgmt0 = mmio.read32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_0);
	if ((mgmt0 & GA10B_LTC_TSTG_SET_MGMT_0_MAX_EVICT_LAST_MASK) == 0U) {
		mgmt0 |= (GA10B_LTC_TSTG_SET_MGMT_0_MAX_EVICT_LAST_DEFAULT << GA10B_LTC_TSTG_SET_MGMT_0_MAX_EVICT_LAST_SHIFT);
		mmio.write32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_0, mgmt0);
	}

	// Match `NVGPU_ERRATA_200601972` (`ltc_ga10b_fusa.c:60-73`, `hal_ga10b.c:2047`):
	// run post-ACR (`nvgpu_init.c:1150-1158`) to set disallow_clean_ce_imm | disallow_clean_fclr_imm.
	uint32_t mgmt3 = mmio.read32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_3);
	mgmt3 |= (1U << 23U) | (1U << 21U);
	mmio.write32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_3, mgmt3);

	// Match `nvgpu_ltc_set_enabled(g, true)` (`ltc_gm20b.c:94-108`): ensure L2 bypass is cleared.
	uint32_t mgmt2 = mmio.read32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_2);
	mmio.write32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_2, mgmt2 & ~GA10B_LTC_TSTG_SET_MGMT_2_L2_BYPASS);

	// Match post-ACR LTC clock-gating `.prod` tables (`nvgpu_init.c:1174`, `ga10b_gating_reglist.c:103-107,281-287`).
	mmio.write32(mmio.ctx, 0U, 0x0017e050U, 0x00000000U);
	mmio.write32(mmio.ctx, 0U, 0x0017e35cU, 0x00000000U);
	mmio.write32(mmio.ctx, 0U, 0x0017e030U, 0x00000044U);
	mmio.write32(mmio.ctx, 0U, 0x0017e040U, 0x00000044U);
	mmio.write32(mmio.ctx, 0U, 0x0017e3e0U, 0x00000044U);
	mmio.write32(mmio.ctx, 0U, 0x0017e3c8U, 0x00000044U);
	return NNV_OK;
}

int HalGa10b::flushFb(const NvidiaMmioOps &mmio) const {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	mmio.write32(mmio.ctx, 0U, GA10B_FLUSH_FB_FLUSH, 1U);
	for (uint32_t i = 0U; i < 2000U; ++i) {
		if ((mmio.read32(mmio.ctx, 0U, GA10B_FLUSH_FB_FLUSH) & 0x3U) == 0U) {
			return NNV_OK;
		}
		if (i >= 128U && mmio.delayUs) {
			mmio.delayUs(mmio.ctx, (i < 256U) ? 1U : 5U);
		}
	}
	return NNV_ERR_TIMEOUT;
}

int HalGa10b::flushL2(const NvidiaMmioOps &mmio, bool invalidate) const {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	// Match Linux nvgpu `gk20a_mm_l2_flush`: flush dirty L2 lines, optionally invalidate
	// clean sysmem lines, and spin briefly before sleeping so ~2-5us HW flushes pay 0 IODelay.
	mmio.write32(mmio.ctx, 0U, GA10B_FLUSH_L2_FLUSH_DIRTY, 1U);
	bool cleanDone = false;
	for (uint32_t i = 0U; i < 4000U; ++i) {
		if ((mmio.read32(mmio.ctx, 0U, GA10B_FLUSH_L2_FLUSH_DIRTY) & 0x3U) == 0U) {
			cleanDone = true;
			break;
		}
		if (i >= 128U && mmio.delayUs) {
			mmio.delayUs(mmio.ctx, (i < 256U) ? 1U : 5U);
		}
	}
	if (!cleanDone) {
		return NNV_ERR_TIMEOUT;
	}
	if (invalidate) {
		mmio.write32(mmio.ctx, 0U, GA10B_FLUSH_L2_SYSTEM_INVALIDATE, 1U);
		bool invDone = false;
		for (uint32_t i = 0U; i < 4000U; ++i) {
			if ((mmio.read32(mmio.ctx, 0U, GA10B_FLUSH_L2_SYSTEM_INVALIDATE) & 0x3U) == 0U) {
				invDone = true;
				break;
			}
			if (i >= 128U && mmio.delayUs) {
				mmio.delayUs(mmio.ctx, (i < 256U) ? 1U : 5U);
			}
		}
		if (!invDone) {
			return NNV_ERR_TIMEOUT;
		}
	}
	return flushFb(mmio);
}

int HalGa10b::configureCbc(
	const NvidiaMmioOps &mmio,
	uint64_t cbcStorePhys64K,
	uint32_t cbcStoreBytes,
	uint32_t maxComptagLines,
	uint32_t *cbcMaxReadbackOut) const {
	if (!mmio.read32 || !mmio.write32 ||
	    cbcStorePhys64K == 0ULL || (cbcStorePhys64K & 0xFFFFULL) != 0ULL ||
	    cbcStoreBytes < 65536U || (cbcStoreBytes & 0xFFFFU) != 0U ||
	    maxComptagLines == 0U || maxComptagLines > 0xFFFFFU) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t ltcCount = (activeLtcs_ != 0U) ? activeLtcs_ : 2U;
	uint64_t divisor = static_cast<uint64_t>(ltcCount) << 11U;
	uint32_t cbcTop = static_cast<uint32_t>((cbcStoreBytes / divisor) & 0x7FFFU);
	uint32_t cbcBase = static_cast<uint32_t>((cbcStorePhys64K / divisor) & 0x03FFFFFFU);

	// Order required by `ga10b_fb_cbc_configure`: CBC_TOP, CBC_MAX, then CBC_BASE.
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_CBC_TOP, cbcTop);
	uint32_t cbcMax = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_CBC_MAX);
	cbcMax = (cbcMax & ~0x00FFFFFFU) | (maxComptagLines & 0x00FFFFFFU);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_CBC_MAX, cbcMax);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_CBC_BASE, cbcBase);

	uint32_t cbcMaxRb = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_CBC_MAX);
	if (cbcMaxReadbackOut) {
		*cbcMaxReadbackOut = cbcMaxRb;
	}

	uint32_t slicesPerLtc = (mmio.read32(mmio.ctx, 0U, GA10B_LTC_CBC_PARAM2) >> 28U) & 0xFU;
	if (slicesPerLtc == 0U || slicesPerLtc > 8U) {
		slicesPerLtc = 4U;
	}

	mmio.write32(mmio.ctx, 0U, GA10B_LTC_CBC_CTRL2, 0U);
	mmio.write32(mmio.ctx, 0U, GA10B_LTC_CBC_CTRL3, maxComptagLines - 1U);
	uint32_t ctrl1 = mmio.read32(mmio.ctx, 0U, GA10B_LTC_CBC_CTRL1);
	mmio.write32(mmio.ctx, 0U, GA10B_LTC_CBC_CTRL1, ctrl1 | 0x4U);

	for (uint32_t ltc = 0U; ltc < ltcCount; ++ltc) {
		for (uint32_t slice = 0U; slice < slicesPerLtc; ++slice) {
			uint32_t reg = GA10B_LTC0_LTS0_CBC_CTRL1 + ltc * GA10B_LTC_STRIDE + slice * GA10B_LTS_STRIDE;
			bool cleared = false;
			for (uint32_t i = 0U; i < 2000U; ++i) {
				if ((mmio.read32(mmio.ctx, 0U, reg) & 0x4U) == 0U) {
					cleared = true;
					break;
				}
				if (mmio.delayUs) mmio.delayUs(mmio.ctx, 5U);
			}
			if (!cleared) {
				return NNV_ERR_TIMEOUT;
			}
		}
	}
	return NNV_OK;
}

int HalGa10b::invalidateMmuTlb(const NvidiaMmioOps &mmio, uint64_t pdbPhys) const {
	if (!mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact `gm20b_fb_tlb_invalidate` (`fb_gm20b_fusa.c:84-120`, `hw_fb_ga10b.h:47-62`):
	// wait for PRI FIFO space before issuing invalidate, then wait for PRI FIFO empty.
	if (mmio.read32) {
		bool haveSpace = false;
		for (uint32_t i = 0U; i < 1000U; ++i) {
			uint32_t ctrl = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL);
			if (((ctrl >> 16U) & 0xFFU) != 0U) {
				haveSpace = true;
				break;
			}
			if (mmio.delayUs) mmio.delayUs(mmio.ctx, 2U);
		}
		if (!haveSpace) {
			return NNV_ERR_TIMEOUT;
		}
	}
	uint32_t pdbVal = 0x2U | // sys_mem aperture = 2
	                  ((static_cast<uint32_t>(pdbPhys >> 12U) & 0x0FFFFFFFU) << 4U);
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_INVALIDATE_PDB, pdbVal);
	// ALL_VA (0x1) | TRIGGER (1<<31) for specific PDB, or ALL_VA | ALL_PDB (0x2) | TRIGGER if pdbPhys == 0.
	uint32_t invVal = (pdbPhys != 0ULL) ? 0x80000001U : 0x80000003U;
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_INVALIDATE, invVal);
	if (mmio.read32) {
		bool empty = false;
		for (uint32_t i = 0U; i < 1000U; ++i) {
			uint32_t ctrl = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL);
			if (((ctrl >> 15U) & 0x1U) != 0U) {
				empty = true;
				break;
			}
			if (mmio.delayUs) mmio.delayUs(mmio.ctx, 2U);
		}
		if (!empty) {
			return NNV_ERR_TIMEOUT;
		}
	}
	return NNV_OK;
}

int HalGa10b::initCeAndRunlistHw(
	const NvidiaMmioOps &mmio,
	const Ga10bTopDevice *devs,
	size_t devCount) const {
	if (!mmio.read32 || !mmio.write32 || !devs) {
		return NNV_ERR_INVALID_ARG;
	}
	for (size_t i = 0U; i < devCount; ++i) {
		const Ga10bTopDevice &d = devs[i];
		if (d.typeEnum == GA10B_DEVTYPE_LCE) {
			// Enable CPU reporting (bit 31), disable GSP reporting (bit 30) (`ce_ga10b_fusa.c:82-125`).
			uint32_t ctrl = mmio.read32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_CTRL(d.instId));
			ctrl = (ctrl & ~(0x3U << 30U)) | (1U << 31U);
			mmio.write32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_CTRL(d.instId), ctrl);

			uint32_t nctrl = mmio.read32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_NOTIFY_CTRL(d.instId));
			nctrl = (nctrl & ~(0x3U << 30U)) | (1U << 31U);
			mmio.write32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_NOTIFY_CTRL(d.instId), nctrl);

			// Enable launcherr (bit 2) and nonblockpipe (bit 1).
			mmio.write32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_EN(d.instId), 0x6U);
		}
		if (d.isEngine && d.rlPriBase != 0U) {
			// `ga10b_usermode_setup_hw`: mask_hw_init (0x7ff) | pending_enable (1<<31).
			uint32_t vcfg = mmio.read32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_VIRTUAL_CHANNEL_CFG(0U));
			vcfg |= 0x800007FFU;
			mmio.write32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_VIRTUAL_CHANNEL_CFG(0U), vcfg);
			// Enable runlist scheduling (`0` = enabled), 100us USERD writeback (`fifo_ga10b_fusa.c:98-102`),
			// and tree 0 error/pbdma interrupts.
			mmio.write32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_USERD_WRITEBACK, 0x00000064U);
			mmio.write32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_SCHED_DISABLE, 0U);
			mmio.write32(mmio.ctx, 0U, d.rlPriBase + GA10B_RUNLIST_INTR_0_EN_SET_TREE(0U), 0x00031007U);
		}
	}
	return NNV_OK;
}

int HalGa10b::enableNonStallInterrupts(
	const NvidiaMmioOps &mmio,
	const Ga10bTopDevice *devs,
	size_t devCount,
	uint64_t *subtreeMaskOut,
	uint32_t *baseVectorOut,
	uint32_t *grVectorOut,
	uint64_t *ceMaskOut) const {
	if (!mmio.read32 || !mmio.write32 || !devs || !subtreeMaskOut) {
		return NNV_ERR_INVALID_ARG;
	}
	// Exact GA10B nonstall routing (`mc_intr_ga10b_fusa.c:364-395`, `gr_intr_ga10b_fusa.c:1431-1454`,
	// `ce_ga10b_fusa.c:130-156`): HOST2SOC_0_SUBTREE (TOP[0] bit 0, LEAF[0..1] = vectors 0..63).
	const uint32_t baseVec =
		mmio.read32(mmio.ctx, 0U, GA10B_CTRL_LEGACY_ENGINE_NONSTALL_INTR_BASE_VECTORID) & 0xFFFU;
	const uint32_t baseLeafShift = ((baseVec / 32U) % 2U) * 32U;
	uint64_t subtreeMask = 0ULL;
	uint64_t ceMask = 0ULL;
	uint32_t grVec = 0xFFFFFFFFU;

	for (size_t i = 0U; i < devCount; ++i) {
		const Ga10bTopDevice &d = devs[i];
		if (d.typeEnum == GA10B_DEVTYPE_GRAPHICS) {
			// Retain POR notify vector in bits [11:0]; enable CPU reporting (bit 31), disable GSP (bit 30).
			uint32_t grNotify = mmio.read32(mmio.ctx, 0U, GA10B_GR_INTR_NOTIFY_CTRL);
			uint32_t porVec = grNotify & 0xFFFU;
			grNotify = (grNotify | (1U << 31U)) & ~(1U << 30U);
			mmio.write32(mmio.ctx, 0U, GA10B_GR_INTR_NOTIFY_CTRL, grNotify);
			if (porVec < 64U) {
				subtreeMask |= (1ULL << porVec);
				grVec = porVec;
			}
			// Also include legacy base + intrId mask (`mc_intr_ga10b_fusa.c:372-380`).
			if (baseVec < 64U && d.intrId < 32U) {
				uint64_t legBit = (1ULL << d.intrId) << baseLeafShift;
				subtreeMask |= legBit;
				if (grVec == 0xFFFFFFFFU) {
					grVec = baseLeafShift + d.intrId;
				}
			}
		} else if (d.typeEnum == GA10B_DEVTYPE_LCE) {
			// `ce_ga10b_fusa.c:137-146`: dev->intrId is broken for GRCE0/1 nonstall; read POR vector
			// directly from CE_LCE_INTR_NOTIFY_CTRL(instId)[11:0].
			uint32_t ceNotify = mmio.read32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_NOTIFY_CTRL(d.instId));
			uint32_t ceVec = ceNotify & 0xFFFU;
			ceNotify = (ceNotify & ~(0x3U << 30U)) | (1U << 31U);
			mmio.write32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_NOTIFY_CTRL(d.instId), ceNotify);
			// Ensure nonblockpipe (bit 1) stays enabled alongside launcherr (bit 2).
			uint32_t ceEn = mmio.read32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_EN(d.instId));
			if ((ceEn & 0x2U) == 0U) {
				mmio.write32(mmio.ctx, 0U, GA10B_CE_LCE_INTR_EN(d.instId), ceEn | 0x2U);
			}
			if (ceVec < 64U) {
				subtreeMask |= (1ULL << ceVec);
				ceMask |= (1ULL << ceVec);
			}
		}
	}

	const uint32_t leaf0 = static_cast<uint32_t>(subtreeMask & 0xFFFFFFFFULL);
	const uint32_t leaf1 = static_cast<uint32_t>(subtreeMask >> 32U);
	// Clear any stale latched pending bits before unmasking HOST2SOC_0.
	if (leaf0 != 0U) {
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF(0U), leaf0);
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF_EN_SET(0U), leaf0);
	}
	if (leaf1 != 0U) {
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF(1U), leaf1);
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF_EN_SET(1U), leaf1);
	}
	if (subtreeMask != 0ULL) {
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_TOP_EN_SET(0U), 1U);
	}

	*subtreeMaskOut = subtreeMask;
	if (baseVectorOut) *baseVectorOut = baseVec;
	if (grVectorOut) *grVectorOut = grVec;
	if (ceMaskOut) *ceMaskOut = ceMask;
	return (subtreeMask != 0ULL) ? NNV_OK : NNV_ERR_NOT_FOUND;
}

void HalGa10b::disableNonStallInterrupts(
	const NvidiaMmioOps &mmio,
	uint64_t subtreeMask) const {
	if (!mmio.write32) {
		return;
	}
	mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_TOP_EN_CLEAR(0U), 1U);
	const uint32_t leaf0 = (subtreeMask != 0ULL) ? static_cast<uint32_t>(subtreeMask & 0xFFFFFFFFULL) : 0xFFFFFFFFU;
	const uint32_t leaf1 = (subtreeMask != 0ULL) ? static_cast<uint32_t>(subtreeMask >> 32U) : 0xFFFFFFFFU;
	if (leaf0 != 0U) {
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF_EN_CLEAR(0U), leaf0);
	}
	if (leaf1 != 0U) {
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF_EN_CLEAR(1U), leaf1);
	}
}

bool HalGa10b::ackNonStallInterrupts(
	const NvidiaMmioOps &mmio,
	bool rearmTop,
	uint64_t *ackedLeafMaskOut) {
	if (ackedLeafMaskOut) {
		*ackedLeafMaskOut = 0ULL;
	}
	if (!mmio.read32 || !mmio.write32) {
		return false;
	}
	const uint32_t top = mmio.read32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_TOP(0U));
	if ((top & 1U) == 0U) {
		return false;
	}
	// Pause HOST2SOC_0 at top, W1C clear all pending leaf0/leaf1 bits (including any
	// unhandled bits so level-triggered SPI 67 / INTID 99 cannot wedge), then re-arm.
	mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_TOP_EN_CLEAR(0U), 1U);
	const uint32_t leaf0 = mmio.read32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF(0U));
	const uint32_t leaf1 = mmio.read32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF(1U));
	if (leaf0 != 0U) {
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF(0U), leaf0);
	}
	if (leaf1 != 0U) {
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_LEAF(1U), leaf1);
	}
	if (rearmTop) {
		mmio.write32(mmio.ctx, 0U, GA10B_FUNC_PRIV_INTR_TOP_EN_SET(0U), 1U);
	}
	if (ackedLeafMaskOut) {
		*ackedLeafMaskOut = static_cast<uint64_t>(leaf0) | (static_cast<uint64_t>(leaf1) << 32U);
	}
	return true;
}

int HalGa10b::enableChannel(
	const NvidiaMmioOps &mmio,
	uint32_t chramBar0Offset,
	uint32_t chid,
	bool enable) const {
	if (!mmio.write32 || chramBar0Offset == 0U || chid >= 2048U) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t cmd = enable ? GA10B_CHRAM_UPDATE_ENABLE : GA10B_CHRAM_UPDATE_DISABLE;
	mmio.write32(mmio.ctx, 0U, chramBar0Offset + GA10B_CHRAM_CHANNEL(chid), cmd);
	return NNV_OK;
}

int HalGa10b::teardownChannelHw(
	const NvidiaMmioOps &mmio,
	uint32_t rlPriBase,
	uint32_t chramBar0Offset,
	uint32_t chid,
	bool *hadCtxReloadOut) const {
	if (hadCtxReloadOut) {
		*hadCtxReloadOut = false;
	}
	if (!mmio.write32 || rlPriBase == 0U || chramBar0Offset == 0U || chid >= 2048U) {
		return NNV_ERR_INVALID_ARG;
	}
	(void)enableChannel(mmio, chramBar0Offset, chid, false);
	mmio.write32(mmio.ctx, 0U, rlPriBase + GA10B_RUNLIST_PREEMPT,
	             GA10B_RUNLIST_PREEMPT_TYPE_TSG | (chid & 0xFFFU));
	if (mmio.read32) {
		uint32_t pbdmaCfg = mmio.read32(mmio.ctx, 0U, rlPriBase + GA10B_RUNLIST_PBDMA_CONFIG(0U));
		uint32_t pbBase = ((pbdmaCfg >> 31U) != 0U) ? (((pbdmaCfg >> 10U) & 0xFFFFU) << 10U) : 0U;
		auto clearStalledPbdma = [&]() {
			if (pbBase != 0U && pbBase + GA10B_PBDMA_INTR_1 <= GA10B_BAR0_SIZE - 4U) {
				uint32_t i0 = mmio.read32(mmio.ctx, 0U, pbBase + GA10B_PBDMA_INTR_0);
				if (i0 != 0U) {
					mmio.write32(mmio.ctx, 0U, pbBase + GA10B_PBDMA_INTR_0, i0);
				}
				uint32_t i1 = mmio.read32(mmio.ctx, 0U, pbBase + GA10B_PBDMA_INTR_1);
				if (i1 != 0U) {
					mmio.write32(mmio.ctx, 0U, pbBase + GA10B_PBDMA_INTR_1, i1);
				}
			}
		};
		uint32_t chramVal = 0U;
		for (uint32_t i = 0U; i < 4000U; ++i) {
			clearStalledPbdma();
			uint32_t preemptVal = mmio.read32(mmio.ctx, 0U, rlPriBase + GA10B_RUNLIST_PREEMPT);
			chramVal = mmio.read32(mmio.ctx, 0U, chramBar0Offset + GA10B_CHRAM_CHANNEL(chid));
			if ((preemptVal & GA10B_RUNLIST_PREEMPT_PENDING_MASK) == 0U &&
			    (chramVal & GA10B_CHRAM_ACTIVE_MASK) == 0U) {
				break;
			}
			if (mmio.delayUs) {
				mmio.delayUs(mmio.ctx, 10U);
			}
		}
		if ((chramVal & GA10B_CHRAM_ACTIVE_MASK) != 0U) {
			mmio.write32(mmio.ctx, 0U, rlPriBase + GA10B_RUNLIST_PREEMPT,
			             GA10B_RUNLIST_PREEMPT_TYPE_RUNLIST);
			for (uint32_t i = 0U; i < 2000U; ++i) {
				clearStalledPbdma();
				uint32_t preemptVal = mmio.read32(mmio.ctx, 0U, rlPriBase + GA10B_RUNLIST_PREEMPT);
				chramVal = mmio.read32(mmio.ctx, 0U, chramBar0Offset + GA10B_CHRAM_CHANNEL(chid));
				if ((preemptVal & GA10B_RUNLIST_PREEMPT_PENDING_MASK) == 0U &&
				    (chramVal & GA10B_CHRAM_ACTIVE_MASK) == 0U) {
					break;
				}
				if (mmio.delayUs) {
					mmio.delayUs(mmio.ctx, 10U);
				}
			}
		}
		if (hadCtxReloadOut) {
			*hadCtxReloadOut = ((chramVal & GA10B_CHRAM_CTX_RELOAD) != 0U);
		}
	}
	mmio.write32(mmio.ctx, 0U, chramBar0Offset + GA10B_CHRAM_CHANNEL(chid), GA10B_CHRAM_UPDATE_CLEAR);
	if (mmio.read32) {
		(void)mmio.read32(mmio.ctx, 0U, chramBar0Offset + GA10B_CHRAM_CHANNEL(chid));
	}
	return NNV_OK;
}

int HalGa10b::buildLsfWprBlob(
	const Ga10bLsfBlobItem *items,
	size_t itemCount,
	uint8_t *outBuf,
	size_t outCapacity,
	uint32_t *outSize) {
	if (!items || itemCount == 0U || itemCount > 16U || !outBuf || !outSize) {
		return NNV_ERR_INVALID_ARG;
	}
	// Reserve 256B-aligned WPR header table (one terminator slot with falconId=0xffffffff).
	uint32_t hdrTableBytes = alignUpU32(
		static_cast<uint32_t>((itemCount + 1U) * sizeof(Ga10bLsfWprHeaderWrapper)), 256U);
	if (hdrTableBytes > outCapacity) {
		return NNV_ERR_NO_MEMORY;
	}
	memset(outBuf, 0, hdrTableBytes);

	uint32_t cursor = hdrTableBytes;
	for (size_t i = 0U; i < itemCount; ++i) {
		const Ga10bLsfBlobItem &it = items[i];
		if (!it.image || it.imageSize == 0U) {
			return NNV_ERR_INVALID_ARG;
		}
		cursor = alignUpU32(cursor, 256U);
		uint32_t lsbOff = cursor;
		// Reserve a 256B-aligned metadata block followed by 4 KiB-aligned image + optional PKC sig.
		uint32_t imgOff = alignUpU32(lsbOff + 256U, 4096U);
		uint32_t sigOff = alignUpU32(imgOff + it.imageSize, 256U);
		uint32_t nextCursor = alignUpU32(sigOff + it.sigSize, 256U);
		if (nextCursor < cursor || nextCursor > outCapacity) {
			return NNV_ERR_NO_MEMORY;
		}
		memset(outBuf + lsbOff, 0, nextCursor - lsbOff);

		Ga10bLsfWprHeaderWrapper w{};
		w.identifier         = GA10B_WPR_HDR_ID_LSF_WPR_HDR;
		w.version            = GA10B_LSF_WPR_HDR_VER_2;
		w.size               = static_cast<uint32_t>(sizeof(Ga10bLsfWprHeaderWrapper));
		w.hdr.falconId       = it.falconId;
		w.hdr.lsbOffset      = lsbOff;
		w.hdr.bootstrapOwner = GA10B_FALCON_ID_GSPLITE;
		w.hdr.lazyBootstrap  = it.lazyBootstrap;
		w.hdr.binVersion     = it.binVersion;
		w.hdr.status         = GA10B_LSF_IMAGE_STATUS_COPY;
		memcpy(outBuf + i * sizeof(Ga10bLsfWprHeaderWrapper), &w, sizeof(w));

		// Record minimal LSB V2 image/sig layout offsets at block start.
		uint32_t meta[4] = {imgOff, it.imageSize, sigOff, it.sigSize};
		memcpy(outBuf + lsbOff, meta, sizeof(meta));
		memcpy(outBuf + imgOff, it.image, it.imageSize);
		if (it.sig && it.sigSize > 0U) {
			memcpy(outBuf + sigOff, it.sig, it.sigSize);
		}
		cursor = nextCursor;
	}

	// Sentinel entry terminates the WPR header array.
	Ga10bLsfWprHeaderWrapper end{};
	end.identifier   = GA10B_WPR_HDR_ID_LSF_WPR_HDR;
	end.version      = GA10B_LSF_WPR_HDR_VER_2;
	end.size         = static_cast<uint32_t>(sizeof(Ga10bLsfWprHeaderWrapper));
	end.hdr.falconId = 0xFFFFFFFFU;
	memcpy(outBuf + itemCount * sizeof(Ga10bLsfWprHeaderWrapper), &end, sizeof(end));

	*outSize = cursor;
	return NNV_OK;
}

void HalGa10b::buildFlcn2AcrDesc(
	Ga10bFlcn2AcrDesc *out,
	uint64_t nonWprBlobPhys,
	uint32_t nonWprBlobSize,
	uint64_t lsPmuDescPhys) {
	memset(out, 0, sizeof(*out));
	// Exact `ga10b_acr_patch_wpr_info_to_ucode` (`acr_sw_ga10b.c:307-322`):
	// wpr_region_id=0 and zeroed region_props tell ACR HS to read WPR1 bounds from HW.
	out->wprRegionId          = 0U;
	out->wprOffset            = 0U;
	out->regions.noRegions    = 1U;
	out->nonWprUcodeBlobSize  = nonWprBlobSize;
	out->nonWprUcodeBlobStart = nonWprBlobPhys;
	out->lsPmuDesc            = lsPmuDescPhys;
	out->gpuMode              = 0U;
}

static uint32_t readU32Le(const uint8_t *p) {
	uint32_t v = 0U;
	memcpy(&v, p, sizeof(v));
	return v;
}

int HalGa10b::parseNetlistRegions(
	const uint8_t *netData,
	size_t netSize,
	Ga10bNetlistRegions *out) {
	if (!netData || !out || netSize < 8U) {
		return NNV_ERR_INVALID_ARG;
	}
	memset(out, 0, sizeof(*out));
	uint32_t numRegions = readU32Le(netData + 4U);
	if (numRegions == 0U || numRegions > 256U || 8U + static_cast<size_t>(numRegions) * 12U > netSize) {
		return NNV_ERR_INVALID_ARG;
	}
	for (uint32_t i = 0U; i < numRegions; ++i) {
		uint32_t rec[3] = {0U, 0U, 0U}; // region_id, data_size, data_offset
		memcpy(rec, netData + 8U + static_cast<size_t>(i) * 12U, sizeof(rec));
		uint64_t end = static_cast<uint64_t>(rec[2]) + static_cast<uint64_t>(rec[1]);
		if (end > netSize) {
			return NNV_ERR_INVALID_ARG;
		}
		const uint8_t *ptr = netData + rec[2];
		uint32_t sz = rec[1];
		switch (rec[0]) {
		case 0U:  out->ucode.fecsData  = ptr; out->ucode.fecsDataSize  = sz; break;
		case 1U:  out->ucode.fecsCode  = ptr; out->ucode.fecsCodeSize  = sz; break;
		case 2U:  out->ucode.gpccsData = ptr; out->ucode.gpccsDataSize = sz; break;
		case 3U:  out->ucode.gpccsCode = ptr; out->ucode.gpccsCodeSize = sz; break;
		case 4U:  if (sz % 8U)  return NNV_ERR_INVALID_ARG; out->swBundleInit = ptr; out->swBundleInitCount = sz / 8U; break;
		case 5U:  if (sz % 12U) return NNV_ERR_INVALID_ARG; out->swCtxLoad = ptr; out->swCtxLoadCount = sz / 12U; break;
		case 7U:  if (sz % 8U)  return NNV_ERR_INVALID_ARG; out->swMethodInit = ptr; out->swMethodInitCount = sz / 8U; break;
		case 28U: if (sz % 8U)  return NNV_ERR_INVALID_ARG; out->swVeidBundleInit = ptr; out->swVeidBundleInitCount = sz / 8U; break;
		case 34U: if (sz % 12U) return NNV_ERR_INVALID_ARG; out->swBundle64Init = ptr; out->swBundle64InitCount = sz / 12U; break;
		case 48U: if (sz % 8U)  return NNV_ERR_INVALID_ARG; out->swNonCtxLocalCompute = ptr; out->swNonCtxLocalComputeCount = sz / 8U; break;
		case 49U: if (sz % 8U)  return NNV_ERR_INVALID_ARG; out->swNonCtxLocalGfx = ptr; out->swNonCtxLocalGfxCount = sz / 8U; break;
		case 50U: if (sz % 8U)  return NNV_ERR_INVALID_ARG; out->swNonCtxGlobalCompute = ptr; out->swNonCtxGlobalComputeCount = sz / 8U; break;
		case 51U: if (sz % 8U)  return NNV_ERR_INVALID_ARG; out->swNonCtxGlobalGfx = ptr; out->swNonCtxGlobalGfxCount = sz / 8U; break;
		default: break;
		}
	}
	if (!out->ucode.fecsCode || !out->ucode.fecsData || !out->ucode.gpccsCode || !out->ucode.gpccsData ||
	    out->ucode.fecsCodeSize == 0U || out->ucode.fecsDataSize == 0U ||
	    out->ucode.gpccsCodeSize == 0U || out->ucode.gpccsDataSize == 0U) {
		return NNV_ERR_NOT_FOUND;
	}
	return NNV_OK;
}

int HalGa10b::parseNetlistCtxswSegments(
	const uint8_t *netData,
	size_t netSize,
	Ga10bNetlistCtxswSegments *out) {
	if (!out) {
		return NNV_ERR_INVALID_ARG;
	}
	Ga10bNetlistRegions full{};
	int rc = parseNetlistRegions(netData, netSize, &full);
	if (rc != NNV_OK) {
		return rc;
	}
	*out = full.ucode;
	return NNV_OK;
}

int HalGa10b::buildNonSafetyLsfWprBlob(
	uint64_t wprBase,
	const Ga10bNonSafetyLsfItem *items,
	size_t itemCount,
	uint8_t *outBuf,
	size_t outCapacity,
	uint32_t *outSize) {
	if (!items || itemCount == 0U || itemCount > 16U || !outBuf || !outSize) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t cursor = static_cast<uint32_t>((itemCount + 1U) * sizeof(Ga10bLsfWprHeader));
	if (cursor > outCapacity) {
		return NNV_ERR_NO_MEMORY;
	}
	memset(outBuf, 0, cursor);

	for (size_t i = 0U; i < itemCount; ++i) {
		const Ga10bNonSafetyLsfItem &it = items[i];
		if (!it.sigFw || it.sigFwSize < GA10B_LSF_UCODE_DESC_WRAPPER_B) {
			return NNV_ERR_INVALID_ARG;
		}
		if (it.isNextCore) {
			if (!it.nextCoreDesc || it.nextCoreDescSize < sizeof(Ga10bFalconNextCoreUcodeDesc) ||
			    !it.nextCoreImage || it.nextCoreImageSize == 0U) {
				return NNV_ERR_INVALID_ARG;
			}
			Ga10bFalconNextCoreUcodeDesc ndesc{};
			memcpy(&ndesc, it.nextCoreDesc, sizeof(ndesc));
			uint64_t ucodeSize64 = static_cast<uint64_t>(ndesc.bootloaderOffset) +
			                       static_cast<uint64_t>(ndesc.bootloaderSize) +
			                       static_cast<uint64_t>(ndesc.bootloaderParamSize);
			uint64_t baseSize64 = ucodeSize64 + static_cast<uint64_t>(ndesc.nextCoreElfSize);
			if (ucodeSize64 == 0ULL || baseSize64 > 0x0FFFFFFFULL ||
			    baseSize64 > static_cast<uint64_t>(it.nextCoreImageSize)) {
				return NNV_ERR_INVALID_ARG;
			}
			uint32_t ucodeSize = static_cast<uint32_t>(ucodeSize64);
			uint32_t baseSize = static_cast<uint32_t>(baseSize64);
			uint32_t padSize = alignUpU32(baseSize, 4096U) - baseSize;
			uint32_t dataSize = ndesc.nextCoreElfSize + padSize;
			uint32_t blDataSize = 256U;

			cursor = alignUpU32(cursor, 256U);
			uint32_t lsbOff = cursor;
			cursor += static_cast<uint32_t>(sizeof(Ga10bLsfLsbHeaderV1));
			cursor = alignUpU32(cursor, 4096U);
			uint32_t ucodeOff = cursor;
			uint32_t blDataOff = alignUpU32(ucodeOff + it.nextCoreImageSize, 256U);
			uint32_t rsvd = (it.falconId == GA10B_FALCON_ID_PMU_NEXT_CORE) ? GA10B_PMU_NVRISCV_WPR_RSVD_BYTES : 0U;
			uint32_t nextCursor = blDataOff + blDataSize + rsvd;
			if (blDataOff < ucodeOff || nextCursor < blDataOff || nextCursor > outCapacity) {
				return NNV_ERR_NO_MEMORY;
			}
			memset(outBuf + lsbOff, 0, nextCursor - lsbOff);

			Ga10bLsfLsbHeaderV1 lsb{};
			memcpy(lsb.signature, it.sigFw, GA10B_LSF_UCODE_DESC_WRAPPER_B);
			memcpy(lsb.signature + 8U, &it.falconId, sizeof(it.falconId));
			uint32_t binVersion = 0U;
			memcpy(&binVersion, lsb.signature + 8U + 2168U, sizeof(binVersion));
			lsb.ucodeOff   = ucodeOff;
			lsb.ucodeSize  = ucodeSize;
			lsb.dataSize   = dataSize;
			lsb.blDataOff  = blDataOff;
			lsb.blDataSize = blDataSize;
			memcpy(outBuf + lsbOff, &lsb, sizeof(lsb));
			memcpy(outBuf + ucodeOff, it.nextCoreImage, it.nextCoreImageSize);

			Ga10bLsfWprHeader wh{};
			wh.falconId       = it.falconId;
			wh.lsbOffset      = lsbOff;
			wh.bootstrapOwner = GA10B_FALCON_ID_GSPLITE;
			wh.lazyBootstrap  = it.lazyBootstrap ? 1U : 0U;
			wh.binVersion     = binVersion;
			wh.status         = GA10B_LSF_IMAGE_STATUS_COPY;
			memcpy(outBuf + i * sizeof(Ga10bLsfWprHeader), &wh, sizeof(wh));

			cursor = nextCursor;
			continue;
		}
		if (!it.blFw || it.blFwSize < sizeof(Ga10bCtxswBlDesc) ||
		    !it.code || it.codeSize == 0U || !it.data || it.dataSize == 0U) {
			return NNV_ERR_INVALID_ARG;
		}
		Ga10bCtxswBlDesc blDesc{};
		memcpy(&blDesc, it.blFw, sizeof(blDesc));
		uint32_t blRawBytes = it.blFwSize - static_cast<uint32_t>(sizeof(Ga10bCtxswBlDesc));
		if (blDesc.size == 0U || blDesc.size > blRawBytes) {
			return NNV_ERR_INVALID_ARG;
		}

		// Segment layout matches `nvgpu_gr_falcon_init_ctxsw_ucode_segments` + `acr_blob_construct.c`.
		uint32_t blCodeSize = alignUpU32(blDesc.size, 256U);
		uint32_t appCodeOff = blCodeSize;
		uint32_t appCodeSize = alignUpU32(it.codeSize, 256U);
		uint32_t appDataOff = appCodeOff + appCodeSize;
		uint32_t appDataSize = alignUpU32(it.dataSize, 256U);
		uint32_t ucodeImageSize = appDataOff + appDataSize;
		uint32_t blDataSize = alignUpU32(static_cast<uint32_t>(sizeof(Ga10bFlcnBlDmemDesc)), 256U);

		cursor = alignUpU32(cursor, 256U);
		uint32_t lsbOff = cursor;
		cursor += static_cast<uint32_t>(sizeof(Ga10bLsfLsbHeaderV1));
		cursor = alignUpU32(cursor, 4096U);
		uint32_t ucodeOff = cursor;
		cursor += ucodeImageSize;
		cursor = alignUpU32(cursor, 256U);
		uint32_t blDataOff = cursor;
		uint32_t nextCursor = cursor + blDataSize;
		if (nextCursor < lsbOff || nextCursor > outCapacity) {
			return NNV_ERR_NO_MEMORY;
		}
		memset(outBuf + lsbOff, 0, nextCursor - lsbOff);

		Ga10bLsfLsbHeaderV1 lsb{};
		memcpy(lsb.signature, it.sigFw, GA10B_LSF_UCODE_DESC_WRAPPER_B);
		// Override `lsf_ucode_desc_v2.falcon_id` (wrapper offset 8) per `acr_blob_construct.c:231,379`.
		memcpy(lsb.signature + 8U, &it.falconId, sizeof(it.falconId));
		uint32_t binVersion = 0U;
		memcpy(&binVersion, lsb.signature + 8U + 2168U, sizeof(binVersion)); // ls_ucode_version

		lsb.ucodeOff    = ucodeOff;
		lsb.ucodeSize   = blCodeSize + appCodeSize;
		lsb.dataSize    = appDataSize;
		lsb.blCodeSize  = blCodeSize;
		lsb.blImemOff   = blDesc.imemOffset;
		lsb.blDataOff   = blDataOff;
		lsb.blDataSize  = blDataSize;
		lsb.appCodeOff  = blCodeSize;
		lsb.appCodeSize = appCodeSize;
		lsb.appDataOff  = blCodeSize + appCodeSize;
		lsb.appDataSize = appDataSize;
		lsb.flags       = it.isPrivLoad ? GA10B_LSF_FLAG_FORCE_PRIV_LOAD : 0U;
		memcpy(outBuf + lsbOff, &lsb, sizeof(lsb));

		// Copy [boot, code, data] into WPR ucode region.
		memcpy(outBuf + ucodeOff, it.blFw + sizeof(Ga10bCtxswBlDesc), blDesc.size);
		memcpy(outBuf + ucodeOff + appCodeOff, it.code, it.codeSize);
		memcpy(outBuf + ucodeOff + appDataOff, it.data, it.dataSize);

		// Populate `flcn_bl_dmem_desc` (`acr_blob_construct_v2.c:330-344`).
		uint64_t addrBase = wprBase + static_cast<uint64_t>(ucodeOff);
		uint64_t addrCode = addrBase + static_cast<uint64_t>(appCodeOff);
		uint64_t addrData = addrBase + static_cast<uint64_t>(appDataOff);
		Ga10bFlcnBlDmemDesc bl{};
		bl.ctxDma         = 0U; // GK20A_PMU_DMAIDX_UCODE
		bl.codeDmaBaseLo  = static_cast<uint32_t>(addrCode);
		bl.codeDmaBaseHi  = static_cast<uint32_t>(addrCode >> 32U);
		bl.nonSecCodeOff  = 0U;
		bl.nonSecCodeSize = (it.falconId == GA10B_FALCON_ID_GPCCS) ? appCodeSize : it.codeSize;
		bl.codeEntryPoint = 0U;
		bl.dataDmaBaseLo  = static_cast<uint32_t>(addrData);
		bl.dataDmaBaseHi  = static_cast<uint32_t>(addrData >> 32U);
		bl.dataSize       = (it.falconId == GA10B_FALCON_ID_GPCCS) ? appDataSize : it.dataSize;
		bl.argc           = 1U;
		memcpy(outBuf + blDataOff, &bl, sizeof(bl));

		Ga10bLsfWprHeader wh{};
		wh.falconId       = it.falconId;
		wh.lsbOffset      = lsbOff;
		wh.bootstrapOwner = GA10B_FALCON_ID_GSPLITE;
		wh.lazyBootstrap  = it.lazyBootstrap ? 1U : 0U;
		wh.binVersion     = binVersion;
		wh.status         = GA10B_LSF_IMAGE_STATUS_COPY;
		memcpy(outBuf + i * sizeof(Ga10bLsfWprHeader), &wh, sizeof(wh));

		cursor = nextCursor;
	}

	Ga10bLsfWprHeader term{};
	term.falconId = 0xFFFFFFFFU;
	memcpy(outBuf + itemCount * sizeof(Ga10bLsfWprHeader), &term, sizeof(term));
	*outSize = cursor;
	return NNV_OK;
}

static void falconWriteImem(
	const NvidiaMmioOps &mmio,
	uint32_t base,
	const uint8_t *src,
	uint32_t size,
	bool secure) {
	uint32_t ctrl = (1U << 24U) | (secure ? (1U << 28U) : 0U); // aincw | secure
	mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_IMEMC(0U), ctrl);
	uint32_t words = (size + 3U) / 4U;
	for (uint32_t i = 0U; i < words; ++i) {
		if ((i & 63U) == 0U) {
			mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_IMEMT(0U), i / 64U);
		}
		uint32_t w = 0U;
		size_t off = static_cast<size_t>(i) * 4U;
		size_t rem = (off < size) ? (size - off) : 0U;
		if (rem > 4U) rem = 4U;
		if (rem > 0U) memcpy(&w, src + off, rem);
		mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_IMEMD(0U), w);
	}
}

static void falconWriteDmem(
	const NvidiaMmioOps &mmio,
	uint32_t base,
	uint32_t dstOff,
	const uint8_t *src,
	uint32_t size) {
	uint32_t ctrl = (dstOff & 0xFFFFFCU) | (1U << 24U); // offs/blk + aincw
	mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_DMEMC(0U), ctrl);
	uint32_t words = (size + 3U) / 4U;
	for (uint32_t i = 0U; i < words; ++i) {
		uint32_t w = 0U;
		size_t off = static_cast<size_t>(i) * 4U;
		size_t rem = (off < size) ? (size - off) : 0U;
		if (rem > 4U) rem = 4U;
		if (rem > 0U) memcpy(&w, src + off, rem);
		mmio.write32(mmio.ctx, 0U, base + GA10B_FALCON_DMEMD(0U), w);
	}
}

int HalGa10b::bootstrapGspRiscvAcr(
	const NvidiaMmioOps &mmio,
	const void *manifest,
	uint32_t manifestSize,
	const void *code,
	uint32_t codeSize,
	const void *data,
	uint32_t dataSize,
	uint64_t acrDescPhys,
	uint32_t timeoutMs,
	uint32_t *bromRetcodeOut,
	uint32_t *mailbox0Out,
	uint32_t *mailbox1Out) const {
	if (!mmio.read32 || !mmio.write32 || !manifest || !code || !data ||
	    manifestSize == 0U || codeSize == 0U || dataSize == 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	// 1. Reset GSP engine (`gsp_ga10b.c:33-42`).
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON_ENGINE, 1U);
	if (mmio.delayUs) mmio.delayUs(mmio.ctx, 10U);
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON_ENGINE, 0U);

	// 2. Wait for IMEM/DMEM scrubbing done (`hw_falcon_ga10b.h:103-104`).
	uint32_t scrubTries = 2000U;
	while (scrubTries-- > 0U) {
		uint32_t hwcfg2 = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_HWCFG2);
		if (((hwcfg2 >> 12U) & 0x1U) == 0U) break;
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 10U);
	}
	if (scrubTries == 0U) {
		return NNV_ERR_TIMEOUT;
	}

	uint32_t hwcfg = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_HWCFG);
	uint32_t dmemSize = ((hwcfg >> 9U) & 0x1FFU) << 8U;
	if (dmemSize < dataSize || dmemSize < manifestSize || dataSize > dmemSize - manifestSize) {
		return NNV_ERR_INVALID_ARG;
	}

	// 3. Write ACR sysmem descriptor physical address into MAILBOX_0/1 (`riscv.c:66-85`).
	// Note: do NOT write `PGSP_FBIF_TRANSCFG(0)` (`0x110600`); RISC-V BROM/ACR locks it down (`0xbadf5620`).
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX0,
	             static_cast<uint32_t>(acrDescPhys & 0xFFFFFFFFULL));
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX1,
	             static_cast<uint32_t>(acrDescPhys >> 32U));
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_BCR_CTRL, 0x11U);

	// 5. Load code -> IMEM@0 (secure), data -> DMEM@0, manifest -> DMEM@(dmemSize - manifestSize).
	falconWriteImem(mmio, GA10B_PGSP_FALCON_BASE, static_cast<const uint8_t *>(code), codeSize, true);
	falconWriteDmem(mmio, GA10B_PGSP_FALCON_BASE, 0U, static_cast<const uint8_t *>(data), dataSize);
	falconWriteDmem(mmio, GA10B_PGSP_FALCON_BASE, dmemSize - manifestSize,
	                static_cast<const uint8_t *>(manifest), manifestSize);

	// 6. Start RISC-V CPU (`falcon_ga10b_fusa.c:52-53`).
	mmio.write32(mmio.ctx, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_CPUCTL, 1U);

	// 7. Poll BROM return code (3=PASS, 2=FAIL) (`falcon_ga10b_fusa.c:103-113`).
	uint32_t maxPolls = (timeoutMs == 0U ? 1000U : timeoutMs) * 10U;
	uint32_t br = 0U;
	bool bromDone = false;
	for (uint32_t i = 0U; i < maxPolls; ++i) {
		br = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_BR_RETCODE);
		uint32_t res = br & 0x3U;
		if (res == 3U) {
			bromDone = true;
			break;
		}
		if (res == 2U) {
			if (bromRetcodeOut) *bromRetcodeOut = br;
			return NNV_ERR_HW_FAULT;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	if (bromRetcodeOut) *bromRetcodeOut = br;
	if (!bromDone) {
		return NNV_ERR_TIMEOUT;
	}

	// 8. Wait for RISC-V CPU halted (bit 4) and check MAILBOX_0 == 0 (`acr_bootstrap.c:209`).
	bool halted = false;
	for (uint32_t i = 0U; i < maxPolls; ++i) {
		uint32_t ctl = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_CPUCTL);
		if (((ctl >> 4U) & 0x1U) != 0U) {
			halted = true;
			break;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	if (!halted) {
		return NNV_ERR_TIMEOUT;
	}
	uint32_t mb0 = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX0);
	uint32_t mb1 = mmio.read32(mmio.ctx, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_MAILBOX1);
	if (mailbox0Out) *mailbox0Out = mb0;
	if (mailbox1Out) *mailbox1Out = mb1;
	return (mb0 == 0U) ? NNV_OK : NNV_ERR_HW_FAULT;
}

void HalGa10b::setupGa10bRamfc(
	uint32_t *raminW,
	uint64_t gpfifoVa,
	uint32_t gpfifoEntries,
	uint32_t chid,
	uint32_t subctxId,
	uint32_t rlengId,
	uint32_t engIntrVector,
	bool privileged) {
	if (!raminW || gpfifoEntries < 4U) {
		return;
	}
	// Preserve RAMIN PDB words [128..129]; clear RAMFC [0..127] (512B).
	memset(raminW, 0, 512U);
	uint32_t limit2 = log2Pow2U32(gpfifoEntries) & 0x1FU;

	raminW[4U]   = 0x0000C76FU; // GPU_LIT_GPFIFO_CLASS (`pbdma_gp10b_fusa.c:30-34`, `hal_ga10b_litter.c:149`)
	raminW[12U]  = 0x00000102U; // retry_man_2 | retry_exp_2
	raminW[18U]  = static_cast<uint32_t>(gpfifoVa & 0xFFFFFFF8ULL); // ram_fc_gp_base_w
	raminW[19U]  = (static_cast<uint32_t>(gpfifoVa >> 32U) & 0xFFU) | (limit2 << 16U); // ram_fc_gp_base_hi_w
	raminW[33U]  = 0x20400000U; // first_true | type_inc (`pbdma_gv11b_fusa.c:265-272`)
	raminW[37U]  = 0x30000001U; // subdevice_id=1 | status_active | channel_dma_enable
	raminW[43U]  = (rlengId & 0x3U) | (1U << 16U) | (1U << 17U); // eng_ctx_valid | ce_ctx_valid
	raminW[62U]  = (engIntrVector & 0xFFFU) | (1U << 31U); // CPU enable, GSP disable
	raminW[63U]  = ((subctxId & 0x3FU) << 8U) | ((chid & 0xFFFU) << 16U); // set_channel_info
	raminW[131U] = 0xCAFECA11U; // ram_in_engine_fw_magic_value (`ramin_ga10b_fusa.c:54-58`)
	raminW[134U] = subctxId & 0x3FU; // ram_in_engine_wfi_veid_w

	uint32_t cfg = (1U << 12U); // userd_writeback_enable
	if (privileged) {
		cfg |= (1U << 8U); // auth_level_privileged
		raminW[57U] = (1U << 5U); // hce_priv_mode_yes
	}
	raminW[61U] = cfg;
}

int HalGa10b::buildCeCopyAndSem64Pushbuf(
	uint32_t *outWords,
	size_t maxWords,
	uint64_t srcVa,
	uint64_t dstVa,
	uint32_t lenBytes,
	uint64_t semVa,
	uint64_t semValue,
	uint32_t *wordsOut) {
	if (!outWords || !wordsOut || lenBytes == 0U || (semVa & 7ULL) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	// SET_OBJECT(2) + OFFSET_IN..LINE_COUNT(9) + LAUNCH_DMA(2) + 2x (SET_SEM_A(4) + LAUNCH_DMA(2)) = 25 dwords.
	constexpr size_t kNeeded = 25U;
	if (maxWords < kNeeded) {
		return NNV_ERR_NO_MEMORY;
	}
	size_t n = 0U;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_SET_OBJECT, 1U);
	outWords[n++] = 0xC7B5U;

	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_OFFSET_IN_UPPER, 8U);
	outWords[n++] = static_cast<uint32_t>(srcVa >> 32U);
	outWords[n++] = static_cast<uint32_t>(srcVa);
	outWords[n++] = static_cast<uint32_t>(dstVa >> 32U);
	outWords[n++] = static_cast<uint32_t>(dstVa);
	outWords[n++] = lenBytes;
	outWords[n++] = lenBytes;
	outWords[n++] = lenBytes;
	outWords[n++] = 1U;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_LAUNCH_DMA, 1U);
	outWords[n++] = GA10B_CE_XFER_NON_PIPELINED | GA10B_CE_SRC_PITCH | GA10B_CE_DST_PITCH | GA10B_CE_FLUSH_ENABLE;

	// High 32 bits then low 32 bits (matching `pushbuf-nvidia::ce::semaphore_release_64`).
	uint64_t hiAddr = semVa + 4ULL;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_SET_SEMAPHORE_A, 3U);
	outWords[n++] = static_cast<uint32_t>(hiAddr >> 32U);
	outWords[n++] = static_cast<uint32_t>(hiAddr);
	outWords[n++] = static_cast<uint32_t>(semValue >> 32U);
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_LAUNCH_DMA, 1U);
	outWords[n++] = GA10B_CE_XFER_NONE | GA10B_CE_FLUSH_ENABLE | GA10B_CE_SEM_RELEASE_ONE_WORD;

	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_SET_SEMAPHORE_A, 3U);
	outWords[n++] = static_cast<uint32_t>(semVa >> 32U);
	outWords[n++] = static_cast<uint32_t>(semVa);
	outWords[n++] = static_cast<uint32_t>(semValue);
	outWords[n++] = pbHdrInc(GA10B_SUBCH_COPY, GA10B_CE_LAUNCH_DMA, 1U);
	outWords[n++] = GA10B_CE_XFER_NONE | GA10B_CE_FLUSH_ENABLE | GA10B_CE_SEM_RELEASE_ONE_WORD;

	*wordsOut = static_cast<uint32_t>(n);
	return NNV_OK;
}

// Sorted 35-register GR privilege access whitelist (`gr_init_ga10b.c:111-148`).
static const uint32_t kGa10bGrAccessMap[] = {
	0x418380U, 0x418800U, 0x418830U, 0x4188b0U, 0x4188fcU,
	0x418e00U, 0x418e40U, 0x418e44U, 0x418e48U, 0x418e4cU,
	0x418e50U, 0x418e58U, 0x418e5cU, 0x418e60U, 0x418e64U,
	0x418e68U, 0x418e6cU, 0x418e70U, 0x418e74U, 0x418e78U,
	0x418e7cU, 0x418e80U, 0x418e84U, 0x418e88U, 0x418e8cU,
	0x418e90U, 0x418e94U, 0x419864U, 0x419a04U, 0x419a08U,
	0x419b48U, 0x419ba4U, 0x419e84U, 0x419ea8U, 0x419eacU,
};

void HalGa10b::buildPrivAccessMap(uint32_t *outWords, size_t byteSize) {
	if (!outWords || byteSize == 0U) {
		return;
	}
	memset(outWords, 0, byteSize);
	size_t numWords = byteSize / sizeof(uint32_t);
	for (uint32_t addr : kGa10bGrAccessMap) {
		uint32_t mapBit = addr >> 2U;
		uint32_t mapByte = mapBit >> 3U;
		uint32_t mapShift = mapBit & 0x7U;
		size_t wordIdx = mapByte / sizeof(uint32_t);
		if (wordIdx < numWords) {
			outWords[wordIdx] |= (1U << (((mapByte % 4U) * 8U) + mapShift));
		}
	}
}

void HalGa10b::initGrCtxHeader(
	uint32_t *hdrW,
	uint64_t grCtxVa,
	uint64_t patchCtxVa,
	uint64_t privAccessMapVa,
	uint64_t preemptCtxswVa) {
	if (!hdrW) {
		return;
	}
	// Exact `hw_ctxsw_prog_ga10b.h` byte offsets (`subctx.c:143-158, 207-212`).
	memset(hdrW, 0, 0x300U);
	hdrW[0x0cU / 4U] = 0x21U; // ctl = type_per_veid_header_v()
	hdrW[0x10U / 4U] = 0U;    // patch_count
	hdrW[0x14U / 4U] = static_cast<uint32_t>(patchCtxVa);
	hdrW[0x18U / 4U] = static_cast<uint32_t>(patchCtxVa >> 32U);
	hdrW[0x1cU / 4U] = 1U;    // zcull_mode_no_ctxsw_v()
	if (preemptCtxswVa != 0ULL) {
		uint64_t pShifted = preemptCtxswVa >> 8U;
		hdrW[0x64U / 4U] = static_cast<uint32_t>(pShifted >> 32U);
		hdrW[0x68U / 4U] = static_cast<uint32_t>(pShifted);
		hdrW[0x70U / 4U] = static_cast<uint32_t>(pShifted >> 32U);
		hdrW[0x74U / 4U] = static_cast<uint32_t>(pShifted);
	}
	hdrW[0x78U / 4U] = static_cast<uint32_t>(grCtxVa >> 32U);
	hdrW[0x7cU / 4U] = static_cast<uint32_t>(grCtxVa);
	hdrW[0xa0U / 4U] = 2U;    // priv_access_map_config_mode_use_map_f()
	hdrW[0xa4U / 4U] = static_cast<uint32_t>(privAccessMapVa);
	hdrW[0xa8U / 4U] = static_cast<uint32_t>(privAccessMapVa >> 32U);
}

void HalGa10b::initMainGrCtxHeaderPreSave(uint32_t *mainImgW) {
	if (!mainImgW) {
		return;
	}
	// Match `nvgpu_gr_ctx_init_zcull` (`ctx.c:656-664`) right before GOLDEN_IMAGE_SAVE.
	mainImgW[0x1cU / 4U] = 1U; // ctxsw_prog_main_image_zcull_mode_no_ctxsw_v()
	mainImgW[0x20U / 4U] = 0U; // zcull_ptr_lo
	mainImgW[0x60U / 4U] = 0U; // zcull_ptr_hi
}

void HalGa10b::initMainGrCtxHeaderFields(
	uint32_t *mainImgW,
	uint64_t patchCtxVa,
	uint64_t privAccessMapVa,
	uint32_t patchCount,
	bool enableGfxp,
	uint64_t preemptCtxswVa) {
	if (!mainImgW) {
		return;
	}
	// Update ONLY control fields from `nvgpu_gr_ctx_load_golden_ctx_image` (`ctx.c:426-477`)
	// and `nvgpu_gr_ctx_set_preemption_modes` (`ctx.c:596-615`), preserving FECS saved
	// magic/layout words (`0x08`, `0xe4`, `0xec`, `0xfc`, `0x100`, `0x1fc`, `0x200`, `0x2fc`).
	mainImgW[0xd0U / 4U] = 0U; // num_wfi_save_ops
	mainImgW[0xd4U / 4U] = 0U; // num_cta_save_ops
	mainImgW[0xd8U / 4U] = 0U; // num_gfxp_save_ops
	mainImgW[0xdcU / 4U] = 0U; // num_cilp_save_ops
	mainImgW[0xf4U / 4U] = 0U; // num_save_ops
	mainImgW[0xf8U / 4U] = 0U; // num_restore_ops
	mainImgW[0x10U / 4U] = patchCount;
	mainImgW[0x14U / 4U] = static_cast<uint32_t>(patchCtxVa);
	mainImgW[0x18U / 4U] = static_cast<uint32_t>(patchCtxVa >> 32U);
	mainImgW[0x1cU / 4U] = 1U; // zcull_mode_no_ctxsw
	mainImgW[0x20U / 4U] = 0U;
	mainImgW[0x60U / 4U] = 0U;
	mainImgW[0x28U / 4U] = 0U; // pm_mode_no_ctxsw
	mainImgW[0x2cU / 4U] = 0U;
	mainImgW[0x94U / 4U] = 0U;
	mainImgW[0x3cU / 4U] &= ~(1U << 3U); // verif_features_disabled
	if (enableGfxp && preemptCtxswVa != 0ULL) {
		uint64_t pShifted = preemptCtxswVa >> 8U;
		mainImgW[0x64U / 4U] = static_cast<uint32_t>(pShifted >> 32U);
		mainImgW[0x68U / 4U] = static_cast<uint32_t>(pShifted);
		mainImgW[0x70U / 4U] = static_cast<uint32_t>(pShifted >> 32U);
		mainImgW[0x74U / 4U] = static_cast<uint32_t>(pShifted);
		mainImgW[0x80U / 4U] = 1U; // graphics_preemption_options = GFXP
	} else {
		mainImgW[0x80U / 4U] = 0U; // graphics_preemption_options = WFI
	}
	mainImgW[0x84U / 4U] = 1U; // compute_preemption_options = CTA
	mainImgW[0xa0U / 4U] = 2U; // priv_access_map_config_mode_use_map
	mainImgW[0xa4U / 4U] = static_cast<uint32_t>(privAccessMapVa);
	mainImgW[0xa8U / 4U] = static_cast<uint32_t>(privAccessMapVa >> 32U);
}

uint32_t HalGa10b::buildGfxpPatchList(
	uint32_t *patchCtxW,
	size_t patchCtxBytes,
	uint64_t spillVa,
	uint32_t spillBytes,
	uint64_t pagepoolVa,
	uint32_t pagepoolBytes,
	uint64_t betacbVa,
	uint32_t betacbBytes,
	uint64_t rtvCbVa) {
	// Verified against `obj_ctx.c:337-368`, `gr_init_tu104.c:195-219`, `gr_init_gv11b_fusa.c:727-745,1215-1295`,
	// `gr_init_gp10b_fusa.c:155-188`, `gr_init_gm20b_fusa.c:413-438`.
	// All >> 8 addresses must fit in 32 bits (i.e. GPU VA < 1 TiB / 40-bit).
	if (!patchCtxW || patchCtxBytes < (18U * 8U) ||
	    spillVa == 0ULL || pagepoolVa == 0ULL || betacbVa == 0ULL || rtvCbVa == 0ULL ||
	    spillBytes == 0U || pagepoolBytes == 0U || betacbBytes == 0U ||
	    ((spillVa >> 40U) != 0ULL) || ((pagepoolVa >> 40U) != 0ULL) ||
	    ((betacbVa >> 40U) != 0ULL) || ((rtvCbVa >> 40U) != 0ULL)) {
		return 0U;
	}
	uint32_t maxEntries = static_cast<uint32_t>(patchCtxBytes / 8U);
	uint32_t count = 0U;
	auto emit = [&](uint32_t addr, uint32_t val) {
		if (count < maxEntries) {
			patchCtxW[count * 2U]      = addr;
			patchCtxW[count * 2U + 1U] = val;
			++count;
		}
	};

	// 1. BETACB (attrib CB) with GFXP extra capacity (`gv11b_gr_init_commit_global_attrib_cb`).
	uint32_t attrAddr = static_cast<uint32_t>(betacbVa >> 12U);
	uint32_t attrAddr28 = attrAddr & 0x0FFFFFFFU;
	uint32_t attrDiv128 = (betacbBytes / 128U) & 0x1FFFFFU;
	emit(GA10B_GR_GPCS_SETUP_ATTRIB_CB_BASE, attrAddr28 | 0x80000000U);
	emit(GA10B_GR_GPCS_TPCS_PE_PIN_CB_GLOBAL_BASE, attrAddr28 | 0x10000000U);
	emit(GA10B_GR_GPCS_TPCS_MPC_VTG_CB_GLOBAL_BASE, attrAddr28 | 0x10000000U);
	emit(GA10B_GR_GPCS_TPCS_TEX_RM_CB_0, attrAddr);
	emit(GA10B_GR_GPCS_TPCS_TEX_RM_CB_1, attrDiv128 | 0x80000000U);

	// 2. Per-channel pagepool (`gp10b_gr_init_commit_global_pagepool`, global_ctx=false).
	uint32_t ppAddr = static_cast<uint32_t>(pagepoolVa >> 8U);
	uint32_t ppPages = pagepoolBytes / 256U;
	if (ppPages == 0x200U) {
		ppPages = 0U; // hwmax encoding
	}
	emit(GA10B_GR_SCC_PAGEPOOL_BASE, ppAddr);
	emit(GA10B_GR_SCC_PAGEPOOL, (ppPages & 0x3FFU) | 0x80000000U);
	emit(GA10B_GR_GPCS_GCC_PAGEPOOL_BASE, ppAddr);
	emit(GA10B_GR_GPCS_GCC_PAGEPOOL, ppPages & 0x3FFU);

	// 3. GFXP spill buffer (`gv11b_gr_init_commit_ctxsw_spill`).
	emit(GA10B_GR_GPC0_SWDX_RM_SPILL_BUFFER_ADDR, static_cast<uint32_t>(spillVa >> 8U));
	emit(GA10B_GR_GPC0_SWDX_RM_SPILL_BUFFER_SIZE, (spillBytes / 256U) & 0xFFFFU);

	// 4. CBES reserve (`gv11b_gr_init_commit_cbes_reserve`).
	emit(GA10B_GR_GPCS_SWDX_BETA_CB_CTRL, GA10B_GR_GFXP_CBES_RESERVE);
	emit(GA10B_GR_GPCS_PPCS_CBM_BETA_CB_CTRL, GA10B_GR_GFXP_CBES_RESERVE);

	// 5. GFXP WFI timeout (`gv11b_gr_init_commit_gfxp_wfi_timeout`, unit already usec in GR_DEBUG_2).
	emit(GA10B_GR_FE_GFXP_WFI_TIMEOUT, GA10B_GR_GFXP_WFI_TIMEOUT_US);

	// 6. GFXP RTV circular buffer (`tu104_gr_init_commit_gfxp_rtv_cb`).
	uint32_t rtvAddr = static_cast<uint32_t>(rtvCbVa >> 8U);
	emit(GA10B_GR_SCC_RM_RTV_CB_BASE, rtvAddr);
	emit(GA10B_GR_SCC_RM_RTV_CB_SIZE, GA10B_GR_GFXP_RTV_CB_DIV_256B & 0x7FFFU);
	emit(GA10B_GR_GPCS_GCC_RM_RTV_CB_BASE, rtvAddr);
	emit(GA10B_GR_SCC_RM_GFXP_RESERVE, GA10B_GR_GFXP_RTV_CB_ADDER_DIV_256B & 0x7FFFU);

	return count;
}

void HalGa10b::setRaminGrPtr(uint32_t *raminW, uint64_t ctxHeaderVa) {
	if (!raminW) {
		return;
	}
	// `ramin_gv11b_fusa.c:32-46`: engine_cs_wfi(0) | wfi_mode_virtual(1<<2) | ptr_lo[31:12].
	raminW[132U] = 0x4U | static_cast<uint32_t>(ctxHeaderVa & 0xFFFFF000ULL);
	raminW[133U] = static_cast<uint32_t>(ctxHeaderVa >> 32U) & 0xFFU;
}

void HalGa10b::setRaminEngMethodBuffer(uint32_t *raminW, uint64_t engMethodBufGpuVa) {
	if (!raminW) {
		return;
	}
	// `ramin_gv11b_fusa.c:122-132`: hw_ram_gv11b.h words 136/137 (hi[16:0]).
	raminW[136U] = static_cast<uint32_t>(engMethodBufGpuVa);
	raminW[137U] = static_cast<uint32_t>(engMethodBufGpuVa >> 32U) & 0x1FFFFU;
}

int HalGa10b::bindBar2Block(const NvidiaMmioOps &mmio, uint64_t bar2InstBlkPhys) const {
	if (!mmio.read32 || !mmio.write32 ||
	    bar2InstBlkPhys == 0ULL ||
	    (bar2InstBlkPhys & 0xFFFULL) != 0ULL ||
	    (bar2InstBlkPhys >> 40U) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t ptrV = static_cast<uint32_t>((bar2InstBlkPhys >> 12U) & 0x0FFFFFFFU);
	uint32_t target = isIoCoherent() ? 0x20000000U : 0x30000000U;
	mmio.write32(mmio.ctx, 0U, GA10B_BUS_BAR2_BLOCK, 0x80000000U | target | ptrV);
	for (uint32_t i = 0U; i < 1000U; ++i) {
		if ((mmio.read32(mmio.ctx, 0U, GA10B_BUS_BIND_STATUS) & 0xCU) == 0U) {
			return NNV_OK;
		}
		if (mmio.delayUs) {
			mmio.delayUs(mmio.ctx, 5U);
		}
	}
	return NNV_ERR_TIMEOUT;
}

static void fecsClearMailbox(const NvidiaMmioOps &mmio, uint32_t idx, uint32_t mask) {
	// `ga10b_gr_falcon_fecs_ctxsw_clear_mailbox`: clear via RMW on GA10B.
	uint32_t v = mmio.read32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_MAILBOX(idx));
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_MAILBOX(idx), v & ~mask);
}

static int grWaitIdle(const NvidiaMmioOps &mmio, bool feOnly) {
	constexpr uint32_t kMaxPolls = 10000U;
	uint32_t mask = feOnly ? 0x4U : 0x1U; // gr_status: bit 2 = fe_method_lower, bit 0 = state_busy
	for (uint32_t i = 0U; i < kMaxPolls; ++i) {
		if ((mmio.read32(mmio.ctx, 0U, GA10B_GR_STATUS) & mask) == 0U) {
			return NNV_OK;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 10U);
	}
	return NNV_ERR_TIMEOUT;
}

static int fecsWaitHandshake(const NvidiaMmioOps &mmio, uint32_t *mb0Out) {
	constexpr uint32_t kMaxPolls = 10000U;
	uint32_t mb0 = 0U;
	for (uint32_t i = 0U; i < kMaxPolls; ++i) {
		mb0 = mmio.read32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_MAILBOX(0U));
		if (mb0 == 1U) { // FALCON_UCODE_HANDSHAKE_INIT_COMPLETE
			if (mb0Out) *mb0Out = mb0;
			return NNV_OK;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	if (mb0Out) *mb0Out = mb0;
	return NNV_ERR_TIMEOUT;
}

static int fecsSubmitMethod(
	const NvidiaMmioOps &mmio,
	uint32_t methodAddr,
	uint32_t methodData,
	uint32_t clrMask,
	uint32_t okMask,
	uint32_t failMask,
	bool waitNonZero,
	uint32_t *retValOut) {
	fecsClearMailbox(mmio, 0U, clrMask);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_METHOD_DATA, methodData);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_METHOD_PUSH, methodAddr & 0xFFFU);
	if (!waitNonZero && okMask == 0U && failMask == 0U) {
		return NNV_OK;
	}
	constexpr uint32_t kMaxPolls = 10000U;
	uint32_t mb0 = 0U;
	for (uint32_t i = 0U; i < kMaxPolls; ++i) {
		mb0 = mmio.read32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_MAILBOX(0U));
		if (waitNonZero) {
			if (mb0 != 0U) {
				if (retValOut) *retValOut = mb0;
				return NNV_OK;
			}
		} else {
			if (failMask != 0U && (mb0 & failMask) != 0U) {
				if (retValOut) *retValOut = mb0;
				return NNV_ERR_HW_FAULT;
			}
			if ((mb0 & okMask) != 0U) {
				if (retValOut) *retValOut = mb0;
				return NNV_OK;
			}
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	if (retValOut) *retValOut = mb0;
	return NNV_ERR_TIMEOUT;
}

static void writeNetlistAvList(const NvidiaMmioOps &mmio, const uint8_t *buf, uint32_t count) {
	if (!buf) return;
	for (uint32_t i = 0U; i < count; ++i) {
		Ga10bNetlistAv av{};
		memcpy(&av, buf + static_cast<size_t>(i) * sizeof(av), sizeof(av));
		mmio.write32(mmio.ctx, 0U, av.addr, av.value);
	}
}

static int fePwrModeForceOn(const NvidiaMmioOps &mmio, bool forceOn) {
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FE_PWR_MODE, forceOn ? 0x12U : 0x10U);
	for (uint32_t i = 0U; i < 1000U; ++i) {
		if (((mmio.read32(mmio.ctx, 0U, GA10B_GR_FE_PWR_MODE) >> 4U) & 0x1U) == 0U) {
			return NNV_OK;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 10U);
	}
	return NNV_ERR_TIMEOUT;
}

static uint32_t popcountU32(uint32_t v) {
	uint32_t n = 0U;
	while (v != 0U) {
		v &= (v - 1U);
		++n;
	}
	return n;
}

struct ScgTpcSlot {
	uint32_t gpc;
	uint32_t tpc;
};

static uint32_t buildScgTpcOrder(
	const NvidiaMmioOps &mmio,
	uint32_t numGpcs,
	ScgTpcSlot *outOrder,
	uint32_t maxSlots,
	uint32_t gpcTpcCounts[2],
	uint32_t *pdTpcOut) {
	uint32_t pdTpc = 0U;
	uint32_t gpcCap = (numGpcs < 2U) ? numGpcs : 2U;
	for (uint32_t g = 0U; g < gpcCap; ++g) {
		uint32_t gpcOff = g * GA10B_GR_GPC_STRIDE;
		uint32_t tpcCnt = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_FS_GPC + gpcOff) & 0x1FU;
		if (tpcCnt == 0U || tpcCnt > 4U) tpcCnt = 4U;
		gpcTpcCounts[g] = tpcCnt;
		pdTpc |= (tpcCnt & 0xFU) << (g * 4U);
	}
	if (pdTpcOut) *pdTpcOut = pdTpc;

	// Exact `gv100` SCG-balanced order for symmetric 2x4 GA10B (`[(1,3),(0,3),...,(0,0)]`).
	if (gpcCap == 2U && gpcTpcCounts[0] == 4U && gpcTpcCounts[1] == 4U && maxSlots >= 8U) {
		static const ScgTpcSlot kOrin2x4[8] = {
			{1U, 3U}, {0U, 3U}, {1U, 2U}, {0U, 2U},
			{1U, 1U}, {0U, 1U}, {1U, 0U}, {0U, 0U},
		};
		for (uint32_t i = 0U; i < 8U; ++i) {
			outOrder[i] = kOrin2x4[i];
		}
		return 8U;
	}

	uint32_t n = 0U;
	for (uint32_t g = 0U; g < gpcCap; ++g) {
		for (uint32_t t = 0U; t < gpcTpcCounts[g] && n < maxSlots; ++t) {
			outOrder[n++] = {g, t};
		}
	}
	return n;
}

static uint32_t getNonPesAwareTpc(const NvidiaMmioOps &mmio, uint32_t gpc, uint32_t tpc) {
	// Exact `gv11b_gr_init_get_nonpes_aware_tpc` (`gr_init_gv11b_fusa.c:339-364`).
	uint32_t gpcOff = gpc * GA10B_GR_GPC_STRIDE;
	uint32_t pesMask[2] = {
		mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_GPM_PD_PES_TPC_ID_MASK(0U) + gpcOff) & 0xFFU,
		mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_GPM_PD_PES_TPC_ID_MASK(1U) + gpcOff) & 0xFFU,
	};
	if ((pesMask[0] | pesMask[1]) == 0U) {
		pesMask[0] = 0x5U;
		pesMask[1] = 0xAU;
	}
	uint32_t tpcNew = 0U;
	uint32_t hitPes = 0U;
	for (uint32_t pes = 0U; pes < 2U; ++pes) {
		if ((pesMask[pes] & (1U << tpc)) != 0U) {
			hitPes = pes;
			break;
		}
		tpcNew += popcountU32(pesMask[pes]);
	}
	uint32_t priorMask = ((1U << tpc) - 1U) & pesMask[hitPes];
	return tpcNew + popcountU32(priorMask);
}

static void programSmIdEarly(
	const NvidiaMmioOps &mmio,
	uint32_t numGpcs,
	const ScgTpcSlot *order,
	uint32_t count) {
	// Pre-FECS `nvgpu_gr_init_sm_id_early_config` writes only `SM_CFG` and `GPM_PD_SM_ID`
	// using non-PES-aware physical TPC indices (`ga10b_gr_init_sm_id_numbering`).
	(void)numGpcs;
	for (uint32_t tpcId = 0U; tpcId < count; ++tpcId) {
		uint32_t gpc = order[tpcId].gpc;
		uint32_t gpcOff = gpc * GA10B_GR_GPC_STRIDE;
		uint32_t physTpc = getNonPesAwareTpc(mmio, gpc, order[tpcId].tpc);
		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_TPC0_SM_CFG + gpcOff + physTpc * GA10B_GR_TPC_IN_GPC_STRIDE, tpcId);
		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_GPM_PD_SM_ID(physTpc) + gpcOff, tpcId);
	}
}

static void programCwdTopology(
	const NvidiaMmioOps &mmio,
	uint32_t numGpcs,
	const ScgTpcSlot *order,
	uint32_t count,
	bool writeCwdFs) {
	uint32_t cwdSmId[16]{};
	uint32_t cwdGpcTpc[4]{};
	for (uint32_t tpcId = 0U; tpcId < count; ++tpcId) {
		uint32_t g = order[tpcId].gpc;
		uint32_t t = order[tpcId].tpc;
		uint32_t regIdx = tpcId / 4U;
		uint32_t shift = (tpcId % 4U) * 8U;
		cwdGpcTpc[regIdx] |= (((g & 0xFU) << 4U) | (t & 0xFU)) << shift;
		uint32_t smIdx = g + numGpcs * ((t & 4U) >> 2U);
		cwdSmId[smIdx] |= (tpcId & 0xFFU) << ((t & 3U) * 8U);
	}
	if (writeCwdFs) {
		mmio.write32(mmio.ctx, 0U, GA10B_GR_CWD_FS, (numGpcs & 0xFFU) | ((count & 0xFFU) << 8U));
	}
	for (uint32_t i = 0U; i < (count + 3U) / 4U; ++i) {
		mmio.write32(mmio.ctx, 0U, GA10B_GR_CWD_GPC_TPC_ID(i), cwdGpcTpc[i]);
	}
	for (uint32_t i = 0U; i < 16U; ++i) {
		mmio.write32(mmio.ctx, 0U, GA10B_GR_CWD_SM_ID(i), cwdSmId[i]);
	}
}

static void programRopMapping(
	const NvidiaMmioOps &mmio,
	uint32_t numGpcs,
	const uint32_t gpcTpcCounts[2],
	uint32_t totalTpcs) {
	// Exact `gv11b_gr_init_rop_mapping` (`gr_init_gv11b_fusa.c:1121-1212`) + `gr_config.c:802-818`.
	if (totalTpcs == 0U) {
		return;
	}
	static const uint32_t kPrimes[5] = {2U, 3U, 5U, 7U, 11U};
	uint32_t rowOffset = 3U;
	for (uint32_t p : kPrimes) {
		if ((totalTpcs % p) != 0U) {
			rowOffset = p;
			break;
		}
	}
	uint32_t tiles[8]{};
	uint32_t rem[2] = {
		(numGpcs > 0U) ? gpcTpcCounts[0] : 0U,
		(numGpcs > 1U) ? gpcTpcCounts[1] : 0U,
	};
	uint32_t tileCount = 0U;
	uint32_t gpcCap = (numGpcs < 2U) ? numGpcs : 2U;
	while (tileCount < totalTpcs && tileCount < 8U) {
		bool progressed = false;
		for (uint32_t g = 0U; g < gpcCap && tileCount < totalTpcs && tileCount < 8U; ++g) {
			if (rem[g] > 0U) {
				tiles[tileCount++] = g;
				--rem[g];
				progressed = true;
			}
		}
		if (!progressed) break;
	}

	uint32_t cfg = (rowOffset & 0xFFU) | ((tileCount & 0xFFU) << 8U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_CRSTR_MAP_TABLE_CFG, cfg);

	uint32_t mapRegs = (tileCount + 5U) / 6U;
	uint32_t base = 0U;
	uint32_t left = tileCount;
	for (uint32_t m = 0U; m < mapRegs; ++m) {
		uint32_t map = 0U;
		for (uint32_t off = 0U; off < 6U && left > 0U; ++off, --left) {
			map |= (tiles[base + off] & 0x1FU) << (off * 5U);
		}
		mmio.write32(mmio.ctx, 0U, GA10B_GR_CRSTR_GPC_MAP(m), map);
		mmio.write32(mmio.ctx, 0U, GA10B_GR_PPCS_WWDX_MAP_GPC_MAP(m), map);
		mmio.write32(mmio.ctx, 0U, GA10B_GR_RSTR2D_GPC_MAP(m), map);
		base += 6U;
	}

	mmio.write32(mmio.ctx, 0U, GA10B_GR_PPCS_WWDX_MAP_TABLE_CFG, cfg);
	uint32_t j = 1U;
	for (uint32_t i = 0U; i < 5U; ++i) {
		uint32_t coeff =
			(((1U << j) % tileCount) & 0xFFU) |
			((((1U << (j + 1U)) % tileCount) & 0xFFU) << 8U) |
			((((1U << (j + 2U)) % tileCount) & 0xFFU) << 16U) |
			((((1U << (j + 3U)) % tileCount) & 0xFFU) << 24U);
		mmio.write32(mmio.ctx, 0U, GA10B_GR_PPCS_WWDX_MAP_TABLE_CFG_COEFF(i), coeff);
		j += 4U;
	}
	mmio.write32(mmio.ctx, 0U, GA10B_GR_RSTR2D_MAP_TABLE_CFG, cfg);

	// Match `nvgpu_gr_zcull_init_hw` (`zcull.c:103-179`), `gv11b_gr_program_zcull_mapping`,
	// and `gm20b_gr_init_zcull_hw` (`zcull_gm20b.c:17-92`).
	uint32_t zcullMapTiles[8]{};
	uint32_t bankCounters[2]{};
	for (uint32_t m = 0U; m < tileCount && m < 8U; ++m) {
		uint32_t g = tiles[m] & 1U;
		zcullMapTiles[m] = bankCounters[g]++;
	}
	uint32_t mapVal = 0U;
	for (uint32_t k = 0U; k < 8U; ++k) {
		mapVal |= (zcullMapTiles[k] & 0x7U) << (k * 4U);
	}
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_ZCULL_SM_IN_GPC_NUMBER_MAP(0U), mapVal);

	uint32_t rcpConserv = (0x00800000U + totalTpcs - 1U) / totalTpcs;
	bool floorsweep = false;
	uint32_t gpcZcbs[2] = {gpcTpcCounts[0], gpcTpcCounts[1]};
	for (uint32_t g = 0U; g < gpcCap; ++g) {
		uint32_t fsGpc = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_FS_GPC + g * GA10B_GR_GPC_STRIDE);
		uint32_t zcb = (fsGpc >> 16U) & 0x1FU;
		if (zcb == 0U || zcb > 4U) {
			zcb = gpcTpcCounts[g];
		}
		gpcZcbs[g] = zcb;
		if (zcb != 4U && zcb != 0U) {
			floorsweep = true;
		}
	}
	for (uint32_t g = 0U; g < gpcCap; ++g) {
		uint32_t off = g * GA10B_GR_GPC_STRIDE;
		uint32_t tilesPerRow = floorsweep ? 4U : gpcTpcCounts[g];
		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_ZCULL_RAM_ADDR + off,
		             ((rowOffset & 0xFU) << 8U) | (tilesPerRow & 0xFU));
		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_ZCULL_FS + off,
		             ((gpcZcbs[g] & 0xFU) << 16U) | (totalTpcs & 0x1FFU));
		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_ZCULL_SM_NUM_RCP + off, rcpConserv & 0xFFFFFFU);
	}
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_PPCS_WWDX_SM_NUM_RCP, rcpConserv & 0xFFFFFFU);
}

static int setupGrHwPostFecs(
	const NvidiaMmioOps &mmio,
	uint32_t numGpcs,
	uint32_t activeLtcs,
	const ScgTpcSlot *order,
	uint32_t tpcCount,
	const uint32_t gpcTpcCounts[2],
	uint32_t pdTpc) {
	// Match `gr_init_setup_hw` (`common/gr/gr.c:238-295`) after FECS handshake & ctx size discovery.
	mmio.write32(mmio.ctx, 0U, GA10B_GR_ENGINE_CONFIG, 0x0000000FU);
	uint32_t mmuCtrl = mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_CTRL) & 0x0B00087DU;
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_PRI_MMU_CTRL, mmuCtrl);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_PRI_MMU_PM_UNIT_MASK, 0U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_PRI_MMU_PM_REQ_MASK, 0U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_PRI_MMU_DEBUG_CTRL, mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_DEBUG_CTRL));
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_PRI_MMU_DEBUG_WR, mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_DEBUG_WR));
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_PRI_MMU_DEBUG_RD, mmio.read32(mmio.ctx, 0U, GA10B_FB_MMU_DEBUG_RD));
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_MMU_NUM_ACTIVE_LTCS, activeLtcs ? activeLtcs : 2U);

	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_PPC0_PES_VSC_STREM,
	             mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_PPC0_PES_VSC_STREM) | 1U);

	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_HOST_INT_ENABLE, 0x007F0003U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FE_HWW_ESR, 0xC0000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_MEMFMT_HWW_ESR, 0xC0000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_PD_HWW_ESR, 0xC0000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SCC_HWW_ESR, 0xC0000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_DS_HWW_ESR, 0xC0000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SSYNC_HWW_ESR, 0xC0000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_MME_HWW_ESR, 0xC0000000U);

	// Exact `ga10b_gr_intr_enable_gpc_exceptions` (`gr_intr_ga10b_fusa.c:341-374`).
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_TPCCS_TPC_EXCEPTION_EN, 0x16U); // SM | PE | MPC
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_ROPS_ZROP_HWW_ESR, 0xC0000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_ROPS_CROP_HWW_ESR, 0xC0000000U);
	uint32_t maxTpcPerGpc = 4U;
	uint32_t tpcMask = (1U << maxTpcPerGpc) - 1U;
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_GPCCS_GPC_EXCEPTION_EN, 0xFC00603FU | (tpcMask << 16U));
	mmio.write32(mmio.ctx, 0U, GA10B_GR_EXCEPTION1_EN, (1U << numGpcs) - 1U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_EXCEPTION_EN, 0x010003BFU);

	mmio.write32(mmio.ctx, 0U, GA10B_GR_PD_NUM_TPC_PER_GPC(0U), pdTpc);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_DS_NUM_TPC_PER_GPC(0U), pdTpc);
	programRopMapping(mmio, numGpcs, gpcTpcCounts, tpcCount);
	// Match `nvgpu_gr_zbc_load_table` + `ga10b_gr_zbc_load_static_table` (`gr.c:285`, `zbc_ga10b.c:39-111`).
	static const uint32_t kZbcColors[3][4] = {
		{0xFF000000U, 0xFF000000U, 0xFF000000U, 0xFF000000U},
		{0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U},
		{0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU},
	};
	for (uint32_t idx = 1U; idx <= 3U; ++idx) {
		const uint32_t *c = kZbcColors[idx - 1U];
		mmio.write32(mmio.ctx, 0U, GA10B_GR_ROPS_CROP_ZBC_INDEX, idx & 0x1FU);
		for (uint32_t w = 0U; w < 4U; ++w) {
			mmio.write32(mmio.ctx, 0U, GA10B_GR_ROPS_CROP_ZBC_COLOR(w), c[w]);
		}
		mmio.write32(mmio.ctx, 0U, GA10B_LTC_DSTG_ZBC_INDEX, idx & 0x1FU);
		for (uint32_t w = 0U; w < 4U; ++w) {
			mmio.write32(mmio.ctx, 0U, GA10B_LTC_DSTG_ZBC_COLOR(w), c[w]);
		}
	}
	for (uint32_t i = 0U; i < 8U; ++i) {
		mmio.write32(mmio.ctx, 0U, GA10B_GR_PD_DIST_SKIP_TABLE(i), 0U);
	}
	programCwdTopology(mmio, numGpcs, order, tpcCount, true);
	// Match `NVGPU_ERRATA_2557724` (`ga100_gr_init_set_sm_l1tag_surface_collector`, `hal_ga10b.c:2064`).
	uint32_t l1tag = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_TPC0_SM_L1TAG_CTRL);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_SM_L1TAG_CTRL, l1tag | 0x20000000U);
	return grWaitIdle(mmio, false);
}

static void programLivePesMask(const NvidiaMmioOps &mmio, uint32_t numGpcs) {
	// Exact `gv11b_gr_config_set_live_pes_mask` (`gr_config_gv11b_fusa.c:47-74`).
	uint32_t pesMask = 0U;
	for (uint32_t g = 0U; g < numGpcs && g < 2U; ++g) {
		uint32_t gpcOff = g * GA10B_GR_GPC_STRIDE;
		uint32_t live = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_GPM_PD_LIVE_PHYSICAL_PES + gpcOff) & 0xFU;
		pesMask |= live << (4U * g);
	}
	for (uint32_t g = 0U; g < numGpcs && g < 2U; ++g) {
		uint32_t gpcOff = g * GA10B_GR_GPC_STRIDE;
		mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_SWDX_PES_MASK + gpcOff, pesMask);
	}
}

struct Ga10bGatingProdEntry {
	uint32_t addr;
	uint32_t prod;
};

// Exact `ga10b_slcg_gr[]` (53 entries) from `ga10b_gating_reglist.c:47-101`.
static const Ga10bGatingProdEntry kGa10bSlcgGrProd[53] = {
	{0x004041f4U, 0x00200000U}, {0x00409134U, 0x00000140U}, {0x00409894U, 0x00000000U},
	{0x00406004U, 0x00000000U}, {0x00405864U, 0x00000000U}, {0x00405bf4U, 0x00000000U},
	{0x004078c4U, 0x00000000U}, {0x00405910U, 0xfffffff0U}, {0x00408044U, 0x00000000U},
	{0x00407004U, 0x00000002U}, {0x0041a134U, 0x00000140U}, {0x0041a894U, 0x00000000U},
	{0x00418974U, 0x00000000U}, {0x00418e10U, 0xfffffffeU}, {0x0041889cU, 0x00000000U},
	{0x0041949cU, 0x00000000U}, {0x00418504U, 0x00000000U}, {0x0041860cU, 0x00000000U},
	{0x0041868cU, 0x00000000U}, {0x0041871cU, 0x00000000U}, {0x00418388U, 0x00000000U},
	{0x0041882cU, 0x00000000U}, {0x00418bc0U, 0x00000000U}, {0x00418c74U, 0xffffff80U},
	{0x00418cf4U, 0xfffffff0U}, {0x00418d74U, 0xffffffe0U}, {0x00418f10U, 0xffffffe0U},
	{0x00419024U, 0x000001feU}, {0x00419d24U, 0x00000000U}, {0x0041986cU, 0x00000104U},
	{0x00419c84U, 0x0003fffcU}, {0x00419c8cU, 0xff71f384U}, {0x00419c94U, 0x38f00340U},
	{0x00419ca4U, 0x00003ffcU}, {0x00419cacU, 0x0001f800U}, {0x00419cb4U, 0x00001d00U},
	{0x00419a44U, 0x00000008U}, {0x00419a4cU, 0x000001f8U}, {0x00419a54U, 0x0000003cU},
	{0x00419a5cU, 0x0000000cU}, {0x00419a64U, 0x00000182U}, {0x00419a7cU, 0x0000003cU},
	{0x00419a84U, 0x0000000cU}, {0x00419c74U, 0x0000001eU}, {0x0041be2cU, 0x04115fc0U},
	{0x0041bfecU, 0xfffffff0U}, {0x0041bed4U, 0xfffffff8U}, {0x0041b81cU, 0x00000000U},
	{0x0041b878U, 0x00000000U}, {0x0041b89cU, 0x00000000U}, {0x0041bc1cU, 0x00000000U},
	{0x0041bc78U, 0x00000000U}, {0x0041bc9cU, 0x00000000U},
};

// Exact `ga10b_blcg_gr[]` (55 entries) from `ga10b_gating_reglist.c:223-279`.
static const Ga10bGatingProdEntry kGa10bBlcgGrProd[55] = {
	{0x004041f0U, 0x0000c646U}, {0x00409890U, 0x0000007fU}, {0x004098b0U, 0x0000007fU},
	{0x00406000U, 0x0000c444U}, {0x00405860U, 0x0000c242U}, {0x00405bf0U, 0x0000c444U},
	{0x004078c0U, 0x00004242U}, {0x0040590cU, 0x0000c444U}, {0x00408040U, 0x0000c444U},
	{0x00407000U, 0x4000c242U}, {0x0041a890U, 0x0000427fU}, {0x0041a8b0U, 0x0000007fU},
	{0x00418970U, 0x0000c242U}, {0x00418e0cU, 0x0000c444U}, {0x00418898U, 0x00004242U},
	{0x00419498U, 0x00004242U}, {0x00418500U, 0x0000c244U}, {0x00418608U, 0x0000c242U},
	{0x00418688U, 0x0000c242U}, {0x00418718U, 0x00000042U}, {0x00418828U, 0x00008444U},
	{0x00418bbcU, 0x0000c242U}, {0x00418c70U, 0x0000c444U}, {0x00418cf0U, 0x0000c444U},
	{0x00418d70U, 0x0000c444U}, {0x00418f0cU, 0x0000c444U}, {0x00419020U, 0x0000c242U},
	{0x00419868U, 0x00008242U}, {0x00419c80U, 0x00004045U}, {0x00419c88U, 0x00004047U},
	{0x00419c90U, 0x00004046U}, {0x00419c98U, 0x00000042U}, {0x00419ca0U, 0x00004047U},
	{0x00419ca8U, 0x00000046U}, {0x00419cb0U, 0x00000045U}, {0x00419a40U, 0x00000242U},
	{0x00419a48U, 0x00000242U}, {0x00419a50U, 0x00000242U}, {0x00419a58U, 0x00000242U},
	{0x00419a60U, 0x00000244U}, {0x00419a68U, 0x00000242U}, {0x00419a78U, 0x00000242U},
	{0x00419a80U, 0x00000242U}, {0x00419a70U, 0x00000545U}, {0x00419a88U, 0x00000545U},
	{0x00419c70U, 0x0000c444U}, {0x0041be28U, 0x00008242U}, {0x0041bfe8U, 0x0000c444U},
	{0x0041bed0U, 0x0000c444U}, {0x0041b818U, 0x0000c242U}, {0x0041b874U, 0x0000c242U},
	{0x0041b898U, 0x0000c242U}, {0x0041bc18U, 0x0000c242U}, {0x0041bc74U, 0x0000c242U},
	{0x0041bc98U, 0x0000c242U},
};

int HalGa10b::loadPmuClockGatingProd(const NvidiaMmioOps &mmio) const {
	if (!mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	mmio.write32(mmio.ctx, 0U, 0x0010a134U, 0x00040140U);
	mmio.write32(mmio.ctx, 0U, 0x0010aa74U, 0x00000400U);
	mmio.write32(mmio.ctx, 0U, 0x0010ae74U, 0x00000000U);
	mmio.write32(mmio.ctx, 0U, 0x0010aa70U, 0x00000045U);
	return NNV_OK;
}

void HalGa10b::initIdleCounters(const NvidiaMmioOps &mmio) const {
	if (!mmio.read32 || !mmio.write32) {
		return;
	}
	const uint32_t clearMask = GA10B_PPWR_PMU_IDLE_CTRL_VALUE_MASK | GA10B_PPWR_PMU_IDLE_CTRL_FILTER_MASK;

	// Counter 1: GR | CE2 busy cycles (Device Utilization %)
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK(1U),
	             GA10B_PPWR_PMU_IDLE_MASK_GR | GA10B_PPWR_PMU_IDLE_MASK_CE2);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK_1(1U), 0U);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK_2(1U), 0U);
	uint32_t ctrl1 = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_CTRL(1U));
	ctrl1 = (ctrl1 & ~clearMask) | GA10B_PPWR_PMU_IDLE_CTRL_VALUE_BUSY;
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_CTRL(1U), ctrl1);

	// Counter 2: ALWAYS total cycles (denominator)
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK(2U), 0U);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK_1(2U), 0U);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK_2(2U), 0U);
	uint32_t ctrl2 = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_CTRL(2U));
	ctrl2 = (ctrl2 & ~clearMask) | GA10B_PPWR_PMU_IDLE_CTRL_VALUE_ALWAYS;
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_CTRL(2U), ctrl2);

	// Counter 3: GR-only busy cycles (Renderer / Tiler Utilization %)
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK(3U), GA10B_PPWR_PMU_IDLE_MASK_GR);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK_1(3U), 0U);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_MASK_2(3U), 0U);
	uint32_t ctrl3 = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_CTRL(3U));
	ctrl3 = (ctrl3 & ~clearMask) | GA10B_PPWR_PMU_IDLE_CTRL_VALUE_BUSY;
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_CTRL(3U), ctrl3);

	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(1U), GA10B_PPWR_PMU_IDLE_COUNT_RESET);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(2U), GA10B_PPWR_PMU_IDLE_COUNT_RESET);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(3U), GA10B_PPWR_PMU_IDLE_COUNT_RESET);
}

bool HalGa10b::sampleIdleCounters(
	const NvidiaMmioOps &mmio,
	uint32_t *devBusyOut,
	uint32_t *grBusyOut,
	uint32_t *totalOut) const {
	if (!mmio.read32 || !mmio.write32 || !devBusyOut || !grBusyOut || !totalOut) {
		return false;
	}
	const uint32_t rawDev   = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(1U));
	const uint32_t rawGr    = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(3U));
	const uint32_t rawTotal = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(2U));

	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(1U), GA10B_PPWR_PMU_IDLE_COUNT_RESET);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(2U), GA10B_PPWR_PMU_IDLE_COUNT_RESET);
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_IDLE_COUNT(3U), GA10B_PPWR_PMU_IDLE_COUNT_RESET);

	auto isBad = [](uint32_t v) -> bool {
		return v == 0xFFFFFFFFU || (v & 0xFFFF0000U) == 0xBADF0000U;
	};
	if (isBad(rawDev) || isBad(rawGr) || isBad(rawTotal)) {
		return false;
	}
	const uint32_t dev   = rawDev & GA10B_PPWR_PMU_IDLE_COUNT_VALUE_MASK;
	const uint32_t gr    = rawGr & GA10B_PPWR_PMU_IDLE_COUNT_VALUE_MASK;
	const uint32_t total = rawTotal & GA10B_PPWR_PMU_IDLE_COUNT_VALUE_MASK;
	// Reject 0 (clocked off / uninitialized) or saturated 31-bit windows (>~1.6-10 s without polling).
	if (total == 0U || total >= 0x7F000000U) {
		return false;
	}
	*devBusyOut = dev;
	*grBusyOut  = gr;
	*totalOut   = total;
	return true;
}

int HalGa10b::loadGrClockGatingProd(const NvidiaMmioOps &mmio) const {
	if (!mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	for (const Ga10bGatingProdEntry &e : kGa10bSlcgGrProd) {
		mmio.write32(mmio.ctx, 0U, e.addr, e.prod);
	}
	for (const Ga10bGatingProdEntry &e : kGa10bBlcgGrProd) {
		mmio.write32(mmio.ctx, 0U, e.addr, e.prod);
	}
	return NNV_OK;
}

static const Ga10bGatingProdEntry kGa10bEarlyGatingProd[] = {
	{0x001200a8U, 0x00000000U}, // slcg_priring
	{0x00001c04U, 0x00000000U}, // slcg_bus
	{0x00001c00U, 0x00000042U}, // blcg_bus
	{0x0010e07cU, 0x00000000U}, // slcg_chiplet
	{0x0010e17cU, 0x00000000U},
	{0x00009600U, 0x00000000U}, // slcg_timer
	{0x00100d14U, 0x00010c20U}, // slcg_fb
	{0x00100c9cU, 0x00000000U},
	{0x00100d10U, 0x0000c270U}, // blcg_fb
	{0x00100d30U, 0x0000c270U},
	{0x00100c98U, 0x00004242U},
	{0x0013c824U, 0x00000000U}, // slcg_xbar
	{0x0013dc08U, 0x00000000U},
	{0x0013c924U, 0x00000000U},
	{0x0013cb84U, 0x00000000U},
	{0x0013cb8cU, 0x00000000U},
	{0x0013c820U, 0x0001004aU}, // blcg_xbar
	{0x0013dc04U, 0x0001004aU},
	{0x0013c920U, 0x0000004aU},
	{0x0013cb80U, 0x00000042U},
	{0x0013cb88U, 0x00000042U},
	{0x000043f4U, 0x00000000U}, // slcg_hshub
	{0x000047f4U, 0x00000000U},
	{0x00004bf4U, 0x00000000U},
	{0x000043f0U, 0x0000c242U}, // blcg_hshub
	{0x000047f0U, 0x0000c242U},
	{0x00004bf0U, 0x0000c242U},
	{0x00128048U, 0x00000000U}, // slcg_rs_ctrl_{fbp,gpc,sys}
	{0x00124048U, 0x00000000U},
	{0x00122048U, 0x00000000U},
	{0x00128250U, 0x00000000U}, // slcg_rs_{fbp,gpc,sys}
	{0x00121250U, 0x00000000U},
	{0x00124250U, 0x00000000U},
	{0x00120a50U, 0x00000000U},
	{0x00122250U, 0x00000000U},
	{0x00104204U, 0x00000000U}, // slcg_ce2
	{0x00104200U, 0x0000c244U}, // blcg_ce
	{0x00b66a00U, 0x00000000U}, // slcg_ctrl
};

int HalGa10b::loadEarlyClockGatingProd(
	const NvidiaMmioOps &mmio,
	const Ga10bTopDevice *devs,
	size_t devCount) const {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	for (const Ga10bGatingProdEntry &e : kGa10bEarlyGatingProd) {
		mmio.write32(mmio.ctx, 0U, e.addr, e.prod);
	}
	if (devs && devCount > 0U) {
		uint32_t seen[32]{};
		size_t seenCount = 0U;
		for (size_t i = 0U; i < devCount; ++i) {
			uint32_t rlBase = devs[i].rlPriBase;
			if (rlBase == 0U) {
				continue;
			}
			bool dup = false;
			for (size_t j = 0U; j < seenCount; ++j) {
				if (seen[j] == rlBase) {
					dup = true;
					break;
				}
			}
			if (!dup && seenCount < 32U) {
				seen[seenCount++] = rlBase;
				mmio.write32(mmio.ctx, 0U, rlBase + 0x54U, 0x00000000U); // slcg_runlist
				mmio.write32(mmio.ctx, 0U, rlBase + 0x50U, 0x00004042U); // blcg_runlist
			}
		}
	}
	uint32_t tsCtrl = mmio.read32(mmio.ctx, 0U, GA10B_SMCARB_TIMESTAMP_CTRL);
	mmio.write32(mmio.ctx, 0U, GA10B_SMCARB_TIMESTAMP_CTRL, tsCtrl & ~0x1U);
	return NNV_OK;
}

static inline void pmuCleanInvCacheRange(const void *ptr, size_t bytes) {
#if defined(__aarch64__) || defined(__arm64__)
	if (!ptr || bytes == 0U) {
		return;
	}
	uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63U);
	uintptr_t end   = (reinterpret_cast<uintptr_t>(ptr) + bytes + 63U) & ~static_cast<uintptr_t>(63U);
	for (uintptr_t addr = start; addr < end; addr += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)ptr;
	(void)bytes;
#endif
}

void HalGa10b::buildPmuBootParams(
	Ga10bPmuBootParams *out,
	uint64_t coreDumpPhys,
	uint32_t coreDumpSize,
	uint64_t superSurfaceGpuVa,
	uint32_t superSurfaceBytes,
	uint64_t pmuInstBlkPhys,
	uint8_t *superSurfaceCpu,
	uint64_t traceBufGpuVa,
	uint32_t traceBufBytes) {
	if (!out) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->bl.bootType = GA10B_PMU_BOOT_TYPE_NVRM;
	out->bl.size     = static_cast<uint16_t>(sizeof(*out));
	out->bl.version  = GA10B_PMU_BOOT_VERSION;
	out->bl.pad      = 0U;

	out->rtos.coreDumpPhys = coreDumpPhys;
	out->rtos.coreDumpSize = coreDumpSize;
	out->rtos.pad          = 0U;

	uint64_t ssAddr = GA10B_PMU_AMAP_EXTMEM3_START + superSurfaceGpuVa;
	out->cmdLineArgs.cpuFreqHz = GA10B_PMU_CPU_FREQ_HZ;
	if (traceBufBytes > 0U) {
		// Shares offset 124 (`cmdLineArgs.gc6Ctx`) with `pmu_cmdline_args_v5.nvgpu_trace_buf` in `pmu->fw` union.
		uint64_t traceAddr = GA10B_PMU_AMAP_EXTMEM3_START + traceBufGpuVa;
		out->cmdLineArgs.gc6Ctx.lo     = static_cast<uint32_t>(traceAddr);
		out->cmdLineArgs.gc6Ctx.hi     = static_cast<uint32_t>(traceAddr >> 32U);
		out->cmdLineArgs.gc6Ctx.params = (traceBufBytes & 0x1FFFFFFFU) | GA10B_PMU_DMAIDX_VIRT_FLAG;
	}
	out->cmdLineArgs.superSurface.lo     = static_cast<uint32_t>(ssAddr);
	out->cmdLineArgs.superSurface.hi     = static_cast<uint32_t>(ssAddr >> 32U);
	out->cmdLineArgs.superSurface.params = (superSurfaceBytes & 0x1FFFFFFFU) | GA10B_PMU_DMAIDX_VIRT_FLAG;
	out->cmdLineArgs.flags               = 0U;
	out->cmdLineArgs.ctxBindAddr         = ((static_cast<uint32_t>(pmuInstBlkPhys >> 12U)) & 0x0FFFFFFFU) | 0x60000000U;

	if (superSurfaceCpu) {
		uint32_t vaLo = static_cast<uint32_t>(superSurfaceGpuVa);
		uint32_t vaHi = static_cast<uint32_t>(superSurfaceGpuVa >> 32U);
		memcpy(superSurfaceCpu + GA10B_PMU_SS_HDR_ADDR_OFF, &vaLo, sizeof(vaLo));
		memcpy(superSurfaceCpu + GA10B_PMU_SS_HDR_ADDR_OFF + 4U, &vaHi, sizeof(vaHi));
	}
}

static bool pmuWaitPrivUnlocked(const NvidiaMmioOps &mmio, uint32_t maxPolls) {
	for (uint32_t i = 0U; i < maxPolls; ++i) {
		uint32_t hwcfg2 = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_FALCON_BASE + GA10B_FALCON_HWCFG2);
		if (((hwcfg2 >> 13U) & 0x1U) == 0U) {
			return true;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	return false;
}

static int pmuWaitPtcbMsg(
	const NvidiaMmioOps &mmio,
	uint8_t *superSurfaceCpu,
	uint32_t maxPolls,
	bool expectInit,
	uint8_t expectedSeqNumId,
	uint32_t *statusOut,
	Ga10bPmuPtcbDiag *diagOut) {
	for (uint32_t i = 0U; i < maxPolls; ++i) {
		if (!pmuWaitPrivUnlocked(mmio, 100U)) {
			continue;
		}
		uint32_t irq = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_FALCON_IRQSTAT);
		if ((irq & GA10B_PPWR_FALCON_IRQSTAT_SWGEN0) != 0U) {
			mmio.write32(mmio.ctx, 0U, GA10B_PPWR_FALCON_IRQSCLR, GA10B_PPWR_FALCON_IRQSTAT_SWGEN0);
		}
		if (!pmuWaitPrivUnlocked(mmio, 100U)) {
			continue;
		}
		uint32_t msgHead = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_MSGQ_HEAD);
		uint32_t msgTail = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_MSGQ_TAIL);
		if (msgHead >= GA10B_PMU_FBQ_NUM_ELEMENTS || msgTail >= GA10B_PMU_FBQ_NUM_ELEMENTS) {
			if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
			continue;
		}
		if (msgHead != msgTail) {
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			const uint8_t *msgSlot =
				superSurfaceCpu + GA10B_PMU_SS_PTCB_MSGQ_OFF + msgTail * GA10B_PMU_FBQ_ELEMENT_BYTES;
			pmuCleanInvCacheRange(msgSlot, sizeof(Ga10bPmuRpcHeader));
			Ga10bPmuRpcHeader hdr{};
			memcpy(&hdr, msgSlot, sizeof(hdr));
			if (diagOut) {
				if (diagOut->popCount < 4U) {
					uint32_t idx = diagOut->popCount;
					diagOut->popTail[idx] = msgTail;
					diagOut->popHead[idx] = msgHead;
					diagOut->popHdr[idx]  = hdr;
				}
				++diagOut->popCount;
			}
			uint32_t nextTail = (msgTail + 1U) % GA10B_PMU_FBQ_NUM_ELEMENTS;
			mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_MSGQ_TAIL, nextTail);
			if (expectInit) {
				if (hdr.unitId == GA10B_PMU_UNIT_INIT_DGPU && hdr.function == 0x00U) {
					return NNV_OK;
				}
				continue;
			}
			if ((hdr.flags & GA10B_PMU_RPC_FLAG_RESPONSE) != 0U && hdr.seqNumId == expectedSeqNumId) {
				if (statusOut) *statusOut = hdr.flcnStatus;
				return (hdr.flcnStatus == 0U) ? NNV_OK : NNV_ERR_HW_FAULT;
			}
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	return NNV_ERR_TIMEOUT;
}

static int pmuSendPtcbCmd(
	const NvidiaMmioOps &mmio,
	uint8_t *superSurfaceCpu,
	const void *rpcBytes,
	uint32_t sendBytes) {
	if (!pmuWaitPrivUnlocked(mmio, 1000U)) {
		return NNV_ERR_TIMEOUT;
	}
	uint32_t cmdHead = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_QUEUE_HEAD(0U));
	if (cmdHead >= GA10B_PMU_FBQ_NUM_ELEMENTS) {
		return NNV_ERR_HW_FAULT;
	}
	uint8_t *slot = superSurfaceCpu + GA10B_PMU_SS_PTCB_CMDQ_OFF + cmdHead * GA10B_PMU_FBQ_ELEMENT_BYTES;
	memset(slot, 0, sendBytes);
	memcpy(slot, rpcBytes, sendBytes);
	pmuCleanInvCacheRange(slot, sendBytes);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	uint32_t nextHead = (cmdHead + 1U) % GA10B_PMU_FBQ_NUM_ELEMENTS;
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_PMU_QUEUE_HEAD(0U), nextHead);
	return NNV_OK;
}

int HalGa10b::bootstrapLsPmuAndGrFalcons(
	const NvidiaMmioOps &mmio,
	uint64_t bootArgsPhys,
	uint8_t *superSurfaceCpu,
	uint32_t timeoutMs,
	uint32_t *pmuBrOut,
	uint32_t *lastRpcStatusOut,
	uint32_t *failSubstepOut,
	Ga10bPmuPtcbDiag *diagOut) const {
	if (failSubstepOut) *failSubstepOut = 0U;
	if (diagOut) memset(diagOut, 0, sizeof(*diagOut));
	if (!mmio.read32 || !mmio.write32 || !superSurfaceCpu || bootArgsPhys == 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t maxPolls = (timeoutMs == 0U ? 1000U : timeoutMs) * 10U;

	(void)loadPmuClockGatingProd(mmio);

	// Clear any stale non-buffer MMU fault status before starting LS-PMU.
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_FAULT_STATUS, 0x80000000U);

	uint64_t mbAddr = GA10B_PMU_AMAP_EXTMEM2_START + bootArgsPhys;
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_FALCON_BASE + GA10B_FALCON_MAILBOX0, static_cast<uint32_t>(mbAddr));
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_FALCON_BASE + GA10B_FALCON_MAILBOX1, static_cast<uint32_t>(mbAddr >> 32U));
	mmio.write32(mmio.ctx, 0U, GA10B_PPWR_FALCON2_BASE + GA10B_PRISCV_CPUCTL, 0x1U);

	uint32_t br = 0U;
	bool bromOk = false;
	for (uint32_t i = 0U; i < maxPolls; ++i) {
		br = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_FALCON2_BASE + GA10B_PRISCV_BR_RETCODE);
		uint32_t res = br & 0x3U;
		if (res == 3U) {
			bromOk = true;
			break;
		}
		if (res == 2U) {
			if (pmuBrOut) *pmuBrOut = br;
			if (failSubstepOut) *failSubstepOut = 1U;
			return NNV_ERR_HW_FAULT;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 100U);
	}
	if (pmuBrOut) *pmuBrOut = br;
	if (!bromOk) {
		if (failSubstepOut) *failSubstepOut = 1U;
		return NNV_ERR_TIMEOUT;
	}
	if (!pmuWaitPrivUnlocked(mmio, maxPolls)) {
		if (failSubstepOut) *failSubstepOut = 2U;
		return NNV_ERR_TIMEOUT;
	}
	if (diagOut) {
		diagOut->initMsgHead = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_MSGQ_HEAD);
		diagOut->initMsgTail = mmio.read32(mmio.ctx, 0U, GA10B_PPWR_PMU_MSGQ_TAIL);
	}

	int rc = pmuWaitPtcbMsg(mmio, superSurfaceCpu, maxPolls, true, 0U, lastRpcStatusOut, diagOut);
	if (rc != NNV_OK) {
		if (failSubstepOut) *failSubstepOut = 3U;
		return rc;
	}

	Ga10bPmuRpcAcrInitWprRegion initWpr{};
	initWpr.hdr.flags    = 0U;
	initWpr.hdr.unitId   = GA10B_PMU_UNIT_ACR;
	initWpr.hdr.function = GA10B_PMU_RPC_ACR_INIT_WPR;
	initWpr.hdr.seqNumId = 1U;
	initWpr.hdr.taskId   = GA10B_PMU_RPC_TASK_ID_ACR;
	initWpr.hdr.rpcSize  = 0U; // Per `PMU_RPC_EXECUTE` (`pmu_cmd.c:830-860`), outbound PTCB rpc_size is 0.
	initWpr.wprRegionId  = 1U;
	initWpr.wprOffset    = 0U;
	rc = pmuSendPtcbCmd(mmio, superSurfaceCpu, &initWpr, 24U);
	if (rc != NNV_OK) {
		if (failSubstepOut) *failSubstepOut = 4U;
		return rc;
	}
	if (mmio.delayUs) mmio.delayUs(mmio.ctx, 2000U);
	rc = pmuWaitPtcbMsg(mmio, superSurfaceCpu, maxPolls, false, 1U, lastRpcStatusOut, diagOut);
	if (rc != NNV_OK) {
		if (failSubstepOut) *failSubstepOut = 5U;
		return rc;
	}

	Ga10bPmuRpcAcrBootstrapGrFalcons bootGr{};
	bootGr.hdr.flags    = 0U;
	bootGr.hdr.unitId   = GA10B_PMU_UNIT_ACR;
	bootGr.hdr.function = GA10B_PMU_RPC_ACR_BOOT_GR;
	bootGr.hdr.seqNumId = 2U;
	bootGr.hdr.taskId   = GA10B_PMU_RPC_TASK_ID_ACR;
	bootGr.hdr.rpcSize  = 0U; // Per `PMU_RPC_EXECUTE` (`pmu_cmd.c:830-860`), outbound PTCB rpc_size is 0.
	bootGr.falconIdMask = (1U << GA10B_FALCON_ID_FECS) | (1U << GA10B_FALCON_ID_GPCCS);
	bootGr.flags        = 0U;
	rc = pmuSendPtcbCmd(mmio, superSurfaceCpu, &bootGr, 36U);
	if (rc != NNV_OK) {
		if (failSubstepOut) *failSubstepOut = 6U;
		return rc;
	}
	if (mmio.delayUs) mmio.delayUs(mmio.ctx, 5000U);
	rc = pmuWaitPtcbMsg(mmio, superSurfaceCpu, maxPolls, false, 2U, lastRpcStatusOut, diagOut);
	if (rc != NNV_OK && failSubstepOut) {
		*failSubstepOut = 7U;
	}
	return rc;
}

int HalGa10b::initFbHw(
	const NvidiaMmioOps &mmio,
	uint64_t sysmemFlushPhys,
	uint64_t mmuDebugWrPhys,
	uint64_t mmuDebugRdPhys) const {
	if (!mmio.write32 || sysmemFlushPhys == 0ULL || mmuDebugWrPhys == 0ULL || mmuDebugRdPhys == 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	if ((sysmemFlushPhys >> 40U) != 0ULL || (mmuDebugWrPhys >> 40U) != 0ULL || (mmuDebugRdPhys >> 40U) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	// Match `gm20b_fb_init_hw` (`fb_gm20b_fusa.c:23-53`, `fb_ga10b_fusa.c:149`); do NOT write LTC_TSTG_SET_MGMT_3.
	mmio.write32(mmio.ctx, 0U, GA10B_FB_NISO_FLUSH_SYSMEM_ADDR, static_cast<uint32_t>(sysmemFlushPhys >> 8U));
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_DEBUG_WR,
	             0x2U | ((static_cast<uint32_t>(mmuDebugWrPhys >> 12U) & 0x0FFFFFFFU) << 4U));
	mmio.write32(mmio.ctx, 0U, GA10B_FB_MMU_DEBUG_RD,
	             0x2U | ((static_cast<uint32_t>(mmuDebugRdPhys >> 12U) & 0x0FFFFFFFU) << 4U));
	(void)flushFb(mmio);
	(void)flushFb(mmio);
	return NNV_OK;
}

int HalGa10b::postAcrLtcAndFlushInit(const NvidiaMmioOps &mmio, uint64_t sysmemFlushPhys) const {
	// Boot #14 regressed Stage 1 LCE2 when writing LTC_TSTG_SET_MGMT_3 / FB_NISO_FLUSH_SYSMEM_ADDR.
	// Keep read-only no-op until GR0 is green.
	(void)sysmemFlushPhys;
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	return NNV_OK;
}

int HalGa10b::prepareGrPreAcr(
	const NvidiaMmioOps &mmio,
	const Ga10bNetlistRegions &net) const {
	if (!mmio.read32 || !mmio.write32) {
		return NNV_ERR_INVALID_ARG;
	}
	// Match `gr.c:751` -> load GR SLCG/BLCG `.prod` tables before `gr_intr_en` / `gr_gpfifo_ctl`.
	(void)loadGrClockGatingProd(mmio);
	// Boot #13 sequence (`gr_init_prepare_hw_impl` before ACR); avoid GR_INTR_NOTIFY_CTRL write.
	mmio.write32(mmio.ctx, 0U, GA10B_GR_INTR_EN, 0x007901D3U);
	uint32_t gpCtl = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPFIFO_CTL);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPFIFO_CTL, gpCtl | 0x00010001U);

	writeNetlistAvList(mmio, net.swNonCtxLocalCompute, net.swNonCtxLocalComputeCount);
	writeNetlistAvList(mmio, net.swNonCtxLocalGfx, net.swNonCtxLocalGfxCount);
	writeNetlistAvList(mmio, net.swNonCtxGlobalCompute, net.swNonCtxGlobalComputeCount);
	writeNetlistAvList(mmio, net.swNonCtxGlobalGfx, net.swNonCtxGlobalGfxCount);

	for (uint32_t i = 0U; i < 2000U; ++i) {
		uint32_t f = mmio.read32(mmio.ctx, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_HWCFG2);
		uint32_t g = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCCS_BASE + GA10B_FALCON_HWCFG2);
		if ((((f | g) >> 12U) & 0x1U) == 0U) {
			break;
		}
		if (mmio.delayUs) mmio.delayUs(mmio.ctx, 10U);
	}
	return grWaitIdle(mmio, false);
}

int HalGa10b::startFecsAndDiscoverGrCtxSize(
	const NvidiaMmioOps &mmio,
	const Ga10bNetlistRegions &net,
	uint32_t *goldenSizeOut,
	uint32_t *zcullSizeOut,
	uint32_t *fecsMb0Out,
	bool skipPreNonCtx,
	uint32_t *preemptSizeOut) const {
	if (!mmio.read32 || !mmio.write32 || !goldenSizeOut) {
		return NNV_ERR_INVALID_ARG;
	}
	*goldenSizeOut = 0U;
	if (zcullSizeOut) *zcullSizeOut = 0U;
	if (preemptSizeOut) *preemptSizeOut = 0U;

	if (!skipPreNonCtx) {
		(void)prepareGrPreAcr(mmio, net);
	}

	// Match `gr_init_support_impl` (`common/gr/gr.c:874-937`): before starting GPCCS+FECS,
	// configure ONLY live PES mask and early SM ID numbering (SCG-balanced order).
	ScgTpcSlot scgOrder[8]{};
	uint32_t gpcTpcCounts[2]{};
	uint32_t pdTpc = 0U;
	uint32_t tpcCount = buildScgTpcOrder(mmio, caps_.numGpc, scgOrder, 8U, gpcTpcCounts, &pdTpc);
	programLivePesMask(mmio, caps_.numGpc);
	programSmIdEarly(mmio, caps_.numGpc, scgOrder, tpcCount);

	// Start GPCCS then FECS (`gr_falcon_gm20b_fusa.c:83-109`; startcpu is bit 1 = 0x2U).
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCCS_CPUCTL_ALIAS, 0x2U);
	fecsClearMailbox(mmio, 0U, 0xFFFFFFFFU);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_MAILBOX(1U), 1U);
	fecsClearMailbox(mmio, 6U, 0xFFFFFFFFU);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_CPUCTL_ALIAS, 0x2U);

	int rc = fecsWaitHandshake(mmio, fecsMb0Out);
	if (rc != NNV_OK) {
		return rc;
	}
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_CURRENT_CTX, 0U);

	// Set watchdog timeout (no wait) and discover golden/zcull image sizes (`gr_falcon_ga100.c:52`).
	(void)fecsSubmitMethod(mmio, 0x21U, 0x3FFFFFFFU, 0xFFFFFFFFU, 0U, 0U, false, nullptr);
	rc = fecsSubmitMethod(mmio, 0x10U, 0xDEADCA11U, 0xFFFFFFFFU, 0U, 0U, true, goldenSizeOut);
	if (rc != NNV_OK || *goldenSizeOut == 0U) {
		if (fecsMb0Out) *fecsMb0Out = *goldenSizeOut;
		return (rc != NNV_OK) ? rc : NNV_ERR_HW_FAULT;
	}
	if (zcullSizeOut) {
		(void)fecsSubmitMethod(mmio, 0x16U, 0xDEADCA11U, 0xFFFFFFFFU, 0U, 0U, true, zcullSizeOut);
	}
	if (preemptSizeOut) {
		(void)fecsSubmitMethod(mmio, GA10B_GR_FECS_METHOD_DISCOVER_PREEMPTION_IMAGE_SIZE,
		                       0xDEADCA11U, 0xFFFFFFFFU, 0U, 0U, true, preemptSizeOut);
	}
	return setupGrHwPostFecs(mmio, caps_.numGpc, activeLtcs_, scgOrder, tpcCount, gpcTpcCounts, pdTpc);
}

int HalGa10b::buildAndSaveGoldenGrCtx(
	const NvidiaMmioOps &mmio,
	const Ga10bNetlistRegions &net,
	const Ga10bGrGlobalCtx &gctx,
	uint32_t *fecsMb0Out) const {
	if (!mmio.read32 || !mmio.write32 || gctx.goldenRaminPhys == 0ULL || gctx.goldenGrCtxVa == 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	// 1. Force FE power on, pulse context reset, release force on (`obj_ctx.c:621-631`).
	int rc = fePwrModeForceOn(mmio, true);
	if (rc != NNV_OK) return rc;

	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_RESET_CTL, 0x00000010U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCCS_CTXSW_RESET_CTL, 0x00000020U);
	if (mmio.delayUs) mmio.delayUs(mmio.ctx, 20U);
	(void)mmio.read32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_RESET_CTL);
	(void)mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCCS_CTXSW_RESET_CTL);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_RESET_CTL, 0x00000110U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCCS_CTXSW_RESET_CTL, 0x00000A20U); // preserve zcull_reset_disabled (0x800)
	if (mmio.delayUs) mmio.delayUs(mmio.ctx, 20U);
	(void)mmio.read32(mmio.ctx, 0U, GA10B_GR_FECS_CTXSW_RESET_CTL);
	(void)mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCCS_CTXSW_RESET_CTL);

	rc = fePwrModeForceOn(mmio, false);
	if (rc != NNV_OK) return rc;

	// 2. Bind golden RAMIN instance block (sysmem coherent = 0x20000000, valid = 0x80000000).
	uint32_t instData = static_cast<uint32_t>((gctx.goldenRaminPhys >> 12U) & 0x0FFFFFFFU) | 0xA0000000U;
	rc = fecsSubmitMethod(mmio, 0x03U, instData, 0x30U, 0x10U, 0x20U, false, fecsMb0Out);
	if (rc != NNV_OK) return rc;
	(void)grWaitIdle(mmio, false);

	// 3. Load sw_ctx_load (AIV entries: addr, index, value).
	for (uint32_t i = 0U; i < net.swCtxLoadCount; ++i) {
		Ga10bNetlistAiv aiv{};
		memcpy(&aiv, net.swCtxLoad + static_cast<size_t>(i) * sizeof(aiv), sizeof(aiv));
		mmio.write32(mmio.ctx, 0U, aiv.addr, aiv.value);
	}
	// Re-assert LTC mgmt1 (no PLC), mgmt2 (L2 bypass disabled), and mgmt3 (NVGPU_ERRATA_200601972).
	{
		uint32_t mgmt1 = mmio.read32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_1);
		mmio.write32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_1, mgmt1 & ~((1U << 7U) | (1U << 29U)));
		uint32_t mgmt2 = mmio.read32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_2);
		mmio.write32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_2, mgmt2 & ~GA10B_LTC_TSTG_SET_MGMT_2_L2_BYPASS);
		uint32_t mgmt3 = mmio.read32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_3);
		mmio.write32(mmio.ctx, 0U, GA10B_LTC_TSTG_SET_MGMT_3, mgmt3 | (1U << 23U) | (1U << 21U));
	}
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_SMS_HWW_GLOBAL_ESR, 0xFFFFFFFFU);
	// Match `gv11b_gr_init_preemption_state` (`obj_ctx.c:684`): gfxp_wfi_timeout_unit_usec (clear bit 27).
	mmio.write32(mmio.ctx, 0U, GA10B_GR_DEBUG_2,
	             mmio.read32(mmio.ctx, 0U, GA10B_GR_DEBUG_2) & ~(1U << 27U));
	// Match `nvgpu_cg_blcg_gr_load_enable` (`obj_ctx.c:690`).
	(void)loadGrClockGatingProd(mmio);
	// Re-program GPC/MMU/ROP/ZBC/CWD/L1TAG registers wiped by `CTXSW_RESET_CTL` + `sw_ctx_load`.
	uint32_t numGpcs = caps_.numGpc;
	ScgTpcSlot postRstOrder[8]{};
	uint32_t postRstGpcTpcCounts[2]{};
	uint32_t postRstPdTpc = 0U;
	uint32_t postRstTpcCount = buildScgTpcOrder(mmio, numGpcs, postRstOrder, 8U, postRstGpcTpcCounts, &postRstPdTpc);
	programLivePesMask(mmio, numGpcs);
	(void)setupGrHwPostFecs(mmio, numGpcs, activeLtcs_, postRstOrder, postRstTpcCount, postRstGpcTpcCounts, postRstPdTpc);
	(void)grWaitIdle(mmio, false);

	// 4. Disable fe_go_idle timeouts and commit global ctx buffers (`obj_ctx.c:707-715`).
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FE_GO_IDLE_TIMEOUT, 0U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FE_COMPUTE_GO_IDLE_TIMEOUT, 0U);

	uint32_t ppAddr = static_cast<uint32_t>(gctx.pagepoolVa >> 8U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SCC_PAGEPOOL_BASE, ppAddr);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SCC_PAGEPOOL, 0x80000000U); // hwmax = 0 | valid
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_GCC_PAGEPOOL_BASE, ppAddr);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_GCC_PAGEPOOL, 0U);

	uint32_t cbAddr = static_cast<uint32_t>(gctx.circularVa >> 8U);
	uint32_t cbDiv256 = gctx.circularSize / 256U;
	uint32_t stateLim = (gctx.circularSize / 32U);
	if (stateLim > 0x480U) stateLim = 0x480U;
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SCC_BUNDLE_CB_BASE, cbAddr);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SCC_BUNDLE_CB_SIZE, (cbDiv256 & 0x7FFU) | 0x80000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_SWDX_BUNDLE_CB_BASE, cbAddr);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_SWDX_BUNDLE_CB_SIZE, (cbDiv256 & 0x7FFU) | 0x80000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_PD_AB_DIST_CFG2, (stateLim << 16U) | 0x480U);

	uint32_t attrAddr = static_cast<uint32_t>(gctx.attribVa >> 12U);
	uint32_t attrAddr28 = attrAddr & 0x0FFFFFFFU;
	uint32_t attrDiv128 = (gctx.attribSize / 128U) & 0x1FFFFFU;
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_SETUP_ATTRIB_CB_BASE, attrAddr28 | 0x80000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_PE_PIN_CB_GLOBAL_BASE, attrAddr28 | 0x10000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_MPC_VTG_CB_GLOBAL_BASE, attrAddr28 | 0x10000000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_TEX_RM_CB_0, attrAddr);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_TEX_RM_CB_1, attrDiv128 | 0x80000000U);

	uint32_t totalTpcs = 0U;
	uint32_t pesTpcCount[2][2] = {{2U, 2U}, {2U, 2U}};
	for (uint32_t g = 0U; g < numGpcs && g < 2U; ++g) {
		uint32_t gpcOff = g * GA10B_GR_GPC_STRIDE;
		uint32_t gpcTpcs = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_FS_GPC + gpcOff) & 0x1FU;
		if (gpcTpcs == 0U || gpcTpcs > 4U) gpcTpcs = 4U;
		uint32_t m0 = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_GPM_PD_PES_TPC_ID_MASK(0U) + gpcOff) & 0xFFU;
		uint32_t m1 = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_GPM_PD_PES_TPC_ID_MASK(1U) + gpcOff) & 0xFFU;
		if ((m0 | m1) != 0U) {
			pesTpcCount[g][0] = popcountU32(m0);
			pesTpcCount[g][1] = popcountU32(m1);
		}
		totalTpcs += gpcTpcs;
	}
	if (totalTpcs == 0U) totalTpcs = 8U;

	constexpr uint32_t kBetaDef = 0x800U;
	constexpr uint32_t kAlphaDef = 0x800U;
	mmio.write32(mmio.ctx, 0U, GA10B_GR_DS_TGA_CONSTRAINT_BETA, kBetaDef);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_DS_TGA_CONSTRAINT_ALPHA, kAlphaDef);
	uint32_t maxOut = (kAlphaDef * 32U) / 128U;
	mmio.write32(mmio.ctx, 0U, GA10B_GR_PD_AB_DIST_CFG1, (maxOut << 16U) | 0xFFFFU);

	uint32_t alphaOff = 0U;
	uint32_t attribOff = totalTpcs * kAlphaDef;
	for (uint32_t g = 0U; g < numGpcs && g < 2U; ++g) {
		for (uint32_t p = 0U; p < 2U; ++p) {
			uint32_t cnt = pesTpcCount[g][p];
			uint32_t base = g * GA10B_GR_GPC_STRIDE + p * GA10B_GR_PPC_IN_GPC_STRIDE;
			uint32_t szB = kBetaDef * cnt;
			uint32_t szA = kAlphaDef * cnt;
			mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_PPC0_CBM_BETA_CB_SIZE + base, szB);
			mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_PPC0_CBM_BETA_CB_OFFSET + base, attribOff);
			mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_PPC0_CBM_BETA_STEADY_CB_SIZE + base, szB);
			attribOff += szB;
			mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_PPC0_CBM_ALPHA_CB_SIZE + base, szA);
			mmio.write32(mmio.ctx, 0U, GA10B_GR_GPC0_PPC0_CBM_ALPHA_CB_OFFSET + base, alphaOff);
			alphaOff += szA;
			mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_SWDX_TC_BETA_CB_SIZE(g * 2U + p), szB);
		}
	}

	uint32_t rtvAddr = static_cast<uint32_t>(gctx.rtvVa >> 8U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SCC_RM_RTV_CB_BASE, rtvAddr);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SCC_RM_RTV_CB_SIZE, 0x800U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_GCC_RM_RTV_CB_BASE, rtvAddr);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_SCC_RM_GFXP_RESERVE, 0U);

	// 5. Program full `nvgpu_gr_fs_state_init` topology (`fs_state.c:36-135`, `obj_ctx.c:729`)
	// after global CB buffers so GOLDEN_IMAGE_SAVE captures true Orin 2-GPC/8-TPC/2-LTC routing.
	ScgTpcSlot scgOrder[8]{};
	uint32_t gpcTpcCounts[2]{};
	uint32_t pdTpc = 0U;
	uint32_t tpcCount = buildScgTpcOrder(mmio, numGpcs, scgOrder, 8U, gpcTpcCounts, &pdTpc);
	programSmIdEarly(mmio, numGpcs, scgOrder, tpcCount);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_PD_NUM_TPC_PER_GPC(0U), pdTpc);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_DS_NUM_TPC_PER_GPC(0U), pdTpc);
	programRopMapping(mmio, numGpcs, gpcTpcCounts, tpcCount);
	for (uint32_t i = 0U; i < 8U; ++i) {
		mmio.write32(mmio.ctx, 0U, GA10B_GR_PD_DIST_SKIP_TABLE(i), 0U);
	}
	programCwdTopology(mmio, numGpcs, scgOrder, tpcCount, true);

	// 6. Global timeslice & GA10B fs_state (`gr_init_ga10b_fusa.c:259-329`).
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_PE_VAF,
	             mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_PE_VAF) | 0x10U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_PES_VSC_VPC,
	             mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_PES_VSC_VPC) | 0x4U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_PD_AB_DIST_CFG0,
	             mmio.read32(mmio.ctx, 0U, GA10B_GR_PD_AB_DIST_CFG0) | 0x80000000U);

	uint32_t texio = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_SM_TEXIO_CTRL);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_SM_TEXIO_CTRL, (texio & ~(0x7U << 8U)) | 0x100U);
	uint32_t disp = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_SM_DISP_CTRL);
	if (disp == 0U) {
		disp = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_TPC0_SM_DISP_CTRL);
	}
	// Clear bit 3 for FP helper invocation loads (matches Mesa nvk_cmd_draw.c:193).
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_SM_DISP_CTRL, (disp & ~((0x3U << 11U) | (1U << 3U))) | 0x1000U);
	// Match `gv11b_gr_init_set_default_gfx_regs` (`gr_init_gv11b_fusa.c:937-979`, `hal_ga10b.c:688`).
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_SETUP_DEBUG,
	             mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_SETUP_DEBUG) | 0x1U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_TEX_LOD_DBG,
	             mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_TEX_LOD_DBG) | 0x2U);
	// Suppress OOR_ADDR(14), MISALIGNED_ADDR(15), INVALID_CONST_ADDR_LDC(18), TEX_FORMAT(24).
	// Read unicast register because broadcast 0x00419ea8 may return 0 on GA10B.
	uint32_t esrMask = mmio.read32(mmio.ctx, 0U, GA10B_GR_GPC0_TPC0_SM0_HWW_WARP_ESR_REPORT_MASK);
	if (esrMask == 0U) {
		esrMask = 0x0067FEFFU;
	}
	constexpr uint32_t kSuppressMask = (1U << 14U) | (1U << 15U) | (1U << 18U) | (1U << 24U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_SMS_HWW_WARP_ESR_REPORT_MASK, esrMask & ~kSuppressMask);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_DEBUG_0, mmio.read32(mmio.ctx, 0U, GA10B_GR_DEBUG_0) | 0x800U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_MPC_PIX_DEBUG,
	             mmio.read32(mmio.ctx, 0U, GA10B_GR_GPCS_TPCS_MPC_PIX_DEBUG) & ~(1U << 13U));

	rc = grWaitIdle(mmio, false);
	if (rc != NNV_OK) return rc;

	// 7. Load SW bundles (`obj_ctx.c:569-600`).
	uint32_t dbg2 = mmio.read32(mmio.ctx, 0U, GA10B_GR_DEBUG_2);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_DEBUG_2, dbg2 & ~0x60000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_CONFIG, 0x80000000U);

	uint32_t lastData = 0U;
	for (uint32_t i = 0U; i < net.swBundleInitCount; ++i) {
		Ga10bNetlistAv av{};
		memcpy(&av, net.swBundleInit + static_cast<size_t>(i) * sizeof(av), sizeof(av));
		if (i == 0U || av.value != lastData) {
			mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_DATA, av.value);
			lastData = av.value;
		}
		mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_ADDRESS, av.addr);
		rc = grWaitIdle(mmio, (av.addr & 0xFFFFU) != GA10B_GR_GO_IDLE_BUNDLE);
		if (rc != NNV_OK) {
			mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_CONFIG, 0U);
			return rc;
		}
	}

	lastData = 0U;
	for (uint32_t i = 0U; i < net.swVeidBundleInitCount; ++i) {
		Ga10bNetlistAv av{};
		memcpy(&av, net.swVeidBundleInit + static_cast<size_t>(i) * sizeof(av), sizeof(av));
		if (i == 0U || av.value != lastData) {
			mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_DATA, av.value);
			lastData = av.value;
		}
		if ((av.addr & 0xFFFFU) == GA10B_GR_GO_IDLE_BUNDLE) {
			mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_ADDRESS, av.addr);
			rc = grWaitIdle(mmio, false);
			if (rc != NNV_OK) {
				mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_CONFIG, 0U);
				return rc;
			}
		} else {
			for (uint32_t veid = 0U; veid < 64U; ++veid) {
				mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_ADDRESS, av.addr | ((veid & 0x3FU) << 20U));
				rc = grWaitIdle(mmio, true);
				if (rc != NNV_OK) {
					mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_CONFIG, 0U);
					return rc;
				}
			}
		}
	}

	uint32_t lastLo = 0U, lastHi = 0U;
	for (uint32_t i = 0U; i < net.swBundle64InitCount; ++i) {
		Ga10bNetlistAv64 av64{};
		memcpy(&av64, net.swBundle64Init + static_cast<size_t>(i) * sizeof(av64), sizeof(av64));
		if (i == 0U || av64.valueLo != lastLo || av64.valueHi != lastHi) {
			mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_DATA, av64.valueLo);
			mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_DATA_HI, av64.valueHi);
			lastLo = av64.valueLo;
			lastHi = av64.valueHi;
		}
		mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_ADDRESS, av64.addr);
		rc = grWaitIdle(mmio, (av64.addr & 0xFFFFU) != GA10B_GR_GO_IDLE_BUNDLE);
		if (rc != NNV_OK) {
			mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_CONFIG, 0U);
			return rc;
		}
	}

	mmio.write32(mmio.ctx, 0U, GA10B_GR_PIPE_BUNDLE_CONFIG, 0U);
	rc = grWaitIdle(mmio, false);
	if (rc != NNV_OK) return rc;

	mmio.write32(mmio.ctx, 0U, GA10B_GR_DEBUG_2, dbg2 | 0x60000U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FE_GO_IDLE_TIMEOUT, 0x1800U);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FE_COMPUTE_GO_IDLE_TIMEOUT, 0x40U);

	// 8. Load sw_method_init into MME shadow RAM (`gr_init_gm20b_fusa.c:357-397`).
	lastData = 0U;
	for (uint32_t i = 0U; i < net.swMethodInitCount; ++i) {
		Ga10bNetlistAv av{};
		memcpy(&av, net.swMethodInit + static_cast<size_t>(i) * sizeof(av), sizeof(av));
		if (i == 0U || av.value != lastData) {
			mmio.write32(mmio.ctx, 0U, GA10B_GR_MME_SHADOW_RAM_DATA, av.value);
			lastData = av.value;
		}
		mmio.write32(mmio.ctx, 0U, GA10B_GR_MME_SHADOW_RAM_INDEX, 0x80000000U | av.addr);
	}
	rc = grWaitIdle(mmio, false);
	if (rc != NNV_OK) return rc;

	// 9. Save golden context image (`obj_ctx.c:796-801`) and invalidate current_ctx.
	rc = fecsSubmitMethod(mmio, 0x09U, instData, 0x3U, 0x1U, 0x2U, false, fecsMb0Out);
	mmio.write32(mmio.ctx, 0U, GA10B_GR_FECS_CURRENT_CTX, 0U);
	return rc;
}

int HalGa10b::build3dSem64Pushbuf(
	uint32_t *outWords,
	size_t maxWords,
	uint64_t semVa,
	uint64_t semValue,
	uint32_t *wordsOut) {
	if (!outWords || !wordsOut || (semVa & 7ULL) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	constexpr size_t kNeeded = 14U;
	if (maxWords < kNeeded) {
		return NNV_ERR_NO_MEMORY;
	}
	// OPERATION=RELEASE(0), PIPELINE_LOCATION=ALL(0xF<<2), AWAKEN=0 (no GR_INTR.SEMAPHORE stall), ONE_WORD(1<<13).
	constexpr uint32_t kExecRelease1W = (0xFU << 2U) | (1U << 13U);
	size_t n = 0U;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, GA10B_3D_SET_OBJECT, 1U);
	outWords[n++] = 0xC797U;

	uint64_t hiAddr = semVa + 4ULL;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, GA10B_3D_SET_REPORT_SEM_PAYLOAD_LO, 5U);
	outWords[n++] = static_cast<uint32_t>(semValue >> 32U);
	outWords[n++] = 0U;
	outWords[n++] = static_cast<uint32_t>(hiAddr);
	outWords[n++] = static_cast<uint32_t>(hiAddr >> 32U);
	outWords[n++] = kExecRelease1W;

	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, GA10B_3D_SET_REPORT_SEM_PAYLOAD_LO, 5U);
	outWords[n++] = static_cast<uint32_t>(semValue);
	outWords[n++] = 0U;
	outWords[n++] = static_cast<uint32_t>(semVa);
	outWords[n++] = static_cast<uint32_t>(semVa >> 32U);
	outWords[n++] = kExecRelease1W;

	*wordsOut = static_cast<uint32_t>(n);
	return NNV_OK;
}

int HalGa10b::build3dClearAndSem64Pushbuf(
	uint32_t *outWords,
	size_t maxWords,
	uint64_t rtVa,
	uint32_t pitchBytes,
	uint32_t width,
	uint32_t height,
	const uint32_t clearRgbaBits[4],
	uint64_t semVa,
	uint64_t semValue,
	uint32_t *wordsOut) {
	if (!outWords || !wordsOut || !clearRgbaBits || width == 0U || height == 0U ||
	    pitchBytes == 0U || rtVa == 0ULL || (semVa & 7ULL) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	constexpr size_t kNeeded = 104U;
	if (maxWords < kNeeded) {
		return NNV_ERR_NO_MEMORY;
	}
	constexpr uint32_t kExecRelease1W = (0xFU << 2U) | (1U << 13U);
	size_t n = 0U;
	auto emit1 = [&](uint32_t mthd, uint32_t val) {
		outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, mthd, 1U);
		outWords[n++] = val;
	};

	emit1(GA10B_3D_SET_OBJECT, 0xC797U);
	emit1(0x0310U, 0x0807U); // NVC797_SET_SPA_VERSION = 8.7
	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, 0x19e0U, 8U); // SET_COLOR_COMPRESSION(0..7) = 0
	for (uint32_t i = 0U; i < 8U; ++i) {
		outWords[n++] = 0U;
	}
	emit1(0x19ccU, 0U); // SET_Z_COMPRESSION = FALSE
	for (uint32_t rt = 1U; rt < 8U; ++rt) {
		emit1(0x0810U + rt * 64U, 0U); // SET_COLOR_TARGET_FORMAT(1..7) = DISABLED
	}
	// SET_L2_CACHE_CONTROL_FOR_ROP_* = POLICY_EVICT_NORMAL (1 << 4 = 0x10)
	emit1(0x0218U, 0x10U);
	emit1(0x10fcU, 0x10U);
	emit1(0x1290U, 0x10U);
	emit1(0x12d8U, 0x10U);
	emit1(0x12dcU, 0x10U);
	emit1(0x0facU, 1U);      // SET_CT_MRT_ENABLE = TRUE
	emit1(0x0f90U, 1U);      // SET_SINGLE_CT_WRITE_CONTROL = TRUE

	// SET_COLOR_TARGET_A..LAYER(0): pitch-linear BGRA8 (0xCF), MEMORY_LAYOUT_PITCH (1<<12)
	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, 0x0800U, 9U);
	outWords[n++] = static_cast<uint32_t>(rtVa >> 32U);
	outWords[n++] = static_cast<uint32_t>(rtVa);
	outWords[n++] = pitchBytes;
	outWords[n++] = height;
	outWords[n++] = 0xCFU;
	outWords[n++] = (1U << 12U);
	outWords[n++] = 1U;
	outWords[n++] = 0U;
	outWords[n++] = 0U;

	emit1(0x121cU, 1U);      // NVC797_SET_CT_SELECT = 1
	emit1(0x1a00U, 0x1111U); // NVC797_SET_CT_WRITE(0) = R|G|B|A
	emit1(0x1538U, 0U);      // NVC797_SET_ZT_SELECT = 0
	emit1(0x0ff4U, width << 16U);  // NVC797_SET_SURFACE_CLIP_HORIZONTAL
	emit1(0x0ff8U, height << 16U); // NVC797_SET_SURFACE_CLIP_VERTICAL
	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, 0x0e00U, 3U); // NVC797_SET_SCISSOR_ENABLE/H/V(0)
	outWords[n++] = 1U;
	outWords[n++] = width << 16U;
	outWords[n++] = height << 16U;

	emit1(0x194cU, 0U);      // SET_WINDOW_CLIP_ENABLE = FALSE
	emit1(0x1944U, 1U);      // SET_RENDER_ENABLE_OVERRIDE = ALWAYS_RENDER
	emit1(0x10f8U, 1U << 4U); // SET_CLEAR_SURFACE_CONTROL = USE_CLEAR_RECT_TRUE
	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, 0x0d6cU, 2U); // SET_CLEAR_RECT_H/V
	outWords[n++] = width << 16U;
	outWords[n++] = height << 16U;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, 0x0d80U, 4U); // NVC797_SET_COLOR_CLEAR_VALUE(0..3)
	outWords[n++] = clearRgbaBits[0];
	outWords[n++] = clearRgbaBits[1];
	outWords[n++] = clearRgbaBits[2];
	outWords[n++] = clearRgbaBits[3];
	emit1(0x19d0U, 0x3CU);   // CLEAR_SURFACE = R|G|B|A
	emit1(0x1944U, 0U);      // SET_RENDER_ENABLE_OVERRIDE = USE_RENDER_ENABLE

	uint64_t hiAddr = semVa + 4ULL;
	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, GA10B_3D_SET_REPORT_SEM_PAYLOAD_LO, 5U);
	outWords[n++] = static_cast<uint32_t>(semValue >> 32U);
	outWords[n++] = 0U;
	outWords[n++] = static_cast<uint32_t>(hiAddr);
	outWords[n++] = static_cast<uint32_t>(hiAddr >> 32U);
	outWords[n++] = kExecRelease1W;

	outWords[n++] = pbHdrInc(GA10B_SUBCH_3D, GA10B_3D_SET_REPORT_SEM_PAYLOAD_LO, 5U);
	outWords[n++] = static_cast<uint32_t>(semValue);
	outWords[n++] = 0U;
	outWords[n++] = static_cast<uint32_t>(semVa);
	outWords[n++] = static_cast<uint32_t>(semVa >> 32U);
	outWords[n++] = kExecRelease1W;

	*wordsOut = static_cast<uint32_t>(n);
	return NNV_OK;
}

} // namespace unixnu::nv
