#ifndef DPU_PARAMETER_SET_H
#define DPU_PARAMETER_SET_H

#include "../sim/ParameterSetBase.h"
#include "../sim/Sim_Defs.h"
#include <cstdint>
#include <string>

enum class BackendPCIeTopology { STAR, DEDICATED };

class DPUParameterSet : public ParameterSetBase
{
public:
	static double RDMA_Bandwidth; // GB/s
	static unsigned int RDMA_Latency; // one-way propagation/switch latency, ns
	static unsigned int RDMA_MTU; // payload bytes per RoCE packet
	static unsigned int RDMA_Packet_Overhead; // wire bytes added per packet
	static unsigned int RDMA_NIC_Processing_Delay; // per RNIC traversal, ns
	static unsigned int NVMeOF_Target_Processing_Delay; // target request processing, ns
	static unsigned int NVMeOF_Target_Write_Processing_Delay; // optional write-specific target processing, ns
	static unsigned int NVMeOF_Write_Completion_Coalescing_Delay; // ns; 0 disables
	static unsigned int NVMeOF_Write_Completion_Coalescing_Threshold;
	static unsigned int NVMeOF_Write_Completion_Coalescing_Min_InFlight;
	
	static std::string Data_Cache_Mode; // WRITE_BACK or WRITE_THROUGH
	static unsigned int Backend_Queue_Depth;
	/* How many host-facing commands the DPU's own submission-queue consumer may
	 * have fetched and in progress at once.  It belongs to the DPU because the DPU
	 * is the device consuming those queues, and it is INDEPENDENT of the backend
	 * SSDs' own Queue_Fetch_Size: changing one must never move the other.
	 *
	 * Independent of submission-queue depth too.  A value larger than the queue is
	 * legal and simply means this window is not the binding constraint. */
	static uint16_t Queue_Fetch_Size;
	/* JBOF only.  The logical page the aggregate namespace is striped across the
	 * backend SSDs in, in BYTES -- the same unit and the same quantity as the
	 * backend's own <Page_Capacity>, which it is required to equal.  Stating it in
	 * bytes rather than in blocks avoids a second unit that would have to be kept
	 * consistent with the flash page by hand.  Ignored by every other topology. */
	static unsigned int JBOF_Logical_Page_Size;
	/* JBOF and SplitFTLSimple: the round-robin stripe unit across the backend SSDs,
	 * in 512-byte sectors.  0 (default) is one logical page; otherwise it must be a
	 * whole number of logical pages.  It changes where a page goes, not how a
	 * command is cut.  Serialized only when nonzero.  Ignored by SingleSSD. */
	static unsigned int Stripe_Unit_Sectors;
	static unsigned int Data_Cache_Capacity; // bytes
	static unsigned int Data_Cache_DRAM_Row_Size;
	static unsigned int Data_Cache_DRAM_Data_Rate;
	static unsigned int Data_Cache_DRAM_Data_Busrt_Size;
	static unsigned int Data_Cache_DRAM_tRCD;
	static unsigned int Data_Cache_DRAM_tCL;
	static unsigned int Data_Cache_DRAM_tRP;
	
	/* M3 DPU/HostFTL execution model.  The number of DPU processing cores
	 * available to run HostFTL's own per-fragment work (page-decomposition
	 * bookkeeping and the placement policy's own Resolve() call) -- NOT the
	 * backend-facing transport or NAND-side resources, which already have
	 * their own, separate timing (Backend_PCIe_*, Backend_CQE_Processing_Delay,
	 * the backend SSDs' own NAND timing). 0 (the default) disables the model
	 * entirely: every fragment dispatches at the same instant it is built,
	 * byte-identical to every configuration that predates this parameter --
	 * this is "unlimited unconfigured capacity", the EXISTING, already-
	 * qualified behavior (see tests/storage/test_dpu_backend_scaling.py's
	 * own Property F), not a new default to preserve deliberately. A
	 * nonzero value engages a real, finite-core, nonpreemptive contention
	 * model: `DPU_Processing_Time_Per_Fragment_ns` must also be nonzero for
	 * the model to have any observable effect. */
	static unsigned int DPU_Core_Count;
	/* How long ONE DPU core spends on ONE fragment's own HostFTL processing
	 * (split + placement-policy Resolve()), in nanoseconds. A flat,
	 * per-operation cost -- not scaled by request size -- because no
	 * measured, attributable-to-this-operation byte-rate constant exists to
	 * scale it by; inventing one would be exactly the kind of fabricated
	 * hardware latency constant this milestone's own contract forbids.
	 * Ignored (no effect) when DPU_Core_Count is 0. */
	static sim_time_type DPU_Processing_Time_Per_Fragment_ns;

