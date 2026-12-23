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
	void invalidateTlbIfDirty();
	void flushGpuL2(bool invalidate);
	bool isAttached() const { return attached_; }
	const char *lastFailStep() const { return lastFailStep_; }
	int lastFailRc() const { return lastFailRc_; }

private:
	NvidiaHal *hal_ = nullptr;
	NvidiaMmioOps mmio_{};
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
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

class IOAccelerator : public IOService {
	OSDeclareAbstractStructors(IOAccelerator)
};
static_assert(sizeof(IOService) == 136 && sizeof(IOAccelerator) == 136,
              "IOAccelerator ABI size mismatch for macOS 27.3 26C5035r");

class AGXAccelerator final : public IOAccelerator {
	OSDeclareDefaultStructors(AGXAccelerator)
public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	OSObject *copyProperty(const OSSymbol *aKey) const APPLE_KEXT_OVERRIDE;
	OSObject *copyProperty(const OSString *aKey) const APPLE_KEXT_OVERRIDE;
	OSObject *copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(
		task_t owningTask,
		void *securityID,
		UInt32 type,
		OSDictionary *properties,
		IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	void attachExternalCore(unixnu::nv::NvidiaAcceleratorCore *core);
	unixnu::nv::NvidiaAcceleratorCore *activeCore();
	void lock() const;
	void unlock() const;
	bool takeDebugLogSlot();
	using TimeoutDiagHookFn = void (*)(void *ctx, uint32_t clientId);
	void setTimeoutDiagHook(TimeoutDiagHookFn fn, void *ctx);
	void maybeRunTimeoutDiag(uint32_t clientId, const char *msg);
	// GA10B L2 flush/invalidate serialized on its own lock (never under ioLock_) and coalesced:
	// a request is satisfied by any flush of the same strength that started after it arrived.
	void flushL2Coalesced(unixnu::nv::NvidiaAcceleratorCore *core, bool invalidate);
private:
	IOLock *l2Lock_ = nullptr;
	uint64_t l2AnyStartSeq_ = 0ULL;
	uint64_t l2AnyDoneSeq_ = 0ULL;
	uint64_t l2InvStartSeq_ = 0ULL;
	uint64_t l2InvDoneSeq_ = 0ULL;
	uint64_t l2Flushes_ = 0ULL;
	uint64_t l2Coalesced_ = 0ULL;
	unixnu::nv::NvidiaAcceleratorCore *externalCore_ = nullptr;
	IOLock *ioLock_ = nullptr;
	TimeoutDiagHookFn timeoutDiagFn_ = nullptr;
	void *timeoutDiagCtx_ = nullptr;
	uint32_t timeoutDiagCount_ = 0U;
	uint32_t nextClientId_ = 1U;
	uint32_t foreignOpenLogCount_ = 0U;
	uint32_t debugLogCount_ = 0U;
	bool openedLogged_ = false;
	mutable bool pluginNameLogged_ = false;
	mutable bool pluginClassLogged_ = false;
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
	void setClientIdentity(uint32_t clientId, task_t owningTask);
private:
	AGXAccelerator *owner_ = nullptr;
	task_t owningTask_ = nullptr;
	uint32_t clientId_ = 0U;
	bool firstChannelLogged_ = false;
	bool firstImportLogged_ = false;
	bool firstSubmitLogged_ = false;
};
#endif

#endif /* UNIXNU_NVIDIA_ACCELERATOR_H */
