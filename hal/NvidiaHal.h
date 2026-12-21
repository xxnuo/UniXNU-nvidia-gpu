// SPDX-License-Identifier: BSD-2-Clause-Patent
// Cross-Jetson pluggable NVIDIA GPU HAL contract (`Orin GA10B` & `Thor GB10B`).

#ifndef UNIXNU_NVIDIA_HAL_H
#define UNIXNU_NVIDIA_HAL_H

#include <stddef.h>
#include <stdint.h>

#include "../include/NativeNvidiaABI.h"

namespace unixnu::nv {

struct NvidiaMmioOps {
	void *ctx;
	uint32_t (*read32)(void *ctx, uint32_t bar, uint32_t offset);
	void (*write32)(void *ctx, uint32_t bar, uint32_t offset, uint32_t val);
	void (*delayUs)(void *ctx, uint32_t us);
};

struct NvidiaIrqInfo {
	uint32_t stall0Spi;
	uint32_t stall1Spi;
	uint32_t stall2Spi;
	uint32_t nonStallSpi;
};

struct NvidiaBarRegion {
	uint64_t physBase;
	uint64_t sizeBytes;
};

struct NvidiaFirmwareSpec {
	const char *path;
	uint32_t expectedSize;
};

struct NvidiaDmaAlloc {
	uint64_t physAddr;
	void *cpuVirt;
	size_t sizeBytes;
};

// Abstract backend implemented by HalGa10b (Tegra234 platform MMIO + BPMP + ACR)
// and HalGspRm (Thor GB10B PCIe BAR0/BAR1 + WPR2 + RISC-V FMC + r595 GSP-RM RPC).
class NvidiaHal {
public:
	virtual ~NvidiaHal() = default;

	virtual const char *name() const = 0;
	virtual const NativeNvidiaCaps &caps() const = 0;
	virtual bool isIoCoherent() const = 0;
	virtual uint32_t pageTableLevels() const = 0;

	// BAR0 (or primary GPU MMIO), BAR1 (or runlist/usermode), BAR2/aux (BPMP/SHMEM/ctrl).
	virtual uint32_t barCount() const = 0;
	virtual NvidiaBarRegion barRegion(uint32_t index) const = 0;
	virtual NvidiaIrqInfo irqInfo() const = 0;

	virtual size_t firmwareCount() const = 0;
	virtual const NvidiaFirmwareSpec *firmwareList() const = 0;

	// Hardware power-on, reset, firmware bootstrap, ring/fault setup.
	virtual int powerAndReset(const NvidiaMmioOps &mmio) = 0;
	virtual int readWprWindow(const NvidiaMmioOps &mmio, uint64_t *baseOut, uint64_t *sizeOut) = 0;
	virtual int initFaultBuffer(const NvidiaMmioOps &mmio, uint64_t faultBufPhys, uint32_t sizeBytes) = 0;
	virtual int initMemoryAndRings(const NvidiaMmioOps &mmio) = 0;
	virtual int ringDoorbell(const NvidiaMmioOps &mmio, uint32_t runlistId, uint32_t token) = 0;
	virtual uint64_t readGpuTimerNs(const NvidiaMmioOps &mmio) = 0;
	virtual void acknowledgeFault(const NvidiaMmioOps &mmio, uint32_t newGetPtr) = 0;
};

} // namespace unixnu::nv

#endif /* UNIXNU_NVIDIA_HAL_H */
