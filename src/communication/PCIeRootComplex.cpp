#include "PCIeRootComplex.h"
#include <stdexcept>
#include <string>

namespace Communication_Components
{
	PCIeRootComplex::PCIeRootComplex(PCIeLink* pcieLink, HostInterface_Types hostInterfaceProtocol, std::vector<Communication_Components::PCIeNode*> hostNodes, bool use_multi_device_routing) :
		pcieLink_(pcieLink), hostInterfaceProtocol_(hostInterfaceProtocol), hostNodes_(hostNodes), use_multi_device_routing_(use_multi_device_routing) {}

	void PCIeRootComplex::writeToMemory(PCIeMessage* message)
	{
		//This is a request to write back a read request data into memory (in modern systems the write is done to LLC)
		if (message->Address >= DATA_MEMORY_REGION) {
			//nothing to do
		} else {
			uint16_t flow_id = 0;
			if (use_multi_device_routing_ && hostNodes_.size() > 1 && message->SourceDeviceId < hostNodes_.size()) {
				flow_id = message->SourceDeviceId;
			} else if (use_multi_device_routing_ && hostNodes_.size() > 1) {
				flow_id = QUEUE_ID_TO_FLOW_ID(((CompletionQueueEntry*)(message->Payload))->SQ_ID);
				if (flow_id >= hostNodes_.size()) {
					flow_id = 0;
				}
			} else if(hostInterfaceProtocol_ == HostInterface_Types::NVME) {
				flow_id = QUEUE_ID_TO_FLOW_ID(((CompletionQueueEntry*)(message->Payload))->SQ_ID);
			}
			if (flow_id >= hostNodes_.size()) {
				throw std::out_of_range(
					"PCIeRootComplex: completion identity out of range: flow "
					+ std::to_string((unsigned)flow_id) + " of " + std::to_string(hostNodes_.size())
					+ " host nodes (SourceDeviceId " + std::to_string((unsigned)message->SourceDeviceId)
					+ ", SQ_ID " + std::to_string((unsigned)((CompletionQueueEntry*)(message->Payload))->SQ_ID) + ").");
			}
			hostNodes_[flow_id]->ConsumePcieMessage(message);
		}
	}

	void PCIeRootComplex::WriteToDevice(uint64_t address, uint16_t write_value, uint16_t deviceId)
	{
		PCIeMessage* pcieMessage = new Communication_Components::PCIeMessage(Communication_Components::PCIe_Destination_Type::DEVICE, 
			deviceId,
			PCIe_Message_Type::WRITE_REQ,
			(void*)(intptr_t)write_value,
			sizeof(write_value),
			address);
		pcieLink_->Deliver(pcieMessage);
	}

	void PCIeRootComplex::readFromMemory(const uint64_t address, const unsigned int read_size, uint16_t source_device_id)
	{
		// A read completion can only be delivered back to the device that issued
		// the read, and source_device_id is that device.  destination_id indexes
		// the switch node vector, which holds one entry per device only when this
		// complex fans out to several of them (shared-root/STAR); with a dedicated
		// link per device the sole node is index 0, which is what falls through.
		// Write-data reads used to skip this test entirely and always addressed
		// device 0, so on a shared root every backend write-data completion was
		// handed to the wrong host interface.
		uint16_t destination_id = 0;
		if (use_multi_device_routing_ && hostNodes_.size() > 1 && source_device_id < hostNodes_.size()) {
			destination_id = source_device_id;
		} else if (use_multi_device_routing_ && address < DATA_MEMORY_REGION && hostInterfaceProtocol_ == HostInterface_Types::NVME) {
			destination_id = QUEUE_ID_TO_FLOW_ID(uint16_t(address >> NVME_COMP_Q_MEMORY_REGION));
		}

		PCIeMessage* newPciMessage = new Communication_Components::PCIeMessage(Communication_Components::PCIe_Destination_Type::DEVICE,
			destination_id,
			PCIe_Message_Type::READ_COMP,
			nullptr,
			0,
			address);

		//This is a request to read the data of a write request
		if (address >= DATA_MEMORY_REGION) {
			newPciMessage->PayloadSize = read_size;
			if (!hostNodes_.empty()) {
				uint16_t flow_id = 0;
				uint16_t encoded_flow_id = 0;
				if (TryDecodeNVMeWriteDataAddress(address, encoded_flow_id)
					&& encoded_flow_id < hostNodes_.size()) {
					flow_id = encoded_flow_id;
				} else if (hostNodes_.size() > 1 && address > DATA_MEMORY_REGION) {
					// Backward compatibility for callers that encode the flow directly
					// as DATA_MEMORY_REGION + flow_id.
					const uint64_t flowOffset = address - DATA_MEMORY_REGION;
					if (flowOffset < hostNodes_.size()) {
						flow_id = static_cast<uint16_t>(flowOffset);
					}
				}
				newPciMessage->Payload = hostNodes_[flow_id]->ReadMessagePayload(address);
			} else {
				newPciMessage->Payload = nullptr;//No need to transfer data in the standalone mode of MQSim
			}
		} else {
			uint16_t flow_id = 0;
			if (use_multi_device_routing_ && hostNodes_.size() > 1 && source_device_id < hostNodes_.size()) {
				flow_id = source_device_id;
			} else if (hostInterfaceProtocol_ == HostInterface_Types::NVME) {
				flow_id = QUEUE_ID_TO_FLOW_ID(uint16_t(address >> NVME_COMP_Q_MEMORY_REGION));
			}
			newPciMessage->Payload = hostNodes_[flow_id]->ReadMessagePayload(address);
			newPciMessage->PayloadSize = sizeof(SubmissionQueueEntry);
		}

		pcieLink_->Deliver(newPciMessage);
	}
	
	void PCIeRootComplex::SetHostNodes(std::vector<Communication_Components::PCIeNode*> hostNodes)
	{
		this->hostNodes_ = hostNodes;
	}
}
