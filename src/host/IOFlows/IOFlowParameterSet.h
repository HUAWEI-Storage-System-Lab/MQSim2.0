#ifndef IOFLOWPARAMETERSET_H
#define IOFLOWPARAMETERSET_H

#include <set>
#include <string>
#include <vector>
#include "../../nvm_chip/FlashMemory/FlashTypes.h"
#include "../../ssd/Host_Interface_Defs.h"
#include "IOFlowSynthetic.h"
#include "IOFlowTraceBased.h"
#include "ZnsScriptOp.h"
#include "../../utils/WorkloadStatistics.h"
#include "../../utils/DistributionTypes.h"
#include "../../sim/ParameterSetBase.h"
#include "../../storage_subsystem/StreamParameterSet.h"

enum class Flow_Type { SYNTHETIC, TRACE, ZNS_SYNTHETIC, KVGEN, KV_SESSION, MOE, MULTI_PRODUCER_SYNTHETIC };

class IOFlowParameterSet : public ParameterSetBase
{
public:
	StreamParameterSet Stream_Details;
	Flow_Type Type{ Flow_Type::SYNTHETIC };
	IOFlowPriorityClass::Priority Priority_Class;//The priority class is only considered when the SSD device uses NVMe host interface
	void SerializeToXml(Utils::XmlWriter& xmlwrite);
	void DeserializeFromXml(rapidxml::xml_node<> *node);
	uint16_t FDPReclaimGroupIdentifier{ 0 };
	uint16_t FDPPlacementHandle{ 0 };

	/* ---- strict scalar parsing, shared by the workload parameter sets (A5.4-2/3) ----
	 *
	 * The AI flow parsers reached std::stoul/std::stod directly, which accept a
	 * leading minus (wrapping it into a huge positive), silently drop trailing
	 * characters, and admit inf/nan.  A negative Max_Inflight_Experts became
	 * 4,294,967,295 and ran as unbounded concurrency with no diagnostic.  These
	 * throw naming the parameter so the caller reports which field was wrong.
	 * Unsigned integers keep using IOFlowParameterSetSynthetic::ParseUnsigned32/64,
	 * which already enforce the same contract; nothing below changes those. */
	static bool ParseBoolean(const char* parameter, const std::string& text);
	static double ParseFiniteDouble(const char* parameter, const std::string& text);
	static double ParseNonNegativeDouble(const char* parameter, const std::string& text);

	/* ---- element-name validation (A5.4-1) ----
	 *
	 * Names the base parser and StreamParameterSet consume, so a workload set can
	 * accept them beside its own without accepting every other flow type's fields.
	 * This is deliberately NOT the union in kFlowScalars, which exists only to find
	 * duplicates and would mask a field belonging to a different flow type. */
	static const std::set<std::string>& SharedFlowElements();
	/* Throws naming the first element that is neither in `own` nor shared. */
	static void RequireKnownElements(rapidxml::xml_node<>* node, const char* section,
		const std::set<std::string>& own);

	/* ---- FDP compatibility fields on the AI flows (A5 Phase 1 closure) ----
	 *
	 * <FDPReclaimGroupIdentifier> and <FDPPlacementHandle> appear in every shipped
	 * workload, but only IOFlowParameterSetSynthetic PARSES them; the KV-session, KvGen
	 * and MoE sets never do, so the value reaching the device is always the default 0
	 * however the XML is written.  KvGen and MoE do stamp their constructor's copy onto
	 * every request, and KV-session hardcodes 0, so the plumbing exists and the parsed
	 * number simply never arrives.  Accepting the elements keeps every shipped fixture
	 * working; accepting a NON-DEFAULT value would silently drop a meaningful placement
	 * request, so that is refused instead.  Nothing here implements FDP support. */
	static void RequireDefaultFdpFields(rapidxml::xml_node<>* node, const char* section);
private:
};

class IOFlowParameterSetSynthetic : public IOFlowParameterSet
{
public:
	// Convert one parameter value at the width of its destination.  On a value
	// that is malformed, negative, or too large for that width, throw naming the
	// parameter and the text, so the caller can say which one was wrong instead
	// of reporting the whole flow definition as bad.
	static uint64_t ParseUnsigned64(const char* parameter, const std::string& text);
	static unsigned int ParseUnsigned32(const char* parameter, const std::string& text);

	// Mean inter-arrival time in ns for Bandwidth bytes/s in requests of
	// Average_Request_Size sectors; 0 when bandwidth is 0.
	static sim_time_type AverageInterArrivalTimeNanoSec(uint64_t bandwidth_bytes_per_sec,
		unsigned int average_request_size_sectors);

	IOFlowParameterSetSynthetic() { this->Type = Flow_Type::SYNTHETIC; }
	unsigned int Working_Set_Percentage{ 0 };//Percentage of available storage space that is accessed
	Utils::Request_Generator_Type Synthetic_Generator_Type{ Utils::Request_Generator_Type::QUEUE_DEPTH };
	char Read_Percentage{ 0 };
	Utils::Address_Distribution_Type Address_Distribution{ Utils::Address_Distribution_Type::RANDOM_UNIFORM };
	char Percentage_of_Hot_Region{ 0 };//This parameters used if the address distribution type is hot/cold (i.e., (100-H)% of the whole I/O requests are going to a H% hot region of the storage space)
	bool Generated_Aligned_Addresses{ 0 };
	unsigned int Address_Alignment_Unit{ 0 };
	Utils::Request_Size_Distribution_Type Request_Size_Distribution{ Utils::Request_Size_Distribution_Type::FIXED };
	unsigned int Average_Request_Size{ 0 };//Average request size in sectors
	unsigned int Variance_Request_Size{ 0 };//Variance of request size in sectors
	//Host_Components::Request_Generator_Type Generator_Type;//Request generator could be time-based 
	int Seed{ 0 };
	unsigned int Average_No_of_Reqs_in_Queue{ 0 };//Average number of I/O requests from this flow in the 
	// Bytes per second, so an ordinary link rate does not fit in 32 bits: 8 Gb/s
	// is 8e9 here, above both INT_MAX and UINT_MAX.
	uint64_t Bandwidth{ 0 };//The bandwidth of I/O flow in bytes per second (it should be a multiplication of sector size)

