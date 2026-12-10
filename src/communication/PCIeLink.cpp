#include "../sim/Sim_Defs.h"
#include "../sim/Engine.h"
#include "PCIeLink.h"
#include "PCIeMessage.h"

namespace Communication_Components
{
	PCIeLink::PCIeLink(const sim_object_id_type& id, PCIeRootComplex* root_complex, PCIeSwitch* pcie_switch,
		double lane_bandwidth_GBPs, int lane_count, sim_time_type propagation_delay_ns,
		int tlp_header_size, int tlp_max_payload_size, int dllp_ovehread, int ph_overhead) :
		SimObject(id), root_complex(root_complex), pcie_switch(pcie_switch),
		lane_bandwidth_GBPs(lane_bandwidth_GBPs), lane_count(lane_count),
		tlp_max_payload_size(tlp_max_payload_size),
		propagation_delay_ns(propagation_delay_ns)
	{
		packet_overhead = ph_overhead + dllp_ovehread + tlp_header_size;
	}

	void PCIeLink::SetRootComplex(PCIeRootComplex* root_complex)
	{
		this->root_complex = root_complex;
	}

	void PCIeLink::SetPcieSwitch(PCIeSwitch* pcie_switch) 
	{
		this->pcie_switch = pcie_switch;
	}

	// Traffic is serialized per direction to model shared link bandwidth: only one message
	// in flight at a time toward HOST or toward DEVICE. Additional messages are queued and
	// processed when the current transfer completes.
	void PCIeLink::Deliver(PCIeMessage* message)
	{
		switch (message->Destination) {
			case PCIe_Destination_Type::HOST://Message from SSD device to the host
				Message_buffer_toward_root_complex.push(message);
				if (Message_buffer_toward_root_complex.size() > 1) {//There are active transfers
					return;
				}
				Simulator->RegisterSimEvent(Simulator->Time() + estimateTransferTime(message), this, (void*)(intptr_t)PCIe_Destination_Type::HOST, static_cast<int>(PCIe_Link_Event_Type::SERIALIZATION_END));
				break;
			case PCIe_Destination_Type::DEVICE://Message from Host to the SSD device
				Message_buffer_toward_ssd_device.push(message);
				if (Message_buffer_toward_ssd_device.size() > 1) {
					return;
				}
				Simulator->RegisterSimEvent(Simulator->Time() + estimateTransferTime(message), this, (void*)(intptr_t)PCIe_Destination_Type::DEVICE, static_cast<int>(PCIe_Link_Event_Type::SERIALIZATION_END));
				break;
			default:
				break;
		}
	}

	void PCIeLink::StartSimulation() {}

	void PCIeLink::ValidateSimulationConfig() {}

	void PCIeLink::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		if (event->Type == static_cast<int>(PCIe_Link_Event_Type::ARRIVAL)) {
			/* A message that was in flight has reached the far end.  The link
			 * itself has been free since this message finished serializing, so
			 * nothing about the queue is touched here. */
			PCIeInFlightMessage* in_flight = (PCIeInFlightMessage*)event->Parameters;
			deliverToFarEnd(in_flight->Message, in_flight->Destination);
			delete in_flight;
			return;
		}

		PCIeMessage* message = nullptr;
		PCIe_Destination_Type destination = (PCIe_Destination_Type)(intptr_t)event->Parameters;
		switch (destination) {
			case PCIe_Destination_Type::HOST:
				message = Message_buffer_toward_root_complex.front();
				Message_buffer_toward_root_complex.pop();
				releaseFromLink(message, PCIe_Destination_Type::HOST);
				if (Message_buffer_toward_root_complex.size() > 0) {//There are active transfers
					Simulator->RegisterSimEvent(Simulator->Time() + estimateTransferTime(Message_buffer_toward_root_complex.front()),
						this, (void*)(intptr_t)PCIe_Destination_Type::HOST, static_cast<int>(PCIe_Link_Event_Type::SERIALIZATION_END));
				}
				break;
			case PCIe_Destination_Type::DEVICE:
				message = Message_buffer_toward_ssd_device.front();
				Message_buffer_toward_ssd_device.pop();
				releaseFromLink(message, PCIe_Destination_Type::DEVICE);
				if (Message_buffer_toward_ssd_device.size() > 0) {
					Simulator->RegisterSimEvent(Simulator->Time() + estimateTransferTime(Message_buffer_toward_ssd_device.front()),
						this, (void*)(intptr_t)PCIe_Destination_Type::DEVICE, static_cast<int>(PCIe_Link_Event_Type::SERIALIZATION_END));
				}
				break;
		}
	}

	void PCIeLink::deliverToFarEnd(PCIeMessage* message, PCIe_Destination_Type destination)
	{
		if (destination == PCIe_Destination_Type::HOST) {
			root_complex->ConsumePcieMessage(message);
		} else {
			pcie_switch->DeliverToDevice(message);
		}
	}

	/* Serialization of `message` has just finished.  The wire is free NOW -- the
	 * caller goes straight on to start the next transfer -- and only the message
	 * itself still has distance to cover.
	 *
	 * With no propagation delay the message is handed on directly, in the same
	 * statement position the single-event implementation handed it on, BEFORE the
	 * caller schedules the next serialization.  That ordering is not incidental:
	 * same-timestamp events are kept in a linked list in the order they are
	 * registered, so registering them in a different order can change which of
	 * two simultaneous events runs first.  Delivering here keeps a zero-delay
	 * link bit-identical to the one that had no notion of propagation at all. */
	void PCIeLink::releaseFromLink(PCIeMessage* message, PCIe_Destination_Type destination)
	{
		if (propagation_delay_ns == 0) {
			deliverToFarEnd(message, destination);
			return;
		}
		Simulator->RegisterSimEvent(Simulator->Time() + propagation_delay_ns, this,
			(void*)new PCIeInFlightMessage{ message, destination },
			static_cast<int>(PCIe_Link_Event_Type::ARRIVAL));
	}
}
