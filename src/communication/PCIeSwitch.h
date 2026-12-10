#ifndef PCIESWITCH_H
#define PCIESWITCH_H

#include<vector>
#include "PCIeMessage.h"
#include "PCIeLink.h"
#include "PCIeNode.h"

namespace Communication_Components
{
	class PCIeLink;
	class PCIeSwitch
	{
	public:
		PCIeSwitch(PCIeLink* pcieLink, std::vector<PCIeNode*> pcieNodes, unsigned int connectedNodeCount = 1);
		void DeliverToDevice(PCIeMessage*);
		void DeliverToHost(PCIeMessage*);
		void AttachPcieNodes(std::vector<PCIeNode*> pcieNodes) { this->pcieNodes_ = pcieNodes; }
		
	private:
		PCIeLink* pcieLink_;
		std::vector<PCIeNode*> pcieNodes_;
	};
}
#endif //!PCIESWITCH_H