	sim_time_type Stop_Time{ 0 };//Defines when to stop generating I/O requests
	unsigned int Total_Requests_To_Generate{ 0 };//If Stop_Time is equal to zero, then requst generator considers Total_Requests_To_Generate to decide when to stop generating I/O requests

	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<> *node);
};

class IOFlowParameterSetZNS : public IOFlowParameterSetSynthetic
{
public:
	IOFlowParameterSetZNS() { this->Type = Flow_Type::ZNS_SYNTHETIC; }

	uint16_t ZNS_Active_Zones{ 0 };
	uint32_t ZNS_Starting_Zone_Id{ 0 };
	bool ZNS_Use_Zone_Append{ false };
	bool ZNS_Reset_When_Full{ false };
	bool Streaming_Start_LBA_Override_Set{ false };
	uint64_t Streaming_Start_LBA_Override{ 0 };
	std::vector<Host_Components::ZnsScriptOp> Zone_Mgmt_Script;

	/* Default false preserves every existing
	 * Zone_Mgmt_Script fixture's behavior unchanged (WRITE ops remain
	 * ZoneManager bookkeeping only). When true, every maximal contiguous run
	 * of WRITE ops in the script -- not only a leading one -- is submitted
	 * as real HostIORequests, with the rest of the script deferred behind a
	 * physical-quiescence barrier until that run's writes complete before
	 * the next op (including a later WRITE run) is processed. See
	 * IOFlowZNS.h's own class comment for the full contract. */
	bool Zone_Mgmt_Script_Physical_Writes{ false };

	/* Which zones PRECONDITIONING populates -- a separate decision from how the
	 * HOST generates addresses.  Host ZNS writes must be sequential, so
	 * Address_Distribution is pinned to STREAMING for a ZNS flow regardless of what
	 * the workload asks for.  Preconditioning has no such constraint: it places
	 * whole zones and fills each one sequentially, so choosing those zones at
	 * random is a legal ZNS state and a meaningful experiment.  Sharing one field
	 * for both would make the legal case unreachable, so it gets its own.
	 * STREAMING (a contiguous prefix of zones from zone 0) is the default. */
	Utils::Address_Distribution_Type ZNS_Preconditioning_Distribution{
		Utils::Address_Distribution_Type::STREAMING };

	void DeserializeFromXml(rapidxml::xml_node<> *node);
};

class IOFlowParameterSetTraceBased : public IOFlowParameterSet
{
public:
	IOFlowParameterSetTraceBased() { this->Type = Flow_Type::TRACE; }
	std::string File_Path;
	int Percentage_To_Be_Executed;
	int Relay_Count; 
	Trace_Time_Unit Time_Unit;
	
	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<> *node);
};


// One persistent session slot of the closed-loop prefix-KV restore experiment.
// Concurrency N is expressed as N of these flows; each reuses its slot wave after
// wave for a new logical session, so a run measures many sessions without paying
// for many queue pairs.
class IOFlowParameterSetKVSession : public IOFlowParameterSet
{
public:
	IOFlowParameterSetKVSession() { this->Type = Flow_Type::KV_SESSION; }
	// Which address layout this run uses.  A seed here is an address-layout
	// replica, not a sample of simulator noise: the closed loop is deterministic,
	// so the same configuration run twice gives the same run.  The seed permutes
	// which prefix region of the device each logical session occupies and changes
	// nothing else — not the request count, the layer structure, the request size,
	// the compute interval, the wave arrivals, the semantic mode or the physical
	// configuration.  Zero is the identity layout.
	unsigned int Address_Layout_Seed{ 0 };
	unsigned int Session_Slot_Index{ 0 };          // s, 0 <= s < Active_Session_Slots
	unsigned int Active_Session_Slots{ 1 };        // N
	unsigned int Layers_Per_Session{ 32 };
	unsigned int Requests_Per_Layer{ 64 };
	unsigned int Request_Size_Sectors{ 256 };      // 128 KiB
	unsigned int Max_Outstanding_Requests{ 32 };   // per-session queue depth
	sim_time_type Compute_Interval_Nano_Sec{ 1562500 };   // 1.5625 ms
	sim_time_type First_Wave_Start_Nano_Sec{ 0 };
	sim_time_type Wave_Interval_Nano_Sec{ 0 };     // P_N
	unsigned int Wave_Count{ 1 };
	// The prefix address space, shared by every slot and every physical model.
	// Prefixes are indexed by logical session id, which is already unique across
	// slots, so sessions do not overlap without per-flow partitioning - and every
	// model must be given the same range or paired runs would read different
	// blocks.  A sector count of zero falls back to this flow's own partition.
	uint64_t Address_Space_Start_Sector{ 0 };
	uint64_t Address_Space_Sector_Count{ 0 };
	// Records and the schedule capture are written beside each other under this
	// prefix: <prefix>.requests.csv, .layers.csv, .sessions.csv, .trace and
	// .sidecar.csv.  Empty disables all output.
	std::string Record_Path_Prefix;

	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<> *node);
};

#endif // !IOFLOWPARAMETERSET_H
