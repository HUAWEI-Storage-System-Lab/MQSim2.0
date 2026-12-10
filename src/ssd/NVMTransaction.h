#ifndef NVMTRANSACTION_H
#define NVMTRANSACTION_H

#include <list>
#include "../sim/Sim_Defs.h"
#include "../sim/Engine.h"
#include "UserRequest.h"

namespace SSD_Components
{
	struct UserRequest;
	
	enum class Transaction_Type { READ, WRITE, ERASE, UNKOWN };
	enum class Transaction_Source_Type { USERIO, CACHE, GC_WL, MAPPING };

	class NVMTransaction
	{
	public:
		virtual ~NVMTransaction() = default;
		NVMTransaction(
                stream_id_type stream_id,
                Transaction_Source_Type source,
                Transaction_Type type,
				unsigned int data_size_in_byte,
                UserRequest* user_request,
                IOFlowPriorityClass::Priority priority_class)
                : Stream_id(stream_id),
                  source(source),
                  type(type),
                  userIORequest(user_request),
                  priorityClass(priority_class),
                  issueTime(Simulator->Time()),
                  statExecutionTime(INVALID_TIME),
                  // N-36.  statTransferTime is an ACCUMULATOR: the PHY does += on it as a
                  // transaction moves through command and data transfers.  Starting it at
                  // the INVALID_TIME sentinel made the first write accumulation convert
                  // UINT64_MAX to double (which rounds to 2^64), add a legitimate transfer
                  // duration, and convert back out of range -- undefined behaviour; the
                  // integer read path wrapped the sentinel modulo 2^64 instead.  An
                  // accumulator's identity element is zero.  statExecutionTime below is
                  // ASSIGNED rather than accumulated, so its sentinel is left alone (Q-08).
                  statTransferTime(0),
				  dataAndMetadataSizeInByte(data_size_in_byte)
		{}

        stream_id_type Stream_id;
		Transaction_Source_Type source;
		Transaction_Type type;
		UserRequest* userIORequest;
		IOFlowPriorityClass::Priority priorityClass;

		sim_time_type issueTime;
		/* Used to calculate service time and transfer time for a normal read/program operation used to respond to the host IORequests.
		In other words, these variables are not important if FlashTransactions is used for garbage collection.*/
		sim_time_type statExecutionTime, statTransferTime;
		unsigned int dataAndMetadataSizeInByte; //number of bytes contained in the request: bytes in the real page + bytes of metadata
	};
}

#endif //!NVMTRANSACTION_H
