#ifndef PCIEROOTCOMPLEX_H
#define PCIEROOTCOMPLEX_H

#include<vector>
#include "../ssd/Host_Interface_Defs.h"
#include "CommunicationDefinitions.h"
#include "PCIeMessage.h"
#include "PCIeLink.h"
#include "PCIeNode.h"


namespace Communication_Components
{
	class PCIeLink;
	class IOFlowBase;
	class SATAHBA;
	class PCIeRootComplex
	{
	public:
		// use_multi_device_routing: when true, READ_COMP uses flow_id as destination_id for routing to
		// multiple devices (e.g. DPU backend STAR topology). When false, destination_id is always 0
		// (single SSD, host-to-NIC, or DEDICATED backend with one device per link).
		PCIeRootComplex(PCIeLink* pcieLink, HostInterface_Types SSD_device_type, std::vector<Communication_Components::PCIeNode*> hostNodes, bool use_multi_device_routing = false);
		
		void ConsumePcieMessage(PCIeMessage* message)//Modern processors support DDIO, where all writes to memory are going through LLC
		{
			switch (message->Type)
			{
			case PCIe_Message_Type::READ_REQ:
				readFromMemory(message->Address, (unsigned int)(intptr_t)message->Payload, message->SourceDeviceId);
				break;
			case PCIe_Message_Type::WRITE_REQ:
				writeToMemory(message);
				break;
			default:
				break;
			}
			delete message;
		}
		
		void WriteToDevice(uint64_t address, uint16_t write_value, uint16_t deviceId = 0);
		void SetHostNodes(std::vector<Communication_Components::PCIeNode*> pcieNodes);
	private:
		PCIeLink* pcieLink_;
		HostInterface_Types hostInterfaceProtocol_;
		std::vector<Communication_Components::PCIeNode*> hostNodes_;
		bool use_multi_device_routing_;
		
		void writeToMemory(PCIeMessage* messages);
		void readFromMemory(const uint64_t address, const unsigned int size, uint16_t source_device_id = 0);
	};
}

#endif //!PCIEROOTCOMPLEX_H
