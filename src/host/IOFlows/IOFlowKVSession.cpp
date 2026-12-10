#include "IOFlowKVSession.h"

#include <climits>
#include <stdexcept>
#include <string>

#include "../../sim/Engine.h"
#include "ASCII_Trace_Definition.h"

namespace Host_Components
{
	IOFlowKVSession::IOFlowKVSession(const sim_object_id_type& name,
		uint16_t flow_id, LHA_type start_lsa_on_device, LHA_type end_lsa_on_device,
		uint16_t io_queue_id, uint16_t nvme_submission_queue_size, uint16_t nvme_completion_queue_size,
		IOFlowPriorityClass::Priority priority_class, double initial_occupancy_ratio,
		unsigned int session_slot_index, unsigned int active_session_slots,
		unsigned int layers_per_session, unsigned int requests_per_layer,
		unsigned int request_size_sectors, unsigned int max_outstanding_requests,
		sim_time_type compute_interval_nano_sec, sim_time_type first_wave_start_nano_sec,
		sim_time_type wave_interval_nano_sec, unsigned int wave_count,
		unsigned int address_layout_seed,
		const std::string& record_path_prefix, const std::string& capture_path_prefix,
		HostInterface_Types SSD_device_type, Communication_Components::PCIeRootComplex* pcie_root_complex,
		SATAHBA* sata_hba, bool enabled_logging, sim_time_type logging_period,
		std::string logging_file_path, uint16_t fdpReclaimGroupIdentifier, uint16_t fdpPlacementHandle,
		int printPlaceHolder, ConsolePrint* consolePrint,
		Host_Completion_Check_Mode host_completion_check_mode, sim_time_type host_completion_check_delay,
		sim_time_type host_request_submission_delay)
		: IOFlowBase(name, flow_id, start_lsa_on_device, end_lsa_on_device, io_queue_id,
			nvme_submission_queue_size, nvme_completion_queue_size, priority_class,
			/*stop_time*/ 0, initial_occupancy_ratio,
			/*total_requests_to_be_generated*/ layers_per_session * requests_per_layer * wave_count,
			SSD_device_type, pcie_root_complex, sata_hba, enabled_logging, logging_period,
			logging_file_path, fdpReclaimGroupIdentifier, fdpPlacementHandle, printPlaceHolder,
			consolePrint, host_completion_check_mode, host_completion_check_delay,
			host_request_submission_delay),
		session_slot_index_(session_slot_index), active_session_slots_(active_session_slots),
		layers_per_session_(layers_per_session), requests_per_layer_(requests_per_layer),
		request_size_sectors_(request_size_sectors), max_outstanding_requests_(max_outstanding_requests),
		compute_interval_(compute_interval_nano_sec), first_wave_start_(first_wave_start_nano_sec),
		wave_interval_(wave_interval_nano_sec), wave_count_(wave_count),
		address_layout_seed_(address_layout_seed),
		session_active_(false), wave_id_(0), logical_session_id_(0), prefix_base_(0),
		layer_id_(0), next_request_in_layer_(0), completed_in_layer_(0), outstanding_(0),
		waiting_for_compute_(false), session_arrival_(0), layer_issue_time_(0),
		layer_first_completion_(0), layer_last_completion_(0), compute_start_(0), last_ttft_(0),
		record_path_prefix_(record_path_prefix), capture_path_prefix_(capture_path_prefix)
	{
	}

	IOFlowKVSession::~IOFlowKVSession()
	{
		if (request_records_.is_open()) request_records_.close();
		if (layer_records_.is_open()) layer_records_.close();
		if (session_records_.is_open()) session_records_.close();
		if (capture_trace_.is_open()) capture_trace_.close();
		if (capture_sidecar_.is_open()) capture_sidecar_.close();
	}

	// ---------------------------------------------------------------------------
	// Addressing.  Pure functions of the logical session id and the geometry, so a
	// test, the capture tool and the flow itself cannot drift apart.
	// ---------------------------------------------------------------------------

