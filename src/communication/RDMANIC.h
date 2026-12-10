#ifndef RDMA_NIC_H
#define RDMA_NIC_H

#include "../sim/SimObject.h"
#include "../sim/SimEvent.h"
#include "PCIeMessage.h"
#include "PCIeSwitch.h"
#include "PCIeNode.h"

namespace Communication_Components
{
	class RDMANetwork;

	class RDMANIC : public MQSimEngine::SimObject, public PCIeNode
	{
	public:
		RDMANIC(const sim_object_id_type& id, RDMANetwork* network);
		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override;

		void ConsumePcieMessage(PCIeMessage* msg) override;
		void* ReadMessagePayload(uint64_t) override { return nullptr; }  // Device-side; not used when receiving messages

		void ReceiveMessage(PCIeMessage* msg);

		void SetTargetNIC(RDMANIC* target) { target_nic = target; }
		void AttachToPcieSwitch(PCIeSwitch* pcie_switch) { this->pcie_switch = pcie_switch; }

		typedef void(*PcieMessageReceivedHandlerType)(void* context, PCIeMessage*);
		void ConnectToMessageReceivedSignal(PcieMessageReceivedHandlerType function, void* context)
		{
			connected_message_received_handlers.push_back({ context, function });
		}

	private:
		RDMANetwork* network;
		RDMANIC* target_nic;
		PCIeSwitch* pcie_switch;
		std::vector<std::pair<void*, PcieMessageReceivedHandlerType>> connected_message_received_handlers;
	};
}

#endif // !RDMA_NIC_H