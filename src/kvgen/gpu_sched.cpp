#include "kvgen/gpu_sched.h"

#include <algorithm>
#include <cmath>

namespace kvgen
{
	void GpuScheduler::Configure(const GpuSchedParams& p, uint32_t width)
	{
		p_ = p;
		width_ = width;
		Reset();
	}

	void GpuScheduler::Reset()
	{
		now_ms_ = 0.0;
		nstep_ = 0;
		admitted_ = 0;
		preemptions_ = 0;
		sent_.clear();
		run_.clear();
		pass_open_ = false;
		stage_ = Stage::RUNNING;
		pass_preempted_ = false;
		pass_used_ = 0;
		pass_start_ = load_clock_ = 0.0;
		load_cursor_ = 0;
		pass_loads_.clear();
		pass_dec_.clear();
		pass_pre_ = pass_ctx_ = 0;
		pending_id_ = 0;
		pending_at_ = 0.0;
		finished_.clear();
		progress_.clear();
		ttft_ms_.clear();
		load_ms_.clear();
		preemptions_of_.clear();
		steps_ms_.clear();
		seen_.clear();
	}

	time_ns_t GpuScheduler::Now() const
	{
		return (time_ns_t)llround(now_ms_ * 1e6);
	}

	time_ns_t GpuScheduler::PendingAt() const
	{
		return (time_ns_t)llround(pending_at_ * 1e6);
	}

	void GpuScheduler::SyncClock(time_ns_t when)
	{
		const double ms = (double)when / 1e6;
		if (ms > now_ms_) now_ms_ = ms;
	}

	/* The driver sends: the request joins the WAITING queue. It is not looked up, not
	 * loaded and holds no KV until the scheduler reaches it -- a request that queues for
	 * seconds at batch 16 is looked up against the cache of the pass that admits it, as
	 * vLLM's connector is asked at scheduling time. async_scheduling makes it eligible two
	 * passes after arrival. */
	void GpuScheduler::Send(const GpuSchedRequest& r)
	{
		Live l;
		l.r = r;
		l.sent = now_ms_;
		l.eligible_step = nstep_ + p_.pipeline_steps;
		l.left = r.decode_steps;
		if (r.lookup_known) {
			//A CSV replay supplied the reuse; the engine is asked at scheduling instead.
			l.lookup_done = true;
			l.hit_tokens = r.input_tokens > r.computed_tokens ? r.input_tokens - r.computed_tokens : 0;
			l.todo = std::max<uint64_t>(1, r.computed_tokens);
			l.needs_load = r.restored_chunks > 0 || r.storage_ms > 0.0;
		}
		sent_.push_back(l);
		seen_[r.id] = r;
	}

	GpuScheduler::Live* GpuScheduler::find(uint64_t id)
	{
		for (auto* v : { &run_, &sent_ }) {
			for (Live& l : *v) if (l.r.id == id) return &l;
		}
		return nullptr;
	}

	void GpuScheduler::SetLookup(uint64_t id, uint64_t computed_tokens, bool has_hits)
	{
		Live* l = find(id);
		if (!l) return;
		l->r.computed_tokens = computed_tokens;
		/* NOT r.lookup_known: that flag means "given at Send, storage_ms stands in for the
		 * device" and would turn this request into a CSV replay -- which is exactly what
		 * happened for one build, and no read ever reached the device. */
		l->lookup_done = true;
		l->hit_tokens = l->r.input_tokens > computed_tokens ? l->r.input_tokens - computed_tokens : 0;
		/* A prompt reused in FULL still computes its last token: vLLM's connector says so
		 * itself ("In full-prompt-hit case, we need to recompute the last token",
		 * vllm_v1_adapter.py), and a request with nothing to prefill would otherwise never
		 * be scheduled at all. A PREEMPTED request recomputes everything it had emitted as
		 * well: those tokens are its prompt now (num_computed_tokens = 0). */
		l->todo = std::max<uint64_t>(1, computed_tokens) + l->emitted;
		l->needs_load = has_hits;
		seen_[id] = l->r;
	}

	void GpuScheduler::SetLoadIssued(uint64_t id, uint64_t restored_chunks)
	{
		Live* l = find(id);
		if (!l) return;
		l->r.restored_chunks = restored_chunks;
		l->load_issued = true;
		seen_[id] = l->r;
	}

	void GpuScheduler::SetReady(uint64_t id, time_ns_t when)
	{
		Live* l = find(id);
		if (!l) return;
		const double ms = (double)when / 1e6;
		if (!l->device_known || ms > l->device_done) l->device_done = ms;
		l->device_known = true;
	}

	//---- the KV cache, in blocks ----

	uint64_t GpuScheduler::blocksFor(uint64_t tokens) const
	{
		const uint64_t b = std::max<uint32_t>(1, p_.block_tokens);
		return (tokens + b - 1) / b;
	}

