#include "PCIeSwitch.h"

namespace Communication_Components
{
	PCIeSwitch::PCIeSwitch(PCIeLink* pcieLink, std::vector<PCIeNode*> pcieNodes, unsigned int) :
		pcieLink_(pcieLink), pcieNodes_(pcieNodes)
	{
	}

	void PCIeSwitch::DeliverToDevice(PCIeMessage* message)
	{
		if (message->DestinationId >= pcieNodes_.size())
			PRINT_ERROR("Invalid PCIe Node ID " << message->DestinationId << "! There are only " << pcieNodes_.size() << " nodes in the PCIe network.")

		pcieNodes_[message->DestinationId]->ConsumePcieMessage(message);
	}

	void PCIeSwitch::DeliverToHost(PCIeMessage* message)
	{
		pcieLink_->Deliver(message);
	}
}