	static BackendPCIeTopology Backend_PCIe_Topology;
	static double Backend_PCIe_Lane_Bandwidth; // GB/s
	static unsigned int Backend_PCIe_Lane_Count;
	/* One-way flight time on each BACKEND-FACING PCIe link, in nanoseconds, added
	 * to every message after the link has serialized it. Independent of the
	 * host-facing link's DeviceParameterSet::Host_PCIe_Propagation_Delay, and
	 * unrelated to RDMA_Latency, which times the host-facing RDMA fabric instead.
	 * Applies to every backend link whatever Backend_PCIe_Topology is. */
	static sim_time_type Backend_PCIe_Propagation_Delay;
	/* How long the DPU's own software takes to notice a backend completion queue
	 * entry and act on it, in nanoseconds.  The entry is visible as soon as it
	 * lands; this is the gap before the DPU consumes it, and everything that
	 * follows from consumption -- the backend command identifier, the submission
	 * credit, the completion-queue head, the child callback and the backlog drain
	 * -- waits with it.
	 *
	 * It is the DPU's own figure, independent of the host's
	 * Host_Completion_Check_Delay: the two are different software on different
	 * sides of the fabric, and a configuration sets each on its own.
	 *
	 * Charged ONCE PER BACKEND ENTRY, not once per host request.  A host command
	 * split across several backends produces one entry per fragment, each delayed
	 * on its own event, so concurrent fragments wait concurrently rather than
	 * accumulating the delay one after another.
	 *
	 * DEFAULTS TO 1000, not to zero: a DPU that consumed completions instantly was
	 * never the intent, and omitting the field now describes the same device as
	 * stating 1000.  Zero is still accepted and disables the wait. */
	static sim_time_type Backend_CQE_Processing_Delay;
	
	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<>* node);
};

namespace SplitFTLComponents
{
	/* The backend submission-queue depth a subsystem builds with when the
	 * configuration does not state one.  It lives beside Backend_Queue_Depth --
	 * the field it defaults -- so the constant and the parameter it belongs to
	 * cannot drift apart. */
	inline constexpr uint16_t kDefaultBackendQueueDepth = 64;

	/* THE one rule that turns a CONFIGURED backend queue depth into the
	 * EFFECTIVE one, and the only place that rule is written down.
	 *
	 * Zero is the "not stated" sentinel, not a depth: a configuration that omits
	 * <Backend_Queue_Depth> and one that sets it to 0 must build the same
	 * subsystem as one that states the default outright.  Both the builder and
	 * the physical-configuration digest resolve through here, so the digest can
	 * never disagree with the subsystem that was actually constructed -- which
	 * is exactly what a second, separately maintained copy of this rule would
	 * eventually do.
	 *
	 * Pure: it reads only its argument and mutates nothing, so computing a
	 * digest cannot perturb the configuration the run goes on to use.
	 *
	 * The narrowing is deliberate and PRE-EXISTING: the builder has always cast
	 * before testing for the sentinel, so a configured depth that does not fit
	 * in 16 bits wraps and is then resolved on the wrapped value.  It is
	 * reproduced here exactly rather than quietly corrected, because this change
	 * is about agreeing on one rule, not about changing what the rule decides.
	 * Depths below 2 are rejected downstream by the builder, which is where that
	 * validation belongs -- a resolver that refused them could not be used to
	 * describe a configuration that is about to be reported as invalid. */
	inline uint16_t ResolveBackendQueueDepth(unsigned int configured_depth)
	{
		const uint16_t narrowed = (uint16_t)configured_depth;
		return narrowed == 0 ? kDefaultBackendQueueDepth : narrowed;
	}
}

#endif // !DPU_PARAMETER_SET_H