	uint64_t GpuScheduler::freeBlocks() const
	{
		if (!p_.gpu_kv_tokens) return UINT64_MAX;
		const uint64_t total = p_.gpu_kv_tokens / std::max<uint32_t>(1, p_.block_tokens);
		uint64_t held = 0;
		for (const Live& l : run_) held += l.blocks;
		return total > held ? total - held : 0;
	}

	/* scheduler.py:678-690. The victim is the LAST running request -- the youngest --
	 * `self.running.pop()`; `_preempt_request` frees its blocks, resets it to zero
	 * computed tokens and puts it at the FRONT of the waiting queue. It is looked up
	 * again when the queue reaches it (its own prompt is now a hit in LMCache, so it
	 * comes back through the device), and everything it had emitted is recomputed as
	 * prompt. Its tokens so far stand; the gap between the last one and the first after
	 * re-prefill is one inter-token interval, which is what the driver records. */
	void GpuScheduler::preempt(size_t victim)
	{
		Live l = run_[victim];
		run_.erase(run_.begin() + (long)victim);
		l.blocks = 0;
		l.decoding = false;
		l.started = false;
		l.load_issued = l.device_known = false;
		l.just_finished_prefill = false;
		l.preemptions++;
		preemptions_++;
		if (!l.r.lookup_known) l.lookup_done = false;        //the engine is asked again
		l.todo = std::max<uint64_t>(1, l.r.computed_tokens) + l.emitted;
		l.eligible_step = nstep_;                             //already in the queue
		sent_.insert(sent_.begin(), l);
	}

	/* Make room for `need` blocks for run_[i], evicting from the back. False when the
	 * next victim would be run_[i] itself: "No more request to preempt. Cannot schedule
	 * this request." */
	bool GpuScheduler::reserveFor(size_t i, uint64_t need, bool& preempted)
	{
		while (freeBlocks() < need) {
			if (run_.size() - 1 == i) return false;
			preempt(run_.size() - 1);
			preempted = true;
		}
		return true;
	}

	/* "First, schedule the RUNNING requests", in admission order: a decoding one takes a
	 * token of budget and the KV slot for it; one still prefilling takes its next chunk.
	 * Either can fail to get its blocks, and the answer is to evict the youngest running
	 * request and try again -- until the youngest would be this one, at which point the
	 * running loop STOPS (scheduler.py:686-690, `break`, not `continue`). */
	SchedStep GpuScheduler::composeRunning()
	{
		for (size_t i = 0; i < run_.size();) {
			Live& l = run_[i];
			if (l.decoding && l.left == 0) { i++; continue; }        //done; retired at close
			if (pass_used_ + pass_pre_ >= p_.token_budget) break;
			if (l.decoding) {
				//The slot for the token this step computes: prompt + what is out so far.
				const uint64_t want = blocksFor(l.r.input_tokens + l.emitted);
				const uint64_t need = want > l.blocks ? want - l.blocks : 0;
				if (!reserveFor(i, need, pass_preempted_)) {
					/* Alone and still short: a request larger than the whole cache. vLLM
					 * would thrash on it; refusing forever is worse. */
					if (!(i == 0 && run_.size() == 1)) break;
				}
				l.blocks += need;
				pass_dec_.push_back(l.r.id);
				pass_ctx_ += l.ctx;
				pass_used_++;
				i++;
				continue;
			}
			const uint64_t budget_left = p_.token_budget - pass_used_ - pass_pre_;
			const uint64_t take = std::min<uint64_t>(l.todo, budget_left);
			if (take == 0) break;
			const uint64_t total = l.r.input_tokens + l.emitted;
			const uint64_t kv_after = total - (l.todo - take);
			const uint64_t want = blocksFor(kv_after);
			const uint64_t need = want > l.blocks ? want - l.blocks : 0;
			if (!reserveFor(i, need, pass_preempted_)) {
				if (!(i == 0 && run_.size() == 1)) break;
			}
			l.blocks += need;
			l.todo -= take;
			pass_pre_ += take;
			if (l.todo == 0) {
				l.decoding = true;
				l.just_finished_prefill = true;
			}
			progress_.push_back({ l.r.id, kv_after, l.todo == 0 });
			i++;
		}
		return SchedStep::RAN_PASS;
	}

