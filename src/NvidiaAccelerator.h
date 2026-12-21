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
	const char *lastFailStep() const { return lastFailStep_; }
	int lastFailRc() const { return lastFailRc_; }

private:
	NvidiaHal *hal_ = nullptr;
	NvidiaGmmu gmmu_{};
	NvidiaMemoryManager memory_{};
	NvidiaChannelManager channels_{};
	NvidiaClient client_{};
	bool attached_ = false;
	const char *lastFailStep_ = "none";
	int lastFailRc_ = 0;
};

} // namespace unixnu::nv

#if defined(__APPLE__) && defined(KERNEL)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

class AGXAccelerator final : public IOService {
	OSDeclareDefaultStructors(AGXAccelerator)
public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
	void attachExternalCore(unixnu::nv::NvidiaAcceleratorCore *core);
	unixnu::nv::NvidiaAcceleratorCore *activeCore();
private:
	unixnu::nv::NvidiaAcceleratorCore core_{};
	unixnu::nv::NvidiaAcceleratorCore *externalCore_ = nullptr;
};

class AGXDeviceUserClient final : public IOUserClient {
	OSDeclareDefaultStructors(AGXDeviceUserClient)
public:
	bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn clientClose(void) override;
	IOReturn externalMethod(
		uint32_t selector,
		IOExternalMethodArguments *args,
		IOExternalMethodDispatch *dispatch,
		OSObject *target,
		void *reference) override;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
private:
	AGXAccelerator *owner_ = nullptr;
};
#endif

#endif /* UNIXNU_NVIDIA_ACCELERATOR_H */
