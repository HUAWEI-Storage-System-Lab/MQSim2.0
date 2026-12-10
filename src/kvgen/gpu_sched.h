#ifndef KVGEN_GPU_SCHED_H
#define KVGEN_GPU_SCHED_H

/* vLLM's request scheduler, as a step-level model the ENGINE can drive.
 *
 * WHY THIS EXISTS. Until 2026-09-14 the GPU queue lived in a post-processing script
 * (experiments/2026-09-13-ttft-tpot-batch16/scripts/add_sched_model.py). That script takes
 * one number per request out of an MQSim replay -- `mqsim_storage_ms` -- and feeds it to a
 * Python scheduler afterwards, so the device can never change which requests are resident,
 * which reads are issued, or when. That is an open loop wearing a simulator's name.
 *
 * Here the same scheduler is a component the workload engine owns, so a restore read that
 * the DEVICE completes late delays the forward pass it is loaded in, delays every request
 * resident in that pass, and delays the admission of whatever was queued behind that. The
 * offered load stops being an input.
 *
 * WHAT IS MODELLED, read off vLLM's source rather than assumed:
 *
 *   vllm/v1/core/sched/scheduler.py:523   "First, schedule the RUNNING requests."
 *   vllm/v1/core/sched/scheduler.py:747   "Next, schedule the WAITING requests." For each,
 *                                         get_num_new_matched_tokens() -- LMCache's LOOKUP
 *                                         -- happens HERE, at scheduling, not at arrival.
 *   vllm/engine/arg_utils.py:2602-2607    a <70 GiB GPU behind an API server defaults
 *                                         max_num_batched_tokens to 2048
 *   vllm/config/vllm.py:1234              async_scheduling on by default, so the scheduler
 *                                         prepares step N+1 while N executes and a request
 *                                         arriving during N is picked up for N+2
 *   vllm/v1/worker/kv_connector_model_runner_mixin.py:95
 *                                         start_load_kv() runs on the engine thread INSIDE
 *                                         the step, before the forward pass. LMCache's
 *                                         connector (vllm_v1_adapter.py:852, non-layerwise)
 *                                         calls retrieve() there synchronously, one request
 *                                         after another: the disk read and the copy into the
 *                                         paged cache both happen before the pass can run.
 *
 *   vllm/v1/core/sched/scheduler.py:629-690  a RUNNING request that cannot get its next KV
 *                                         block PREEMPTS the last-admitted running request
 *                                         (`self.running.pop()`), which is reset to zero
 *                                         computed tokens and put at the FRONT of the
 *                                         waiting queue; if the victim would be the
 *                                         requester itself, the running loop stops there
 *   vllm/v1/core/sched/scheduler.py:748     a step that preempted admits nobody
 *   vllm/v1/core/sched/scheduler.py:751-975 the waiting head is looked up on EVERY attempt
 *                                         and needs blocks only for its hits plus the chunk
 *                                         it is about to compute; if it cannot get them the
 *                                         queue stops (head-of-line), nothing is preempted
 *   vllm/v1/core/kv_cache_manager.py:449-500 blocks needed = ceil((computed + new) / B)
 *                                         minus those already held; watermark 0 by default;
 *                                         prefix caching is OFF on the rig, so a freed block
 *                                         is free at once and nothing is reused locally
 *
 * So one step gives a token of budget to every decoding sequence, hands the remainder to
 * waiting requests as chunked prefill, LOADS whatever the newly scheduled ones restore, and
 * runs ONE forward pass over the mixture -- and when the KV cache is full it EVICTS the
 * youngest running request rather than refusing the next token to an older one. That is the
 * regime sixteen coder requests are in (115% of the budget): the 2026-09-15 reference shows
 * eight requests re-admitted after they had begun decoding, each re-loaded from LMCache
 * with its whole context as a hit. Until then this model admitted a request only when its
 * WHOLE prompt fit and never preempted, so it admitted later than vLLM and never re-loaded. Every request in that step waits through the
 * loads: the restoring request's first token AND every other resident request's next token
 * are late by the same amount. The server log confirms it -- every retrieve prints its own
 * `cost N ms`, and on the 2026-09-15 batch-16 references every inter-token gap over 0.5 s
 * on sg-gapped (206 of 206) and traceA (274 of 276) contains one; on coder eight requests
 * share a single 7.16 s gap that contains 6.2 s of retrieves.
 *
 * THE MISTAKE THIS REPLACES. Until 2026-09-15 the load was charged as a READINESS DELAY of
 * the restoring request alone: it sat out its own load while everyone else kept stepping at
 * the decode rate. That put the storage device in nobody's critical path -- a slow drive
 * could only postpone one request's prefill -- and the model's TPOT distribution at batch
 * 16 had no tail at all (p50 to p99 spanning 0.6 ms against a measured tail of hundreds).
 *
 * TWO QUEUES, AND THEY ARE NOT THE SAME QUEUE. The driver holds `width` requests in flight
 * and starts its TTFT clock when it SENDS one; the server runs at most max_num_seqs of
 * those AND only as many as fit the GPU KV cache. A request sent but not admitted is
 * already accruing TTFT.
 *
 * THE ENGINE ANSWERS TWO QUESTIONS THE SCHEDULER CANNOT. Because the lookup happens at
 * scheduling, the scheduler does not know a request's reuse until the pass that first
 * schedules it; and because the reads are the device's, it does not know when they land.
 * StepOnce() therefore returns LOOKUP (answer with SetLookup) and LOAD (issue the reads at
 * PendingAt(), answer with SetLoadIssued, then SetReady when the device completes them). A
 * caller that supplies both at Send -- build/kvgen_sched, replaying a CSV -- never sees
 * either. Loads within one pass are SERIALIZED in scheduling order, as the connector's loop
 * is: the second request's reads are issued when the first request's copy has finished.
 *
 * NOTHING HERE IS FITTED. `0.4619 x log2(N)` -- the batching term of the older TPOT law --
 * is deliberately absent: it was fitted on runs that include the ones this is scored
 * against. See GpuSchedParams for the class of every constant.
 *
 * SCHEDULING ORDER CARRIES THE RESULT, so it was read rather than chosen. Running prefill
 * exclusively ahead of decode scores BETTER on TTFT and is wrong: vLLM does not do that.
 *
 * ARITHMETIC IS IN DOUBLE MILLISECONDS, not nanoseconds, and that is deliberate: this is a
 * port whose per-request output is gated against a Python model (analysis/sched_model.py),
 * so the operations are kept in the same order and the same type. Nanoseconds are the API
 * boundary only. */