	LHA_type IOFlowKVSession::PrefixSizeInSectors(unsigned int layers_per_session,
		unsigned int requests_per_layer, unsigned int request_size_sectors)
	{
		return (LHA_type)layers_per_session * requests_per_layer * request_size_sectors;
	}

	unsigned int IOFlowKVSession::PrefixCapacity(LHA_type range_start, LHA_type range_end,
		LHA_type prefix_sectors)
	{
		if (prefix_sectors == 0 || range_end <= range_start) return 0;
		return (unsigned int)((range_end - range_start + 1) / prefix_sectors);
	}

	namespace {
	// A fixed-point scramble, so that seeds 1, 2, 3 do not give layouts that are
	// near-translations of one another.  It is the finalizer of splitmix64: cheap,
	// deterministic, and with no state to carry between calls.
	uint64_t ScrambleSeed(uint64_t x)
	{
		x += 0x9E3779B97F4A7C15ULL;
		x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
		x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
		return x ^ (x >> 31);
	}

	unsigned int GreatestCommonDivisor(unsigned int a, unsigned int b)
	{
		while (b != 0) { const unsigned int t = a % b; a = b; b = t; }
		return a;
	}
	} // namespace

	unsigned int IOFlowKVSession::LayoutMultiplier(unsigned int address_layout_seed, unsigned int capacity)
	{
		// Seed 0 is the identity layout: the sequential mapping this flow used
		// before the seed existed, kept so that an unseeded run is unchanged.
		if (address_layout_seed == 0 || capacity <= 2) {
			return 1;
		}
		// Walk upward from a scrambled starting point to the first multiplier
		// coprime with the pool size.  Coprimality is what makes the mapping a
		// permutation rather than a draw that can put two sessions on one prefix.
		unsigned int candidate = (unsigned int)(ScrambleSeed(2ULL * address_layout_seed) % capacity);
		for (unsigned int step = 0; step < capacity; step++) {
			const unsigned int a = ((candidate + step) % capacity);
			if (a != 0 && GreatestCommonDivisor(a, capacity) == 1) {
				return a;
			}
		}
		return 1;   // unreachable for capacity >= 1, since gcd(1, P) == 1
	}

	unsigned int IOFlowKVSession::LayoutOffset(unsigned int address_layout_seed, unsigned int capacity)
	{
		if (address_layout_seed == 0 || capacity == 0) {
			return 0;
		}
		return (unsigned int)(ScrambleSeed(2ULL * address_layout_seed + 1) % capacity);
	}

	// The affine permutation of the prefix pool, as a pure function of
	// (session, pool size, seed).  The modulus here is what makes the map a
	// permutation of [0, capacity) - it is the function's domain, not a capacity
	// policy - so this deliberately still answers for a session id at or beyond
	// the pool: `PrefixIndex(s + P) == PrefixIndex(s)`, which is the cycle the
	// layout tests assert.
	//
	// Whether a run is ALLOWED to reach that far is decided above, in
	// PrefixBaseLba and ValidateSimulationConfig, because that is an address-space
	// question rather than an arithmetic one.
	unsigned int IOFlowKVSession::PrefixIndex(unsigned int logical_session_id, unsigned int capacity,
		unsigned int address_layout_seed)
	{
		if (capacity == 0) {
			throw std::out_of_range("IOFlowKVSession: the prefix pool is empty.");
		}
		const uint64_t a = LayoutMultiplier(address_layout_seed, capacity);
		const uint64_t b = LayoutOffset(address_layout_seed, capacity);
		// 64-bit arithmetic before the modulus: a and the session id are both
		// bounded by the pool size and the session count, but their product is not.
		return (unsigned int)((a * (uint64_t)logical_session_id + b) % (uint64_t)capacity);
	}

