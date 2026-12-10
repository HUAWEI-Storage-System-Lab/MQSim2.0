#ifndef PCIENODE_H
#define PCIENODE_H

#include "PCIeMessage.h"

namespace Communication_Components
{
	class PCIeNode
	{
	public:
		virtual void ConsumePcieMessage(PCIeMessage* message) = 0;
		virtual void* ReadMessagePayload(uint64_t address) = 0;
	};
}
#endif //!PCIENODE_H
