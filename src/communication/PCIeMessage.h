#ifndef PCIEMESSAGE_H
#define PCIEMESSAGE_H

#include <cstdint>
#include "CommunicationDefinitions.h"

namespace Communication_Components
{
	enum class PCIe_Destination_Type {HOST, DEVICE};
	enum class PCIe_Message_Type {READ_REQ, WRITE_REQ, READ_COMP};
	
	struct PCIeMessage
	{
		PCIeMessage(PCIe_Destination_Type Destination,
			uint16_t destinationId,
			PCIe_Message_Type type,
			void* payload,
			unsigned int payloadSize,
			uint64_t address,
			uint16_t sourceDeviceId = 0) :
			Destination(Destination),
			DestinationId(destinationId),
			Type(type),
			Payload(payload),
			PayloadSize(payloadSize),
			Address(address),
			SourceDeviceId(sourceDeviceId) {}

		PCIe_Destination_Type Destination;
		uint16_t DestinationId;
		PCIe_Message_Type Type;
		void* Payload;
		unsigned int PayloadSize;
		uint64_t Address;
		uint16_t SourceDeviceId;
	};
}

#endif //!PCIEMESSAGE_H
