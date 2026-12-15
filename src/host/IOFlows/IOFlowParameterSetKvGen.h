#ifndef IOFLOWPARAMETERSETKVGEN_H
#define IOFLOWPARAMETERSETKVGEN_H

/* The workload-XML parameter set for the in-process KV flow.
 *
 * Lives in THIS repo, not in the simulator's tree: the submodule stays byte-identical to
 * origin/mqsim2.0 = aa97e2b, and rig/build-mqsim-kvgen.sh applies the four-line registration
 * patch to an out-of-tree copy. See docs/MQSIM-FLOW.md for why those four points and no more.
 *
 * Every field here is a generator parameter that already exists as a kvgen_emit flag, with
 * the SAME class (A trace/model, B deployed stack, C measured, D declared). Nothing new is
 * introduced by running inside the simulator, with one deliberate omission: Arena_GB is NOT a
 * parameter, because the flow's address range comes from the device. That is the point -- the
 * arena becomes the simulated SSD. */

#include <string>
#include "IOFlowParameterSet.h"

class IOFlowParameterSetKvGen : public IOFlowParameterSet
{
public:
	/* Flow_Type defaults to SYNTHETIC on the base, and every other parameter set fixes it
	 * in its constructor. Without this line HostSystem casts this object to
	 * IOFlowParameterSetSynthetic and reads garbage -- which is a SIGFPE at startup, before
	 * the flow is ever constructed and with no message. */
	IOFlowParameterSetKvGen() { this->Type = Flow_Type::KVGEN; }

	//---- class A: the workload
	std::string Trace;                     //path to the request trace
	std::string Trace_Format = "AUTO";     //AUTO | MOONCAKE | QWEN_BAILIAN
	unsigned int Block_Tokens = 16;
	/* How a trace timestamp becomes simulated time.  TWO WAYS, and they may not be mixed.
	 *
	 *   <Trace_Time_Unit>ns|us|ms</Trace_Time_Unit>   states the unit the trace is in
	 *   <Time_Scale>                                  the legacy multiplier: trace unit -> SECONDS
	 *
	 * Time_Scale alone is the historical contract and is preserved exactly: 1.0 means the
	 * timestamps are seconds.  That is also the default, which is why the shipped Mooncake
	 * fixtures -- whose timestamps are MILLISECONDS, 3,000 apart -- replay with inter-arrival
	 * gaps a thousand times too long.  Trace_Time_Unit says the unit directly so the mistake
	 * is not available: ms resolves to Time_Scale 1e-3, and a 3,000 ms gap becomes 3 s.
	 *
	 * Supplying both is REFUSED rather than resolved by precedence: a configuration that
	 * states the unit twice has two answers, and silently preferring one of them is how the
	 * original error survived.  Seconds remain expressible through Time_Scale 1.0. */
	double Time_Scale = 1.0;               //trace unit -> seconds. ServeGen writes ms: 1e-3
	std::string Trace_Time_Unit;           //empty = not supplied; ns | us | ms
	bool Time_Scale_Explicit = false;      //whether <Time_Scale> appeared in the XML
	/* AS_RECORDED is the only replay mode this flow implements: the engine is handed the
	 * trace's own arrivals.  The library declares binned alternatives (BIN_UNIFORM,
	 * BIN_POISSON, BIN_BURST) that nothing here can select, so naming one is refused rather
	 * than accepted and ignored.  Empty = not supplied = AS_RECORDED. */
	std::string Arrival_Model;
	unsigned long Limit = 0;               //0 = the whole trace
	std::string Model = "qwen3-8b";
	unsigned long Bytes_Per_Token = 0;     //0 = derive from Model

	//---- class B: the deployed cache and filesystem
	double Retain_GB = 30.064771072;
	std::string Eviction = "LRU";
	unsigned int Alloc_Granularity = 4096;
	unsigned int Max_IO_Sectors = 1024;
	std::string Fs_Model = "ext4";
	unsigned long Gpu_Tier_Tokens = 0;
	/* Deallocate evicted chunks on the device (TRIM, split at 65,535 sectors).
	 * false: the engine emits no DEALLOCATE. */
	bool Trim_On_Evict = true;