#include <cstddef>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>
#include "types.h"

namespace kvgen
{
	struct GpuSchedParams
	{
		/* ---- class B: read off the deployment, never tuned ---- */
		//max_num_batched_tokens. vLLM's own default for a <70 GiB GPU behind an API server.
		uint32_t token_budget{ 2048 };
		/* The GPU KV cache, in TOKENS, from that server's own startup log ("GPU KV cache
		 * size: N tokens"). NOT one value for every trace -- the server was launched per
		 * trace -- and it matters because a batch that does not fit cannot be held: sixteen
		 * coder requests need 74,336 tokens against its 64,496 (115%), while traceA needs
		 * 43% of its budget and sg-gapped 28%. 0 disables the cap. */
		uint64_t gpu_kv_tokens{ 0 };
		/* vLLM's KV block, in tokens (`block_size`, default 16 on CUDA). The cache above is
		 * counted in these: a request holds ceil(tokens / block_tokens) of them, and a
		 * decode step needs one more only every block_tokens steps. Class B; the server's
		 * own budget is a multiple of it (79,792 = 4,987 x 16; 64,496 = 4,031 x 16). */
		uint32_t block_tokens{ 16 };
		//Passes already in flight when a request arrives, from async_scheduling. 0 = off.
		uint32_t pipeline_steps{ 2 };

		/* ---- class C: measured at concurrency 1, by instruments that never saw the sweep
		 * this is scored against ---- */
		//One forward pass over the weights. analysis/decode_rate_probe.py, R^2 0.9989.
		double decode_base_ms{ 10.1685 };
		//Attention over what is resident, per 1,000 tokens of context. Same probe.
		double decode_ms_per_1k{ 0.0903 };
		//16 disjoint-prefix prompts, caching off, one output token, concurrency 1.
		double prefill_tokens_per_s{ 4780.0 };
		/* What LMCache costs ABOVE the device to land one restored chunk in the GPU.
		 * RIG-SPECIFIC: 94% of it is a per-layer torch fallback because the compiled CUDA
		 * extension is not built here (rig/setup-thirdparties.sh:114, NO_GPU_EXT=1), so it
		 * should collapse on a rig that has the kernels. Do not carry it elsewhere.
		 * analysis/lmcache_gpu_transfer_probe.py + lmcache_retrieve_probe.py; the server's
		 * own `Retrieved ... cost` lines read 2.11 ms/chunk over 11,700 chunks. */
		double connector_ms_per_chunk{ 2.1441 };
	};

