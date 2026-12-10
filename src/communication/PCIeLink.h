#ifndef PCIELINK_H
#define PCIELINK_H

#include "queue"
#include "../sim/Sim_Defs.h"
#include "../sim/SimObject.h"
#include "../sim/SimEvent.h"
#include "PCIeMessage.h"
#include "DelayParameter.h"
#include "PCIeRootComplex.h"
#include "PCIeSwitch.h"

namespace Communication_Components
{
	class PCIeSwitch;
	class PCIeRootComplex;
	/* SERIALIZATION_END fires when the link has finished putting a message on
	 * the wire: the link is free from that instant, whatever happens next.
	 * ARRIVAL fires when a message that was still in flight reaches the far end.
	 * They are the same instant when there is no propagation delay, and that
	 * case deliberately takes the original single-event path -- see
	 * ExecuteSimulatorEvent. */
	enum class PCIe_Link_Event_Type {SERIALIZATION_END, ARRIVAL};

	/* A message in flight. It has left the link's queue -- the wire is already
	 * carrying the next one -- so it is no longer reachable from either buffer
	 * and has to carry its own direction to its arrival. */
	struct PCIeInFlightMessage
	{
		PCIeMessage* Message;
		PCIe_Destination_Type Destination;
	};
	
	class PCIeLink : public MQSimEngine::SimObject
	{
	public:
		PCIeLink(const sim_object_id_type& id, PCIeRootComplex* root_complex, PCIeSwitch* pcie_switch,
			double lane_bandwidth_GBPs = 1, int lane_count = 4,
			sim_time_type propagation_delay_ns = PCIE_PROPAGATION_DELAY_DEFAULT_NS,
			int tlp_header_size = 20,//tlp header size in a 64-bit machine
			int tlp_max_payload_size = 128,
			int dllp_ovehread = 6,
			int ph_overhead = 2);
		void Deliver(PCIeMessage*);
		void StartSimulation();
		void ValidateSimulationConfig();
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*);
		void SetRootComplex(PCIeRootComplex*);
		void SetPcieSwitch(PCIeSwitch*);
	private:
		PCIeRootComplex* root_complex;
		PCIeSwitch* pcie_switch;
		double lane_bandwidth_GBPs;//GB/s
		int lane_count;
		/* tlp_header_size/dllp_ovehread/ph_overhead confirmed write-only
		 * -- every bare use inside the constructor's own body refers to the
		 * constructor parameters of the same names (which shadow these
		 * members there), feeding packet_overhead (below), the actually-used
		 * derived quantity; no other method reads the raw fields. */
		int tlp_max_payload_size;
		//sim_time_type byte_transfer_delay_per_lane;//Since the transfer delay of one byte may take lower than one nano-second, we use 8-byte metric 
		int packet_overhead;
		/* Flight time added to every message AFTER its serialization completes.
		 * Zero reproduces the original single-event behaviour exactly; see
		 * DelayParameter.h for the units and what one message is. */
		sim_time_type propagation_delay_ns;
		/* Serialization of this message has finished and the wire is free.  Hands
		 * it on, or puts it in flight when a propagation delay is configured. */
		void releaseFromLink(PCIeMessage* message, PCIe_Destination_Type destination);
		/* The far end of each direction. The only two places a PCIe message is
		 * handed on, so delivery can be deferred in one place.  Defined in the
		 * .cpp: the root complex and the switch are only forward-declared here,
		 * because each of their headers includes this one. */
		void deliverToFarEnd(PCIeMessage* message, PCIe_Destination_Type destination);
		std::queue<PCIeMessage*> Message_buffer_toward_ssd_device;
		
		sim_time_type estimateTransferTime(PCIeMessage* message)
		{
			switch (message->Type) {
				case PCIe_Message_Type::READ_COMP:
				case PCIe_Message_Type::WRITE_REQ:
				{
					int total_transfered_bytes = (message->PayloadSize / tlp_max_payload_size) * (tlp_max_payload_size + packet_overhead)
						+ (message->PayloadSize % tlp_max_payload_size == 0 ? 0 : message->PayloadSize % tlp_max_payload_size + packet_overhead);
					return (sim_time_type)(((double)((total_transfered_bytes / lane_count) + (total_transfered_bytes % lane_count == 0 ? 0 : 1))) / lane_bandwidth_GBPs);
				}
				case PCIe_Message_Type::READ_REQ:
					return (sim_time_type)((((packet_overhead + 4) / lane_count) + ((packet_overhead + 4) % lane_count == 0 ? 0 : 1)) / lane_bandwidth_GBPs);
			}
			
			return 0;
		}
		
		std::queue<PCIeMessage*> Message_buffer_toward_root_complex;
	};
}

#endif
