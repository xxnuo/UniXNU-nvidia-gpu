// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOAccelerator / AGXAccelerator personality bridge for UniXNU-nvidia-gpu.
// Guarded so core C++ modules also build cleanly on Linux host under ASan/UBSan.

#ifndef UNIXNU_NVIDIA_ACCELERATOR_H
#define UNIXNU_NVIDIA_ACCELERATOR_H

#include "../hal/NvidiaHal.h"
#include "NvidiaChannel.h"
#include "NvidiaClient.h"
#include "NvidiaGmmu.h"
#include "NvidiaMemory.h"

namespace unixnu::nv {

class NvidiaAcceleratorCore {
public:
	bool attach(
		NvidiaHal *hal,
		const NvidiaMmioOps &mmio,
		const GmmuPageAllocator &ptAlloc,
		const NvidiaBoBackingOps &boOps);
	void detach();

	NvidiaClient &client() { return client_; }
	NvidiaChannelManager &channels() { return channels_; }
	NvidiaMemoryManager &memory() { return memory_; }
	NvidiaGmmu &gmmu() { return gmmu_; }
	const NvidiaHal *hal() const { return hal_; }
	bool isAttached() const { return attached_; }

private:
	NvidiaHal *hal_ = nullptr;
	NvidiaGmmu gmmu_{};
	NvidiaMemoryManager memory_{};
	NvidiaChannelManager channels_{};
	NvidiaClient client_{};
	bool attached_ = false;
};

} // namespace unixnu::nv

#if defined(__APPLE__) && defined(KERNEL)
#include <IOKit/IOService.h>

class AGXAccelerator final : public IOService {
	OSDeclareDefaultStructors(AGXAccelerator)
public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
private:
	unixnu::nv::NvidiaAcceleratorCore core_{};
};
#endif

#endif /* UNIXNU_NVIDIA_ACCELERATOR_H */