	/* "Next, schedule the WAITING requests" -- unless this pass preempted (scheduler.py:748).
	 * The head of the queue is looked up on every attempt, needs blocks for its hits plus
	 * the chunk it is about to compute, and if it cannot have them the queue stops:
	 * head-of-line, no preemption from here. Admission and the first chunk are one event. */
	SchedStep GpuScheduler::composeWaiting()
	{
		if (pass_preempted_) return SchedStep::RAN_PASS;
		while (!sent_.empty() && (uint64_t)run_.size() < width_) {
			Live& w = sent_.front();
			if (nstep_ < w.eligible_step) break;
			if (pass_used_ + pass_pre_ >= p_.token_budget) break;
			if (!w.lookup_done) {
				pending_id_ = w.r.id;
				pending_at_ = now_ms_;
				return SchedStep::LOOKUP;
			}
			const uint64_t budget_left = p_.token_budget - pass_used_ - pass_pre_;
			const uint64_t take = std::min<uint64_t>(w.todo, budget_left);
			const uint64_t total = w.r.input_tokens + w.emitted;
			const uint64_t kv_after = total - (w.todo - take);
			const uint64_t need = blocksFor(kv_after);
			if (need > freeBlocks()) {
				const uint64_t whole = p_.gpu_kv_tokens / std::max<uint32_t>(1, p_.block_tokens);
				if (!run_.empty() || need <= whole) {
					/* Not this pass. vLLM asks the connector again next time, so the
					 * engine is asked again too -- the cache may have moved meanwhile. */
					if (!w.r.lookup_known) w.lookup_done = false;
					break;
				}
				//Alone and larger than the whole cache: in, rather than deadlock.
			}
			Live l = w;
			sent_.erase(sent_.begin());
			l.blocks = need;
			l.started = true;
			if (l.needs_load) {
				pass_loads_.push_back(l.r.id);
			} else {
				l.load_issued = l.device_known = true;
				l.device_done = now_ms_;
				l.load_ms = 0.0;
			}
			l.todo -= take;
			pass_pre_ += take;
			if (l.todo == 0) {
				l.decoding = true;
				l.just_finished_prefill = true;
			}
			progress_.push_back({ l.r.id, kv_after, l.todo == 0 });
			run_.push_back(l);
			admitted_++;
		}
		return SchedStep::RAN_PASS;
	}

	SchedStep GpuScheduler::StepOnce()
	{
		if (!pass_open_) {
			pass_open_ = true;
			stage_ = Stage::RUNNING;
			pass_preempted_ = false;
			pass_used_ = pass_pre_ = pass_ctx_ = 0;
			pass_dec_.clear();
			pass_loads_.clear();
			progress_.clear();
			pass_start_ = load_clock_ = now_ms_;
			load_cursor_ = 0;
		}
		if (stage_ == Stage::RUNNING) {
			composeRunning();
			stage_ = Stage::WAITING;
		}
		if (stage_ == Stage::WAITING) {
			if (composeWaiting() == SchedStep::LOOKUP) return SchedStep::LOOKUP;
			stage_ = Stage::LOADS;
			if (pass_used_ == 0 && pass_pre_ == 0) {
				/* Nothing ran, and the reasons are not the same reason. */
				pass_open_ = false;
				const size_t before = run_.size();
				for (size_t i = run_.size(); i-- > 0;) {
					if (run_[i].decoding && run_[i].left == 0) {
						finished_.push_back(run_[i].r.id);
						load_ms_[run_[i].r.id] = run_[i].load_ms;
						preemptions_of_[run_[i].r.id] = run_[i].preemptions;
						run_.erase(run_.begin() + (long)i);
					}
				}
				if (run_.size() != before) return SchedStep::DRAINED;
				/* Only the pipeline is holding things up, and an idle engine has no pass
				 * in flight to wait for: advance the pass index without the clock. */
				if (!sent_.empty() && nstep_ < sent_.front().eligible_step) {
					nstep_++;
					return SchedStep::PIPELINE;
				}
				return SchedStep::DONE;
			}
		}

		/* start_load_kv(): the newly scheduled requests' restores, one request after
		 * another, on the engine thread, before the forward pass. For each: the device
		 * lands its reads (issued when the connector reaches it), then the copy into the
		 * paged cache at connector_ms_per_chunk. The pass waits for all of it. */
		while (load_cursor_ < pass_loads_.size()) {
			Live* l = find(pass_loads_[load_cursor_]);
			if (!l) { load_cursor_++; continue; }
			if (!l->load_issued) {
				if (l->r.lookup_known) {
					//A CSV replay: the storage time stands in for the device.
					l->load_issued = l->device_known = true;
					l->device_done = load_clock_ + l->r.storage_ms;
				} else {
					pending_id_ = l->r.id;
					pending_at_ = load_clock_;
					return SchedStep::LOAD;
				}
			}
			/* A restore the device has not finished. The caller must let the simulator
			 * run; inventing a time here is exactly what the open loop does wrong. */
			if (!l->device_known) return SchedStep::BLOCKED;
			const double copy = (double)l->r.restored_chunks * p_.connector_ms_per_chunk;
			const double landed = std::max(l->device_done, load_clock_);
			l->load_ms = landed - load_clock_ + copy;
			load_clock_ = landed + copy;
			load_cursor_++;
		}
		return closePass();
	}

