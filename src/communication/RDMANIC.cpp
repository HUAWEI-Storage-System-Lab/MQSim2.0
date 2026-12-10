#include "RDMANIC.h"
#include "RDMANetwork.h"

namespace Communication_Components
{
	RDMANIC::RDMANIC(const sim_object_id_type& id, RDMANetwork* network)
		: MQSimEngine::SimObject(id), network(network), target_nic(nullptr), pcie_switch(nullptr)
	{
		if (network) {
			network->RegisterNIC(this);
		}
	}

	void RDMANIC::StartSimulation() {}

	void RDMANIC::ValidateSimulationConfig() 
	{
		if (this->network == nullptr)
		{
			throw std::logic_error("The RDMA NIC " + ID() + " couldn't submit its message over the network");
		}
		if (this->target_nic == nullptr)
		{
			throw std::logic_error("The RDMA NIC " + ID() + " has no target to send message. Dropping the message!");
		}
	}

	void RDMANIC::ExecuteSimulatorEvent(MQSimEngine::SimEvent*) {}

	void RDMANIC::ConsumePcieMessage(PCIeMessage* msg)
	{
		// Message received from local host via PCIe switch, send over RDMA to target
		network->SendMessage(this, target_nic, msg);
	}

	void RDMANIC::ReceiveMessage(PCIeMessage* msg)
	{
		// Message arrived from RDMA network. Notify the local component.
		if (pcie_switch) {
			pcie_switch->DeliverToHost(msg);
		} 
		else if(connected_message_received_handlers.size() > 0) {
			for (auto& pair : connected_message_received_handlers) {
				pair.second(pair.first, msg);
			}
		}
		else
		{
			PRINT_ERROR("The RDMA NIC " << ID() << " is not connected to any host. Dropping the recieved message!")
			delete msg;
		}
	}
}