	/* One request as the scheduler sees it. With `lookup_known` false the engine supplies
	 * computed_tokens at the pass that first schedules the request (SetLookup); with it
	 * true the values here are used as given, and `storage_ms` stands in for the device
	 * -- that is how build/kvgen_sched replays a CSV without an engine. */
	struct GpuSchedRequest
	{
		uint64_t id{ 0 };
		uint64_t input_tokens{ 0 };     //prompt length: what it occupies in the KV cache
		uint64_t computed_tokens{ 0 };  //what prefill must actually compute (input - reused)
		uint64_t restored_chunks{ 0 };  //chunks fetched from storage, for the connector cost
		uint64_t decode_steps{ 0 };     //decode passes = output tokens - 1 (the first is prefill's)
		double storage_ms{ 0.0 };       //lookup_known only: time the restores take, from issue
		bool lookup_known{ false };     //computed_tokens/restored_chunks/storage_ms are final
	};

	//What one iteration of the scheduler did. The caller loops until DONE or BLOCKED.
	enum class SchedStep
	{
		RAN_PASS,     //a forward pass executed and the clock advanced
		PIPELINE,     //only the pipeline delay was holding things up; the pass index moved
		DRAINED,      //finished requests were retired; no time passed
		LOOKUP,       //the pass being composed needs PendingId()'s reuse: call SetLookup()
		LOAD,         //issue PendingId()'s reads at PendingAt(): SetLoadIssued(), then SetReady()
		BLOCKED,      //the open pass is waiting on a load the DEVICE has not completed
		DONE          //nothing left to do
	};

	//What prefill a pass advanced, so the engine can store the chunks it computed.
	struct PrefillProgress
	{
		uint64_t id{ 0 };
		uint64_t prefilled_tokens{ 0 };   //tokens of the prompt now in the KV cache
		bool finished{ false };           //prefill complete: the first token is out
	};

	class GpuScheduler
	{
	public:
		void Configure(const GpuSchedParams& p, uint32_t width);
		void Reset();

		//Room in the driver's window for another request?
		bool CanSend() const { return (uint64_t)(sent_.size() + run_.size()) < width_; }
		/* Move the scheduler's clock FORWARD to `when`, never backwards. The engine and
		 * the scheduler share one clock; this is how the engine hands its own time over
		 * before a send, so a TTFT is measured in the engine's time base. */
		void SyncClock(time_ns_t when);
		//The driver sends a request; its TTFT clock starts here, at the scheduler's clock.
		void Send(const GpuSchedRequest& r);

		//---- the engine's answers ----
		//LOOKUP: what the caching layer says this request reuses, looked up at Now().
		void SetLookup(uint64_t id, uint64_t computed_tokens, bool has_hits);
		//LOAD: the reads were issued; `restored_chunks` is the distinct chunks they fetch.
		void SetLoadIssued(uint64_t id, uint64_t restored_chunks);
		//The device has landed every read this request issued.
		void SetReady(uint64_t id, time_ns_t when);

		//One iteration of the scheduler's loop.
		SchedStep StepOnce();
		uint64_t PendingId() const { return pending_id_; }
		time_ns_t PendingAt() const;
		/* When the scheduler can next act, for an event-driven caller. Returns -1 when
		 * nothing can happen until the device reports a completion, or when idle.
		 *
		 * NOT 0 for "nothing": the engine's clock starts AT 0, so a zero sentinel makes
		 * "can run right now, at time zero" indistinguishable from "blocked". */
		time_ns_t NextEventTime() const;

		//Ids that finished decoding since the last call. The caller frees their slots.
		std::vector<uint64_t> TakeFinished();
		//Prefill advanced by the last pass, per request, for the caller's stores.
		std::vector<PrefillProgress> TakePrefillProgress();

		bool Idle() const { return sent_.empty() && run_.empty(); }
		time_ns_t Now() const;
		uint64_t PassCount() const { return nstep_; }
		uint64_t Admitted() const { return admitted_; }
		//Running requests evicted to the waiting queue because the KV cache was full.
		uint64_t Preemptions() const { return preemptions_; }
		uint32_t PreemptionsOf(uint64_t id) const;

