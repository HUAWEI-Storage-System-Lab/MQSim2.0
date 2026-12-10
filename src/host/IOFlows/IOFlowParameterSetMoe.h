#ifndef IOFLOWPARAMETERSETMOE_H
#define IOFLOWPARAMETERSETMOE_H

/* Workload-XML parameter set for the in-process MoE expert-tier flow.
 *
 * Lives in THIS repo, not the simulator's tree: the submodule stays byte-identical to its
 * pin and rig/build-mqsim-moe-flow.sh patches an out-of-tree copy at the same four
 * registration points docs/MQSIM-FLOW.md designed for the KV flow.
 *
 * Every field is a parameter moe_emit already has, with the SAME class, except the two
 * serving-side costs at the bottom -- which moe_emit does not need because it never predicts
 * a completion, and which the closed loop cannot do without. */

#include <string>
#include "IOFlowParameterSet.h"

class IOFlowParameterSetMoe : public IOFlowParameterSet
{
public:
	/* Flow_Type defaults to SYNTHETIC on the base and every parameter set fixes it in its
	 * constructor. Without this, HostSystem casts this object to the synthetic set and reads
	 * garbage -- a SIGFPE at startup with no message, which is how the KV flow first failed. */
	IOFlowParameterSetMoe() { this->Type = Flow_Type::MOE; }

	//---- class A: the workload and the model
	std::string Trace;                       //the routing capture (.routing.jsonl)
	std::string Model = "dsv2-lite";
	unsigned long Limit = 0;                 //0 = the whole capture

	//---- class B: read off the deployed tier
	unsigned int Gpu_Cache_Experts = 0;      //slots; per layer when Gpu_Cache_Per_Layer
	bool Gpu_Cache_Per_Layer = true;
	unsigned int Host_Cache_Experts = 0;
	std::string Gpu_Policy = "LRU";
	unsigned int Max_IO_Sectors = 256;       //max_hw_sectors_kb x 2 on the reference box
	unsigned int Alloc_Granularity = 4096;
	unsigned int Xfer_KiB = 1024;            //the loader's own pread size
	std::string Placement = "STORE_ORDER";
	/* Only RANDOM placement (ExpertPlacement::Config::seed, kvgen/moe/placement.h) reads
	 * this; every other Placement value is unaffected by it, exactly like Regions and
	 * Hot_Fraction above are unaffected when the policy isn't HASH_PARTITION/HOT_COLD.
	 * IOFlowParameterSet (the base this class actually derives from) carries no Seed of
	 * its own -- that field belongs to IOFlowParameterSetSynthetic, a sibling, not an
	 * ancestor -- so this is declared locally, and Seed_Seen distinguishes "not configured"
	 * from "configured as 0": RANDOM placement's own hardcoded default is 7, which must
	 * stay in force when this flow's <Seed> is absent. */
	int Seed = 0;
	bool Seed_Seen = false;
	std::string Store_Order;                 //the FIEMAP of the store the reference read
	std::string Fs_Model = "none";
	/* HASH_PARTITION's span count and HOT_COLD's hot share (ExpertPlacement::Config). Behind a
	 * DPU whose stripe is one expert, the map's ADDRESS ORDER is the SSD assignment (expert k
	 * of the order lands on SSD k mod N), so HOT_COLD with two regions puts the hot experts
	 * first and round-robins them across the SSDs before any cold one -- a hotness-balanced
	 * spread -- and the policy needs the regions to exist to say so. */
	unsigned int Regions = 1;
	double Hot_Fraction = 0.1;
	/* N channel groups standing in for N SSDs behind one host. See
	 * ExpertPlacement::Config for the mechanism and for what it does NOT model. */
	unsigned int Ssd_Count = 1;

	/* ---- class C: measured on the reference box, and ZERO until they are.
	 *
	 * These are what the tier costs ABOVE the device, and the closed loop needs them because
	 * the device alone does not decide when the next expert is asked for. Both come from one
	 * least-squares fit over every layer demand in the reference's own demand log -- layer
	 * time against the experts that demand had to fetch, 58,496 demands, R^2 0.987:
	 *
	 *     layer time = 1.112 ms + 3.165 ms x misses
	 *
	 * The intercept is the layer's compute. The slope is the device read PLUS the host work
	 * around it, so Host_Per_Expert_us is the slope less what the DEVICE charges -- and the
	 * device's share is the simulator's to say, not a constant, which is the whole point of
	 * running in the loop. Configure it as the residual measured against the drive
	 * (3.165 - 2.632 = 0.533 ms) and the flow reports what the simulated device actually
	 * charged beside it. */
	double Layer_Compute_us = 0.0;
	double Host_Per_Expert_us = 0.0;

	/* ---- class D: declared free. The two axes Section 6 needs. ----
	 *
	 * LOOKAHEAD, IN LAYERS: how far past the layer about to compute the fetcher may work.
	 * ZERO is the reference -- it fetches the layer it is about to compute and nothing else,
	 * which is why 73.2% of its run is inside a read and its layer time is linear in the miss
	 * count to R^2 0.987. docs/MOE-SECTION6-AUDIT.md shows this is the axis that decides
	 * feasibility: with no lookahead storage is fully serial with compute and no achievable
	 * SSD is within 100x of a 1.10x TBT target.
	 *
	 * IN FLIGHT: how many expert reads may be in the device at once. ONE is the reference,
	 * and it is a SEPARATE question -- a tier may look a layer ahead and still read one
	 * expert at a time. Above one the device queues, which is the only condition under which
	 * a real device model can say something a constant cannot.
	 *
	 * Both default to the reference, so the validated arm is what you get unless you ask. */
	unsigned int Lookahead_Layers = 0;
	unsigned int Max_Inflight_Experts = 1;

	//---- outputs
	std::string Steps_Out;                   //one row per forward pass: the TBT series
	std::string Fetches_Out;                 //one row per expert fetch: the device's own time

	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<>* node);
};

#endif