	//One forward pass over the mixture, after the loads.
	SchedStep GpuScheduler::closePass()
	{
		const double step_ms = p_.decode_base_ms
			+ p_.decode_ms_per_1k * (double)pass_ctx_ / 1000.0
			+ (double)pass_pre_ / p_.prefill_tokens_per_s * 1000.0;
		const double end = load_clock_ + step_ms;
		/* What every request in the pass waited: the loads AND the pass. This is the
		 * inter-token gap a decoding request measures, and the tail of TPOT lives here.
		 * Summed in this order so a pass with no loads records step_ms EXACTLY -- as
		 * (end - start) it would carry the absolute clock's rounding, and two runs that
		 * differ only in when a pass happened would disagree in the last bit. */
		const double gap = (load_clock_ - pass_start_) + step_ms;
		now_ms_ = std::max(now_ms_, end);
		nstep_++;

		for (Live& l : run_) {
			if (!l.just_finished_prefill) continue;
			l.just_finished_prefill = false;
			if (l.emitted == 0) {
				ttft_ms_[l.r.id] = now_ms_ - l.sent;   //from SEND, as the driver measures it
			} else {
				/* Back from preemption: this token follows the last one it emitted before
				 * it was evicted, and the driver sees one long interval. */
				steps_ms_[l.r.id].push_back(now_ms_ - l.last_token_ms);
				if (l.left > 0) l.left -= 1;
			}
			l.emitted += 1;
			l.ctx = l.r.input_tokens + l.emitted - 1;
			l.last_token_ms = now_ms_;
		}
		for (uint64_t id : pass_dec_) {
			Live* l = find(id);
			if (!l) continue;
			steps_ms_[id].push_back(gap);
			l->ctx += 1;
			l->left -= 1;
			l->emitted += 1;
			l->last_token_ms = now_ms_;
		}
		for (size_t i = run_.size(); i-- > 0;) {
			if (run_[i].decoding && run_[i].left == 0) {
				finished_.push_back(run_[i].r.id);
				load_ms_[run_[i].r.id] = run_[i].load_ms;
				preemptions_of_[run_[i].r.id] = run_[i].preemptions;
				run_.erase(run_.begin() + (long)i);
			}
		}
		pass_open_ = false;
		return SchedStep::RAN_PASS;
	}

	/* For an event-driven caller. Anything the scheduler can do, it can do NOW: there is
	 * no state in which it waits for a time it already knows. -1 means idle, or blocked on
	 * a load the device has not completed -- see the header on why not 0. */
	time_ns_t GpuScheduler::NextEventTime() const
	{
		if (sent_.empty() && run_.empty()) return -1;
		if (pass_open_ && stage_ == Stage::LOADS && load_cursor_ < pass_loads_.size()) {
			for (const Live& l : run_) {
				if (l.r.id != pass_loads_[load_cursor_]) continue;
				if (l.load_issued && !l.device_known && !l.r.lookup_known) return -1;
				break;
			}
		}
		return (time_ns_t)llround(now_ms_ * 1e6);
	}

	std::vector<uint64_t> GpuScheduler::TakeFinished()
	{
		std::vector<uint64_t> out;
		out.swap(finished_);
		return out;
	}

	std::vector<PrefillProgress> GpuScheduler::TakePrefillProgress()
	{
		std::vector<PrefillProgress> out;
		out.swap(progress_);
		return out;
	}

	double GpuScheduler::TtftMs(uint64_t id) const
	{
		auto it = ttft_ms_.find(id);
		return it == ttft_ms_.end() ? -1.0 : it->second;
	}

	double GpuScheduler::LoadMs(uint64_t id) const
	{
		for (const Live& l : run_) if (l.r.id == id) return l.load_ms;
		auto it = load_ms_.find(id);
		return it == load_ms_.end() ? -1.0 : it->second;
	}

	uint32_t GpuScheduler::PreemptionsOf(uint64_t id) const
	{
		for (const Live& l : run_) if (l.r.id == id) return l.preemptions;
		for (const Live& l : sent_) if (l.r.id == id) return l.preemptions;
		auto it = preemptions_of_.find(id);
		return it == preemptions_of_.end() ? 0 : it->second;
	}

	const GpuSchedRequest* GpuScheduler::Request(uint64_t id) const
	{
		auto it = seen_.find(id);
		return it == seen_.end() ? nullptr : &it->second;
	}

	const std::vector<double>* GpuScheduler::StepsMs(uint64_t id) const
	{
		auto it = steps_ms_.find(id);
		return it == steps_ms_.end() ? nullptr : &it->second;
	}
}