	LHA_type IOFlowKVSession::PrefixBaseLba(LHA_type range_start, LHA_type range_end,
		unsigned int logical_session_id, LHA_type prefix_sectors,
		unsigned int address_layout_seed)
	{
		const unsigned int capacity = PrefixCapacity(range_start, range_end, prefix_sectors);
		if (capacity == 0) {
			throw std::out_of_range("IOFlowKVSession: the logical address range cannot hold one "
				"prefix of " + std::to_string(prefix_sectors) + " sectors.");
		}
		// EXHAUSTION IS A FAILURE, NOT A WRAP.
		//
		// This used to return PrefixIndex(id, capacity, seed) * prefix_sectors for
		// ANY id, so logical session `capacity` silently received the same base LBA
		// as logical session 0 - two unrelated sessions reading and writing the same
		// blocks, with nothing in the run to say so.  ValidateSimulationConfig
		// printed a warning and the run continued.  A warning is not a safeguard in
		// a batch campaign, and the numbers that come out of an aliased run look
		// entirely plausible.
		//
		// Distinct prefixes may only share storage when the workload's own prefix
		// identity says they are the same prefix.  Running out of configured address
		// space is not such a reason, so it fails here instead - before any LBA is
		// handed out, and therefore before any transaction is issued against a
		// mapping that would be wrong.
		if (logical_session_id >= capacity) {
			throw std::out_of_range("IOFlowKVSession: the configured KV address space is exhausted. "
				"Logical session " + std::to_string(logical_session_id) + " needs prefix "
				+ std::to_string(logical_session_id) + " of a pool that holds only "
				+ std::to_string(capacity) + " (range " + std::to_string(range_start) + ".."
				+ std::to_string(range_end) + " sectors, one prefix is "
				+ std::to_string(prefix_sectors) + " sectors). Distinct sessions must not share "
				"prefixes: enlarge the address range, reduce Wave_Count x Active_Session_Slots, "
				"or reduce the per-session geometry.");
		}
		// Because the mapping is a permutation, the `capacity` admissible logical
		// sessions occupy every prefix exactly once, and no two of them overlap.
		return range_start + (LHA_type)PrefixIndex(logical_session_id, capacity, address_layout_seed)
			* prefix_sectors;
	}

	LHA_type IOFlowKVSession::RequestLba(LHA_type prefix_base, unsigned int layer_id,
		unsigned int request_id, unsigned int requests_per_layer, unsigned int request_size_sectors)
	{
		return prefix_base
			+ (LHA_type)layer_id * requests_per_layer * request_size_sectors
			+ (LHA_type)request_id * request_size_sectors;
	}

	// ---------------------------------------------------------------------------

	void IOFlowKVSession::openOutputs()
	{
		if (!record_path_prefix_.empty()) {
			request_records_.open(record_path_prefix_ + ".requests.csv", std::ofstream::out);
			request_records_ << "slot,wave_id,logical_session_id,prefix_base_lba,layer_id,request_id,"
				<< "lba,size_bytes,issue_time_ns,completion_time_ns\n";
			layer_records_.open(record_path_prefix_ + ".layers.csv", std::ofstream::out);
			layer_records_ << "slot,wave_id,logical_session_id,layer_id,layer_issue_time_ns,"
				<< "first_completion_ns,last_completion_ns,layer_service_time_ns,"
				<< "compute_start_ns,compute_end_ns\n";
			session_records_.open(record_path_prefix_ + ".sessions.csv", std::ofstream::out);
			session_records_ << "slot,wave_id,logical_session_id,address_layout_seed,prefix_base_lba,"
				<< "arrival_time_ns,final_layer_completion_ns,ttft_ns\n";
		}
		if (!capture_path_prefix_.empty()) {
			// The existing five-column ASCII trace format, so IOFlowTraceBased can
			// replay it with no new parser: time device address size type.
			capture_trace_.open(capture_path_prefix_ + ".trace", std::ofstream::out);
			// Identity that the trace format has no room for travels beside it.
			capture_sidecar_.open(capture_path_prefix_ + ".sidecar.csv", std::ofstream::out);
			capture_sidecar_ << "line_no,slot,wave_id,logical_session_id,layer_id,request_id,"
				<< "absolute_issue_time_ns,relative_issue_time_ns,session_arrival_ns,lba,size_sectors\n";
		}
	}

