#ifndef ZNS_SCRIPT_OP_H
#define ZNS_SCRIPT_OP_H

#include <cstdint>

namespace Host_Components
{
	// One entry from a <Zone_Mgmt_Script> block on a <IO_Flow_Parameter_Set_ZNS_Synthetic>.
	//
	// P4 executes scripts as a one-shot pre-simulation replay against the device's
	// ZoneManager (see IOFlowZNS::StartSimulation).
	// as NVMe commands. The shim is enough to drive every ZNS state machine
	// transition our test fixtures probe (sequential-write violation, OPEN/CLOSE/
	// FINISH/RESET state transitions, ZONE_APPEND accounting, REPORT_ZONES counter).
	enum class ZnsScriptOpKind
	{
		WRITE,
		READ,
		ZONE_MGMT_SEND, // OPEN / CLOSE / FINISH / RESET (action says which)
		ZONE_MGMT_RECV, // REPORT_ZONES (action says which)
		ZONE_APPEND
	};

	enum class ZnsScriptAction
	{
		NONE,
		OPEN,
		CLOSE,
		FINISH,
		RESET,
		REPORT_ZONES
	};

	struct ZnsScriptOp
	{
		ZnsScriptOpKind kind = ZnsScriptOpKind::WRITE;
		ZnsScriptAction action = ZnsScriptAction::NONE;
		// WRITE/READ: target LBA.
		// ZONE_MGMT_SEND/RECV and ZONE_APPEND: zone start LBA (slba).
		uint64_t lba_or_slba = 0;
		// WRITE/READ/ZONE_APPEND: payload size in sectors. Unused for management ops.
		unsigned int sectors = 0;
	};
}

#endif // !ZNS_SCRIPT_OP_H