	/* ---- class C: LMCache's own costs, measured on this rig ----
	 *
	 * KvWorkload::Config defaults ALL of these to zero; the measured values live in
	 * kvgen_emit's argument defaults, not in the struct. A flow that forgets them runs with
	 * no dispatcher at all, so a request's ~1,100 writes are emitted at ONE instant instead
	 * of being spread by the synchronous unlink LMCache pays per put -- exactly the cost
	 * this dispatcher exists to model. Measured: that flooded the
	 * 128-deep NVMe queue, pushed request delay to 1.24 s against a 1.9 ms device response,
	 * and collapsed coder@150 from 9,764 hits to 111.
	 *
	 * The stage-6 WRITE QUEUE stays off (Svc_Bandwidth_mbps 0) because in the closed loop
	 * the DEVICE is the queue; modelling both would count it twice. These are the costs
	 * above the device, which the device does not know about. */
	double Dispatch_Put_us = 86.0;
	double Unlink_Overhead_us = 115.3;
	double Unlink_mbps = 12280.0;
	double Read_Svc_Overhead_us = 38.4;
	double Read_Svc_Bandwidth_mbps = 18566.0;
	unsigned int IO_Threads = 4;

	//---- class C/D: serving-side terms. See Config::max_concurrent_requests.
	unsigned int Max_Concurrent_Requests = 0;
	bool Saturate_Admission = false;
	double Prefill_Fixed_ms = 0.0;
	double Prefill_Tok_Per_s = 0.0;
	double Tpot_ms = 0.0;
	double Decode_Start_ms = 0.0;
	bool Save_Decode_Cache = false;
	/* Class B: the DRIVER's max_tokens, not the trace's output_length. The v2 driver caps
	 * generation and produced 64 tokens on 144 of 150 coder requests where the trace's own
	 * output_length averages 863, so a flow that took the trace's value would hold every
	 * concurrency slot about fourteen times too long. 0 = the trace's value. */
	unsigned int Max_Output_Tokens = 0;
	//Exactly this many output tokens per request. See Config::force_output_tokens.
	unsigned int Force_Output_Tokens = 0;
	/* Diagnostic ONLY. true reverts write visibility to IMMEDIATE, which takes the device
	 * out of the reuse decision -- the closed loop's whole point -- so it exists to separate
	 * "the plumbing is wrong" from "the device really is too slow to keep up". Never quote a
	 * result taken with it on. */
	bool Immediate_Visibility = false;

	/* ---- the GPU scheduler (include/kvgen/gpu_sched.h) ----
	 *
	 * Gpu_Sched true replaces the scalar residency term above with a step-level model of
	 * vLLM's scheduler, and -- because a request cannot prefill until every restore it
	 * issued has COMPLETED -- it is what puts the simulated device on the serving-latency
	 * path. Without it the device's completion time reaches nothing but the cache's own
	 * visibility. Max_Concurrent_Requests is the batch width and must be non-zero.
	 *
	 * Budget and Pipeline_Steps are class B, read off vLLM's source; Gpu_KV_Tokens is
	 * class B read off THAT server's own startup log and is not the same for every trace.
	 * The three cost terms are class C, measured at concurrency 1 by instruments that
	 * never saw the runs this is scored against. */
	bool Gpu_Sched = false;
	unsigned int Sched_Token_Budget = 2048;
	unsigned long Gpu_KV_Tokens = 0;
	unsigned int Sched_Pipeline_Steps = 2;
	unsigned int Sched_Block_Tokens = 16;      //vLLM block_size; the KV budget is counted in these
	/* The scheduler's own prefill rate, and NOT the same field as Prefill_Tok_Per_s
	 * above: that one feeds the scalar residency term and defaults to 0 meaning
	 * "instantaneous". Feeding a 0 into a per-pass cost divides by zero and every TTFT in
	 * the run comes out as `inf` -- which is what the first closed-loop run did. */
	double Sched_Prefill_Tok_Per_s = 4780.0;
	double Decode_Base_ms = 10.1685;
	double Decode_ms_Per_1k = 0.0903;
	double Connector_ms_Per_Chunk = 2.1441;
	//Where to write the per-request TTFT / decode-step CSV. Empty = do not write one.
	std::string Latency_Out;

	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<>* node);
};

#endif