	void IOFlowKVSession::StartSimulation()
	{
		IOFlowBase::StartSimulation();
		openOutputs();
		// Every wave start is scheduled up front.  Nothing in the completion path
		// can move these events, which is what makes the arrivals exogenous.
		for (unsigned int wave = 0; wave < wave_count_; wave++) {
			Simulator->RegisterSimEvent(first_wave_start_ + (sim_time_type)wave * wave_interval_,
				this, (void*)(intptr_t)wave, static_cast<int>(KVEvent::WAVE_START));
		}
	}

	void IOFlowKVSession::ValidateSimulationConfig()
	{
		/* A5.3 F-1.  THE SLOT GEOMETRY DECIDES WHO OWNS WHICH PREFIX.
		 *
		 * logical_session_id = wave * active_session_slots + session_slot_index, and the
		 * prefix map is a permutation of that id, so distinct (wave, slot) pairs occupy
		 * distinct prefixes ONLY while the index is inside the declared slot count.  It was
		 * never checked.  With Active_Session_Slots 0 the id collapses to the slot index and
		 * every wave of a slot reused one prefix; with an index at or past the count two
		 * concurrently active sessions landed on the same base LBA -- measured, two flows
		 * both reporting logical session 1 at prefix 2048 and issuing 32 of 32 identical
		 * LBAs, exit 0, no diagnostic.  Refused here, before any address is generated.
		 * Invalid geometry is never clamped, wrapped or remapped: a run that asked for a
		 * layout the model cannot express must not quietly get a different one. */
		if (active_session_slots_ == 0) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": Active_Session_Slots is zero. Every wave "
				"of this slot would resolve to logical session " << session_slot_index_
				<< " and reuse one prefix, so distinct sessions would share blocks.")
		}
		if (session_slot_index_ >= active_session_slots_) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": Session_Slot_Index " << session_slot_index_
				<< " is outside [0, " << active_session_slots_ << "). Slot indices must be "
				"distinct positions within the declared slot count, or two slots resolve to the "
				"same logical session and read the same prefix.")
		}
		/* The id is derived, so the derivation is checked too rather than only its inputs:
		 * wave_count * active_session_slots is the exclusive upper bound on every id this
		 * flow will produce, and it is computed in unsigned int. */
		if (wave_count_ != 0 && active_session_slots_ > UINT_MAX / wave_count_) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": Wave_Count " << wave_count_ << " x "
				"Active_Session_Slots " << active_session_slots_ << " overflows the logical "
				"session id space.")
		}
		if (layers_per_session_ == 0 || requests_per_layer_ == 0 || request_size_sectors_ == 0) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": layers, requests per layer and request size "
				"must all be greater than zero.")
		}
		if (max_outstanding_requests_ == 0) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": the per-session queue depth must be at least one.")
		}
		if (wave_count_ > 1 && wave_interval_ == 0) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": more than one wave was requested but the wave "
				"interval is zero, so every wave would start at the same instant.")
		}
		const LHA_type prefix = PrefixSizeInSectors(layers_per_session_, requests_per_layer_, request_size_sectors_);
		const unsigned int capacity = PrefixCapacity(start_lsa_on_device, end_lsa_on_device, prefix);
		const unsigned int needed = wave_count_ * active_session_slots_;
		if (capacity == 0) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": the logical address range holds no whole prefix. "
				"One prefix is " << prefix << " sectors; the range is "
				<< (end_lsa_on_device - start_lsa_on_device + 1) << " sectors.")
		}
		if (needed > capacity) {
			// REFUSED, not warned about.  This was a PRINT_MESSAGE warning and the run
			// continued, which meant a configuration asking for more prefixes than the
			// address range holds produced a run in which unrelated logical sessions
			// read and wrote the same blocks.  Nothing downstream could detect it: the
			// records, the metrics and the result XML all look ordinary.
			//
			// A warning is not a safeguard in a batch campaign, and this one sat
			// upstream of every number the experiment reports, so it is now a hard
			// failure at configuration time - before the first wave is scheduled.
			PRINT_ERROR("IOFlowKVSession " << ID() << ": the configured KV address space is "
				"exhausted. This run needs " << needed << " distinct prefixes ("
				<< wave_count_ << " waves x " << active_session_slots_ << " slots) but the "
				"address range " << start_lsa_on_device << ".." << end_lsa_on_device
				<< " holds only " << capacity << " prefixes of " << prefix << " sectors each. "
				"Distinct sessions must not share prefixes: enlarge the address range, reduce "
				"Wave_Count x Active_Session_Slots, or reduce Layers_Per_Session x "
				"Requests_Per_Layer x Request_Size_Sectors.")
		}
	}

	// ---------------------------------------------------------------------------
	// Session and layer state machine
	// ---------------------------------------------------------------------------

	void IOFlowKVSession::beginWave(unsigned int wave_id)
	{
		/* A5.3 F-2.  The arrival is still exogenous: it is NOT delayed to wait for the
		 * slot.  It is held only for the instant it arrived in, and admitted if the slot
		 * frees within that same instant; once simulated time moves past it with the slot
		 * still busy, the wave is a genuine overlap and the run fails as before. */
		if (session_active_) {
			pending_waves_.emplace_back(Simulator->Time(), wave_id);
			return;
		}
		startSession(wave_id);
	}

	void IOFlowKVSession::admitPendingWave()
	{
		if (session_active_ || pending_waves_.empty()) return;
		if (pending_waves_.front().first > Simulator->Time()) return;
		const unsigned int wave_id = pending_waves_.front().second;
		pending_waves_.pop_front();
		startSession(wave_id);
	}

	void IOFlowKVSession::requirePendingWaveStillAdmissible()
	{
		if (pending_waves_.empty()) return;
		const sim_time_type arrived_at = pending_waves_.front().first;
		if (!session_active_ || Simulator->Time() <= arrived_at) return;
		/* The slot did not free within the instant the wave arrived in.  An active session
		 * always has either outstanding reads or a pending compute event, so this flow is
		 * guaranteed a later event at which to say so -- no end-of-timestamp engine hook is
		 * needed to reach this point. */
		PRINT_ERROR("IOFlowKVSession " << ID() << ": wave " << pending_waves_.front().second
			<< " arrived at " << arrived_at << " ns while logical session " << logical_session_id_
			<< " was still active in this slot (layer " << layer_id_ << ", " << outstanding_
			<< " outstanding, " << completed_in_layer_ << "/" << requests_per_layer_
			<< " completed) and the slot had not freed by " << Simulator->Time()
			<< " ns. The wave interval is too short for this configuration. Increase it "
			"rather than letting arrivals wait for completions.")
	}

	void IOFlowKVSession::startSession(unsigned int wave_id)
	{
		wave_id_ = wave_id;
		logical_session_id_ = wave_id * active_session_slots_ + session_slot_index_;
		/* A5.3 F-1, the derived half.  ValidateSimulationConfig refused the geometry that
		 * could make this wrong, so reaching it means the geometry changed after validation.
		 * Stated rather than assumed, because the consequence is silent prefix sharing. */
		if (active_session_slots_ == 0 || session_slot_index_ >= active_session_slots_) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": slot geometry became invalid at wave "
				<< wave_id << " (index " << session_slot_index_ << ", slots "
				<< active_session_slots_ << ").")
		}
		// PrefixBaseLba reports an exhausted address space by throwing, which is the
		// right contract for a pure function a test or a tool calls directly.  Inside
		// the simulation it must not be an uncaught exception: it is raised from a
		// SimEvent handler, so it would unwind through the engine and terminate the
		// process with no MQSim diagnostic and a half-written set of record files.
		// Converted here to the same controlled failure every other invalid
		// configuration in this flow produces.  ValidateSimulationConfig should have
		// refused the run long before this, so reaching it means the geometry changed
		// after validation - and that is worth saying explicitly rather than aborting.
		try {
			prefix_base_ = PrefixBaseLba(start_lsa_on_device, end_lsa_on_device, logical_session_id_,
				PrefixSizeInSectors(layers_per_session_, requests_per_layer_, request_size_sectors_),
				address_layout_seed_);
		} catch (const std::exception& error) {
			PRINT_ERROR("IOFlowKVSession " << ID() << ": wave " << wave_id << " could not be placed: "
				<< error.what())
		}
		session_arrival_ = Simulator->Time();
		session_active_ = true;
		layer_id_ = 0;
		beginLayer();
	}

	void IOFlowKVSession::beginLayer()
	{
		next_request_in_layer_ = 0;
		completed_in_layer_ = 0;
		layer_first_completion_ = 0;
		layer_last_completion_ = 0;
		layer_issue_time_ = Simulator->Time();
		waiting_for_compute_ = false;
		fillLayerQueue();
	}

	HostIORequest* IOFlowKVSession::makeLayerRequest(unsigned int request_id)
	{
		HostIORequest* request = new HostIORequest;
		request->Arrival_time = Simulator->Time();
		request->Type = Host_IO_Request_Type::READ;   // the workload is read only
		request->Start_LBA = RequestLba(prefix_base_, layer_id_, request_id,
			requests_per_layer_, request_size_sectors_);
		request->LBA_count = request_size_sectors_;
		request->Source_flow_id = flow_id;
		request->Placement_Identifier.Reclaim_Group_Identifier = 0;
		request->Placement_Identifier.placementHandle = 0;
		request_ids_[request] = request_id;

		// The base class's generated-request counters are what the results file
		// reports as Request_Count, IOPS and Bandwidth.  Left unincremented they
		// made every closed-loop run report zero requests and zero IOPS while its
		// own records showed the reads completing.
		const unsigned int generated_index = STAT_generated_request_count;
		STAT_generated_request_count++;
		STAT_generated_read_request_count++;

		if (capture_trace_.is_open()) {
			const sim_time_type now = Simulator->Time();
			capture_trace_ << now << ASCIILineDelimiter << 0 << ASCIILineDelimiter
				<< request->Start_LBA << ASCIILineDelimiter << request->LBA_count
				<< ASCIILineDelimiter << ASCIITraceReadCode << "\n";
			capture_sidecar_ << generated_index << "," << session_slot_index_ << ","
				<< wave_id_ << "," << logical_session_id_ << "," << layer_id_ << "," << request_id
				<< "," << now << "," << (now - session_arrival_) << "," << session_arrival_ << ","
				<< request->Start_LBA << "," << request->LBA_count << "\n";
		}
		return request;
	}

	void IOFlowKVSession::fillLayerQueue()
	{
		// Hold at most the configured per-session depth outstanding, refilling from
		// the layer's remaining requests as completions arrive.
		while (outstanding_ < max_outstanding_requests_ && next_request_in_layer_ < requests_per_layer_) {
			HostIORequest* request = makeLayerRequest(next_request_in_layer_);
			next_request_in_layer_++;
			outstanding_++;
			submitIoRequest(request);
		}
	}

	void IOFlowKVSession::finishLayer()
	{
		if (layer_records_.is_open()) {
			layer_records_ << session_slot_index_ << "," << wave_id_ << "," << logical_session_id_
				<< "," << layer_id_ << "," << layer_issue_time_ << "," << layer_first_completion_
				<< "," << layer_last_completion_ << ","
				<< (layer_last_completion_ - layer_issue_time_) << ","
				<< layer_last_completion_ << "," << (layer_last_completion_ + compute_interval_) << "\n";
		}
		// The compute interval is simulated time on this flow alone: it registers an
		// event on itself and touches no storage resource.
		compute_start_ = Simulator->Time();
		waiting_for_compute_ = true;
		Simulator->RegisterSimEvent(Simulator->Time() + compute_interval_, this, nullptr,
			static_cast<int>(KVEvent::COMPUTE_DONE));
	}

	void IOFlowKVSession::finishSession()
	{
		// TTFT is the final layer's last completion plus the final compute interval.
		last_ttft_ = Simulator->Time() - session_arrival_;
		if (session_records_.is_open()) {
			session_records_ << session_slot_index_ << "," << wave_id_ << "," << logical_session_id_
				<< "," << address_layout_seed_ << "," << prefix_base_ << "," << session_arrival_
				<< "," << layer_last_completion_ << "," << last_ttft_ << "\n";
			session_records_.flush();
		}
		session_active_ = false;
		//The slot is free as of this instant: a wave that arrived in it is admissible now.
		admitPendingWave();
	}

	void IOFlowKVSession::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		switch (static_cast<KVEvent>(event->Type)) {
		case KVEvent::WAVE_START:
			beginWave((unsigned int)(intptr_t)event->Parameters);
			break;
		case KVEvent::COMPUTE_DONE:
			/* Checked BEFORE the session is allowed to finish: a wave held from an earlier
			 * instant must fail rather than be admitted by a release that came too late. */
			requirePendingWaveStillAdmissible();
			waiting_for_compute_ = false;
			if (layer_id_ + 1 < layers_per_session_) {
				layer_id_++;
				beginLayer();
			} else {
				finishSession();
			}
			break;
		default:
			// The base class schedules DELAYED_REQUEST_READY when a host submission
			// delay is configured; honour it so that knob keeps working here.
			if (event->Type == static_cast<int>(IOFlowEventTypes::DELAYED_REQUEST_READY)) {
				submitIoRequestImmediate((HostIORequest*)event->Parameters);
			} else if (event->Type == static_cast<int>(IOFlowEventTypes::DELAYED_COMPLETION_READY)) {
				// Likewise a completion entry the host has not consumed yet.
				HandleDelayedCompletion(event);
			}
			break;
		}
	}

	void IOFlowKVSession::nvmeConsumeIoRequest(CompletionQueueEntry* cqe)
	{
		// Recover the request before the base class erases it, so the completion can
		// be attributed to its layer slot and written out.
		HostIORequest* request = findOutstandingRequest(cqe->Command_Identifier);
	/* findOutstandingRequest, not operator[]: an identifier that names no
	 * outstanding request would otherwise be INSERTED as a null entry here, and
	 * the base class would then find that entry and dereference it.  A nullptr
	 * simply means the completion is not one this flow is tracking; the base
	 * class makes the final judgement and diagnoses it. */
		unsigned int request_id = 0;
		LHA_type lba = 0;
		unsigned int sectors = 0;
		sim_time_type issued = 0;
		if (request != nullptr) {
			auto found = request_ids_.find(request);
			if (found != request_ids_.end()) {
				request_id = found->second;
				request_ids_.erase(found);
			}
			lba = request->Start_LBA;
			sectors = request->LBA_count;
			issued = request->Arrival_time;
		}

		// The base class owns the request's statistics and its lifetime.
		IOFlowBase::nvmeConsumeIoRequest(cqe);
		// Tell the device the completion-queue entry has been consumed.  Omitting
		// this leaves the device's view of the queue head at zero, so its completion
		// queue fills once and never recycles: on the SplitFTL path, which refuses
		// to post into a full queue, the run goes quiet after exactly
		// (completion queue size - 1) requests per flow and reports success.
		IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail();

		finalizeCompletion(request_id, lba, sectors, issued);
	}

	void IOFlowKVSession::sataConsumeIoRequest(HostIORequest* request)
	{
		/* SATA hands the request pointer directly -- no CQE/command-id lookup
		 * needed, unlike the NVMe path above. Fields are still captured BEFORE
		 * delegating to the base class, which deletes `request`. SATAHBA has
		 * already advanced the NCQ completion head and recycled the command
		 * identifier unconditionally before calling here (see SATAHBA.cpp), so
		 * there is no equivalent of nVMeUpdateAndSubmitCompletionQueueTail to call
		 * on this path. */
		unsigned int request_id = 0;
		LHA_type lba = 0;
		unsigned int sectors = 0;
		sim_time_type issued = 0;
		if (request != nullptr) {
			auto found = request_ids_.find(request);
			if (found != request_ids_.end()) {
				request_id = found->second;
				request_ids_.erase(found);
			}
			lba = request->Start_LBA;
			sectors = request->LBA_count;
			issued = request->Arrival_time;
		}

		IOFlowBase::sataConsumeIoRequest(request);

		finalizeCompletion(request_id, lba, sectors, issued);
	}

	void IOFlowKVSession::finalizeCompletion(unsigned int request_id, LHA_type lba, unsigned int sectors, sim_time_type issued)
	{
		const sim_time_type now = Simulator->Time();
		if (request_records_.is_open()) {
			request_records_ << session_slot_index_ << "," << wave_id_ << "," << logical_session_id_
				<< "," << prefix_base_ << "," << layer_id_ << "," << request_id << "," << lba << ","
				<< (sectors * SECTOR_SIZE_IN_BYTE) << "," << issued << "," << now << "\n";
		}

		//A5.3 F-2: time has moved on; a wave still held from an earlier instant is an overlap.
		requirePendingWaveStillAdmissible();
		if (!session_active_) {
			//The slot may have freed in this instant; a wave that arrived in it goes now.
			admitPendingWave();
			return;
		}
		if (outstanding_ > 0) outstanding_--;
		completed_in_layer_++;
		if (layer_first_completion_ == 0) layer_first_completion_ = now;
		layer_last_completion_ = now;

		if (completed_in_layer_ < requests_per_layer_) {
			fillLayerQueue();     // refill only; the layer is not finished
		} else {
			finishLayer();        // every read of this layer is done
		}
	}

	HostIORequest* IOFlowKVSession::GenerateNextRequest()
	{
		// Requests are produced by the layer state machine, never pulled by the base
		// class, so this is deliberately inert.
		return nullptr;
	}

	void IOFlowKVSession::GetStatistics(Utils::WorkloadStatistics& stats)
	{
		stats.Type = Utils::Workload_Type::SYNTHETIC;
		stats.generate_aligned_addresses = true;
		stats.alignment_value = request_size_sectors_;
		stats.Stream_id = flow_id;
		stats.Initial_occupancy_ratio = initial_occupancy_ratio;
		stats.Replay_no = 1;
		stats.Read_ratio = 1.0;                      // read only
		stats.random_request_type_generator_seed = 0;
		stats.Address_distribution_type = Utils::Address_Distribution_Type::RANDOM_UNIFORM;
		stats.Ratio_of_hot_addresses_to_whole_working_set = 0;
		stats.random_address_generator_seed = 0;
		stats.Min_LHA = start_lsa_on_device;
		stats.Max_LHA = end_lsa_on_device;
		stats.Request_size_distribution_type = Utils::Request_Size_Distribution_Type::FIXED;
		stats.Average_request_size_sector = request_size_sectors_;
		stats.STDEV_reuqest_size = 0;
		stats.generator_type = Utils::Request_Generator_Type::QUEUE_DEPTH;
		stats.Request_queue_depth = max_outstanding_requests_;
		stats.Working_set_ratio = 1.0;
		stats.Total_generated_requests = layers_per_session_ * requests_per_layer_ * wave_count_;
	}
}
