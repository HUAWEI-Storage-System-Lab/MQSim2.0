#ifndef USERREQUEST_H
#define USERREQUEST_H

#include <string>
#include <list>
#include "SSD_Defs.h"
#include "../sim/Sim_Defs.h"
#include "Host_Interface_Defs.h"
#include "NVMTransaction.h"
#include "FDPPlacementIdentifierType.h"

namespace SSD_Components
{
	enum class UserRequestType { READ, WRITE, TRIM };
	class NVMTransaction;
	struct UserRequest
	{
		UserRequest();
		explicit UserRequest(FDPPlacementIdentifierType fdpPlacementIdentifier);
		IOFlowPriorityClass::Priority priorityClass = IOFlowPriorityClass::UNDEFINED;
		io_request_id_type ID;
		LHA_type Start_LBA = 0;

		sim_time_type statInitiationTime = 0;
		sim_time_type statResponseTime = 0;
		std::list<NVMTransaction*> transactionList;
		unsigned int sectorsServicedInCache = 0;

		unsigned int sizeInByte = 0;
		unsigned int sizeInSectors = 0;
		UserRequestType type = UserRequestType::READ;
		stream_id_type streamId = 0;
		void* ioCommandInfo = nullptr;//used to store host I/O command info
		void* data = nullptr;
		FDPPlacementIdentifierType fdpPlacementIdentifier;
		bool IsLongLivedRequest = false;  // Used in SplitFTL. When true, backend SSD HostInterface does not delete; DeviceManager owns lifecycle
		uint16_t backendCmdId = 0; // Used in SplitFTL to store the command ID for backend SSD queue
		uint16_t backendSqSlot = 0; // SQ slot index on the backend NVMe queue pair
		uint32_t backendTargetSsdId = 0; // Target backend SSD id (carried in SQE dword 3 for CQE routing)

		/* JBOF fan-out / join.  A JBOF DPU cuts a host command at every logical-page
		 * boundary it crosses and dispatches the pieces concurrently; the host sees
		 * one completion, emitted when the last piece finishes.
		 *
		 * On a CHILD fragment, jbofParent names the host command it came from.  On
		 * the PARENT, jbofOutstandingChildren counts the pieces that have not yet
		 * completed and reaches zero exactly once.  Both are zero/null for every
		 * request that is not part of a JBOF fan-out, which is every request in
		 * every other topology. */
		UserRequest* jbofParent = nullptr;
		unsigned int jbofChildCount = 0;
		unsigned int jbofOutstandingChildren = 0;
	private:
		static unsigned int lastId_;
	};
}

#endif // !USERREQUEST_H
