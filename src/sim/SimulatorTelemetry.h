#ifndef SIMULATOR_TELEMETRY_H
#define SIMULATOR_TELEMETRY_H

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "Sim_Defs.h"

// Optional, observational-only simulator progress telemetry.
//
// Disabled by default and for ordinary production execution: the entire
// mechanism is gated behind the MQSIM_TELEMETRY_FILE environment variable,
// checked exactly ONCE per simulation run (at construction, which
// Engine::StartSimulation does once per call, never per event). When unset
// (the default -- including every existing reference/qualification run),
// every per-event cost is a single cheap boolean check: no clock read, no
// file I/O, no new random-number draw, no change to event ordering or
// _sim_time, no change to any numerical result.
//
// When set, a small, atomic (write-to-a-temp-file-then-rename), single-line
// snapshot is written to that path at most once per second, sampled via a
// cheap event-count modulus rather than a wall-clock read on every event
// (kSamplePeriod events must elapse AND at least a second of wall-clock
// time, so a fast-dispatching simulation does not turn this into a hot
// file-write loop). This is a SEPARATE file from stdout/stderr and from any
// numerical result artifact: a test runner that wants it polls that path;
// nothing that currently reads MQSim's own stdout/stderr is affected, and
// no production output file's format or content changes.
//
// SCOPE.  processed_events/simulated_time_ns were wired first, with host I/O
// submitted/completed counts added afterward (Engine previously
// had no aggregate accessor across however many IOFlows were registered).
// Those counts are wired in -- NOT by instrumenting IOFlowBase/IOFlowKvGen/
// IOFlowMoe/etc. further (they already track exactly the right thing: see
// IOFlowBase::GetGeneratedRequestCount()/GetServicedRequestCount(), already
// correctly scoped to logical host requests -- deduplicated across internal
// request splitting, excluding preconditioning [a wholly separate code path,
// FTL::PerformPrecondition, that never touches these counters at all] and
// excluding ZNS's scripted zone-management commands [which never increment
// GetGeneratedRequestCount() either, confirmed by main.cpp's own P6 comment]).
// Engine.cpp's dispatch loop already walks every registered SimObject
// (_ObjectRegistrationOrder) elsewhere in StartSimulation(); this class is
// handed the SUM of that walk's IOFlowBase subset, computed by the CALLER
// (Engine.cpp), not computed in here -- this header stays decoupled from
// IOFlowBase/HostSystem entirely, exactly as before.
//
// Still disabled by default, still a single cheap branch per event when
// disabled: the two-phase ShouldSample()/WriteSnapshot(...) split below
// exists SPECIFICALLY so the (cheap, but not free) IOFlow walk-and-sum only
// ever happens on the rare call where ShouldSample() already returned true
// -- never once per event, and never when telemetry is off at all.
class SimulatorTelemetry {
public:
	SimulatorTelemetry()
		: enabled_(false), event_count_(0), sample_period_(kDefaultSamplePeriod),
		  min_write_interval_(std::chrono::seconds(1)), pending_sim_time_(0) {
		const char* path = std::getenv("MQSIM_TELEMETRY_FILE");
		if (path != nullptr && path[0] != '\0') {
			path_ = path;
			enabled_ = true;
			last_write_ = std::chrono::steady_clock::now();
			// Test-only overrides: a handful of small fixtures process far
			// fewer than kDefaultSamplePeriod events, or finish in well under
			// a second, either of which would otherwise never produce a
			// single snapshot to assert against. Both are unset in every
			// normal invocation and do not affect production behavior --
			// telemetry itself is still off unless MQSIM_TELEMETRY_FILE
			// above is also set.
			const char* period = std::getenv("MQSIM_TELEMETRY_SAMPLE_EVENTS");
			if (period != nullptr && period[0] != '\0') {
				unsigned long long parsed = std::strtoull(period, nullptr, 10);
				if (parsed > 0) {
					sample_period_ = parsed;
				}
			}
			const char* min_interval_ms = std::getenv("MQSIM_TELEMETRY_MIN_INTERVAL_MS");
			if (min_interval_ms != nullptr && min_interval_ms[0] != '\0') {
				unsigned long long parsed_ms = std::strtoull(min_interval_ms, nullptr, 10);
				min_write_interval_ = std::chrono::milliseconds(parsed_ms);
			}
		}
	}

	bool Enabled() const { return enabled_; }

	// Called once per dispatched SimEvent. A single branch when disabled;
	// when enabled, increments the sample counter and reports (without
	// doing any aggregation work itself) whether THIS call is the rare one
	// that should actually write a snapshot. The caller (Engine.cpp) does
	// its own, already-necessary SimObject walk only when this returns
	// true, then passes the result to WriteSnapshot below.
	inline bool ShouldSample(sim_time_type sim_time) {
		if (!enabled_) {
			return false;
		}
		pending_sim_time_ = sim_time;
		++event_count_;
		if ((event_count_ % sample_period_) != 0) {
			return false;
		}
		std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
		if (now - last_write_ < min_write_interval_) {
			return false;
		}
		last_write_ = now;
		return true;
	}

	// Host I/O counts are a caller-supplied aggregate (see class comment).
	// `available` is false when the caller could not find any IOFlow-derived
	// SimObject to aggregate over (e.g. no host workload wired at all, or a
	// configuration this stage does not know how to count) -- reported as
	// "unavailable" in the snapshot rather than fabricating zero, per this
	// task's own explicit instruction not to emit misleading values.
	void WriteSnapshot(unsigned long long host_submitted, unsigned long long host_completed,
	                    bool host_counts_available) const {
		std::string tmp = path_ + ".tmp";
		std::FILE* f = std::fopen(tmp.c_str(), "w");
		if (f == nullptr) {
			return;
		}
		// schema stays "mqsim.telemetry/1" --
		// test_simulator_telemetry.py asserts this exact tag, and every new
		// field below is a pure addition (never a redefinition of an
		// existing one), so nothing about bumping it is actually required.
		if (host_counts_available) {
			std::fprintf(f,
				"schema=mqsim.telemetry/1 processed_events=%llu simulated_time_ns=%lld "
				"host_requests_submitted=%llu host_requests_completed=%llu\n",
				event_count_, static_cast<long long>(pending_sim_time_),
				host_submitted, host_completed);
		} else {
			std::fprintf(f,
				"schema=mqsim.telemetry/1 processed_events=%llu simulated_time_ns=%lld "
				"host_requests_submitted=unavailable host_requests_completed=unavailable\n",
				event_count_, static_cast<long long>(pending_sim_time_));
		}
		std::fclose(f);
		std::rename(tmp.c_str(), path_.c_str());
	}

private:
	static const unsigned long long kDefaultSamplePeriod = 20000;

	bool enabled_;
	unsigned long long event_count_;
	unsigned long long sample_period_;
	std::string path_;
	std::chrono::steady_clock::time_point last_write_;
	std::chrono::milliseconds min_write_interval_;
	sim_time_type pending_sim_time_;
};

#endif // !SIMULATOR_TELEMETRY_H