		//---- results ----
		bool HasTtft(uint64_t id) const { return ttft_ms_.count(id) != 0; }
		//Time to first token, from SEND, in ms. Negative if never reached.
		double TtftMs(uint64_t id) const;
		//Every decode step this request took, in order, in ms.
		const std::vector<double>* StepsMs(uint64_t id) const;
		/* This request's OWN load: the wait for its reads past the point the connector
		 * reached it, plus its copy. Negative if it never loaded. Charged to the pass, so
		 * it is inside its TTFT and inside every co-resident request's step. */
		double LoadMs(uint64_t id) const;
		/* What the caller told the scheduler about this request, kept so a result file can
		 * carry the inputs beside the outputs. */
		const GpuSchedRequest* Request(uint64_t id) const;
		const std::map<uint64_t, GpuSchedRequest>& AllRequests() const { return seen_; }

	private:
		struct Live
		{
			GpuSchedRequest r;
			double sent{ 0.0 };
			bool lookup_done{ false };     //its reuse is known: given at Send, or the engine answered
			bool started{ false };         //scheduled at least once: looked up, load queued
			bool needs_load{ false };      //it reuses something: a LOAD precedes its prefill
			bool load_issued{ false };     //its reads are out (or it had none)
			bool device_known{ false };    //the device has answered for its reads
			double device_done{ 0.0 };     //when the last of them landed
			double load_ms{ -1.0 };
			uint64_t blocks{ 0 };          //KV blocks held
			uint64_t hit_tokens{ 0 };      //reused prompt tokens at the last lookup
			uint64_t todo{ 0 };            //prefill tokens still to compute
			uint64_t emitted{ 0 };         //output tokens out so far (the first is prefill's)
			uint64_t ctx{ 0 };             //context attended over during decode
			uint64_t left{ 0 };            //decode steps remaining
			bool decoding{ false };
			uint64_t eligible_step{ 0 };   //pipeline: not before this pass index
			bool just_finished_prefill{ false };
			uint32_t preemptions{ 0 };
			double last_token_ms{ 0.0 };   //when its latest token came out
			bool resumed{ false };         //preempted: the next prefill completion is a GAP, not a TTFT
		};

		//Tokens whose KV this request holds once its current chunk lands.
		uint64_t blocksFor(uint64_t tokens) const;
		uint64_t freeBlocks() const;
		void preempt(size_t victim);
		bool reserveFor(size_t i, uint64_t need, bool& preempted);

		Live* find(uint64_t id);
		SchedStep composeRunning();
		SchedStep composeWaiting();
		SchedStep closePass();

		GpuSchedParams p_;
		uint64_t width_{ 0 };
		double now_ms_{ 0.0 };
		uint64_t nstep_{ 0 };
		uint64_t admitted_{ 0 };
		std::vector<Live> sent_;           //sent by the driver, not yet admitted by the server
		std::vector<Live> run_;            //resident on the server
		/* The pass under construction. Composed in one call, then held open while the
		 * engine answers its loads; nothing is admitted or retired until it closes. */
		bool pass_open_{ false };
		/* Composition is resumable: the running loop runs once, then the waiting loop may
		 * hand a LOOKUP to the engine and continue where it stopped, then the loads. */
		enum class Stage { RUNNING, WAITING, LOADS } stage_{ Stage::RUNNING };
		bool pass_preempted_{ false };
		uint64_t pass_used_{ 0 };
		uint64_t preemptions_{ 0 };
		std::map<uint64_t, uint32_t> preemptions_of_;
		double pass_start_{ 0.0 };
		double load_clock_{ 0.0 };
		size_t load_cursor_{ 0 };
		std::vector<uint64_t> pass_loads_;     //newly scheduled requests, in order
		std::vector<uint64_t> pass_dec_;       //ids decoding in this pass
		uint64_t pass_pre_{ 0 };
		uint64_t pass_ctx_{ 0 };
		uint64_t pending_id_{ 0 };
		double pending_at_{ 0.0 };
		std::vector<uint64_t> finished_;
		std::vector<PrefillProgress> progress_;
		std::map<uint64_t, double> ttft_ms_;
		std::map<uint64_t, double> load_ms_;   //kept past retirement, for the result file
		std::unordered_map<uint64_t, std::vector<double>> steps_ms_;
		std::map<uint64_t, GpuSchedRequest> seen_;
	};
}

#endif // !KVGEN_GPU_SCHED_H
