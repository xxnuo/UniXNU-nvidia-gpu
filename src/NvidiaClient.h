// SPDX-License-Identifier: BSD-2-Clause-Patent
// MIG-safe IOConnect selector dispatcher for UniXNU-nvidia-gpu.

#ifndef UNIXNU_NVIDIA_CLIENT_H
#define UNIXNU_NVIDIA_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "../hal/NvidiaHal.h"
#include "NvidiaChannel.h"
#include "NvidiaMemory.h"

namespace unixnu::nv {

class NvidiaClient {
public:
	bool init(NvidiaHal *hal, NvidiaMemoryManager *mem, NvidiaChannelManager *ch);
	int dispatch(uint32_t selector, const void *inBuf, size_t inSize, void *outBuf, size_t *outSizeInOut);
	int dispatchForClient(uint32_t clientId, uint32_t selector, const void *inBuf, size_t inSize, void *outBuf, size_t *outSizeInOut);

private:
	int validateHeader(const void *inBuf, size_t inSize, uint32_t selector, size_t exactSize) const;

	NvidiaHal *hal_ = nullptr;
	NvidiaMemoryManager *mem_ = nullptr;
	NvidiaChannelManager *ch_ = nullptr;
};

} // namespace unixnu::nv

#endif /* UNIXNU_NVIDIA_CLIENT_H */
