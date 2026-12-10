#include <algorithm>
#include <stdexcept>
#include "Engine.h"
#include "SimulatorTelemetry.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
// Deliberately NOT including IOFlowBase.h here: see HostIOTelemetryProvider's
// own comment in Engine.h for why that was tried first and reverted (it
// gave Engine.o a new link-time dependency that broke dozens of unit tests
// whose own TU_<test> lists link Engine.o without IOFlowBase.o).

namespace MQSimEngine
{
	Engine* Engine::_instance = nullptr;

	Engine* Engine::Instance() {
		if (_instance == 0) {
			_instance = new Engine;
		}
		return _instance;
	}

	void Engine::Reset()
	{
		_EventList->Clear();
		_ObjectList.clear();
		_ObjectRegistrationOrder.clear();
		_sim_time = 0;
		stop = false;
		started = false;
		phase_barrier_observer_ = nullptr;
		host_io_telemetry_provider_ = nullptr;
		Utils::LogicalAddressPartitioningUnit::Reset();
	}


	//Add an object to the simulator object list
	void Engine::AddObject(SimObject* obj)
	{
		if (_ObjectList.find(obj->ID()) != _ObjectList.end()) {
			throw std::invalid_argument("Duplicate object key: " + obj->ID());
		}
		_ObjectList.insert(std::pair<sim_object_id_type, SimObject*>(obj->ID(), obj));
		_ObjectRegistrationOrder.push_back(obj);
	}

	SimObject* Engine::GetObject(sim_object_id_type object_id)
	{
		auto itr = _ObjectList.find(object_id);
		if (itr == _ObjectList.end()) {
			return nullptr;
		}

		return (*itr).second;
	}

	void Engine::RemoveObject(SimObject* obj)
	{
		std::unordered_map<sim_object_id_type, SimObject*>::iterator it = _ObjectList.find(obj->ID());
		if (it == _ObjectList.end()) {
			throw std::invalid_argument("Removing an unregistered object.");
		}
		_ObjectList.erase(it);
		/* Keeps _ObjectRegistrationOrder from ever holding a dangling
		 * pointer to a removed (and, in every current caller, about to be
		 * destroyed) object -- RemoveObject is only ever called by test
		 * fixtures tearing down a rig between cases within one process, but
		 * the engine singleton persists across those cases, so a stale
		 * entry here would be reachable by the NEXT case's own
		 * StartSimulation() call. */
		auto orderIt = std::find(_ObjectRegistrationOrder.begin(), _ObjectRegistrationOrder.end(), obj);
		if (orderIt != _ObjectRegistrationOrder.end()) {
			_ObjectRegistrationOrder.erase(orderIt);
		}
	}

	/// This is the main method of simulator which starts simulation process.
	void Engine::StartSimulation()
	{
		started = true;

		/* Each of these three passes walks _ObjectRegistrationOrder (the
		 * order AddObject was actually called in), never _ObjectList
		 * directly -- see docs/ENGINE_INITIALIZATION_DETERMINISM.md. An
		 * unordered_map's own iteration order is a standard-library
		 * implementation detail (std::hash<std::string> is not required to
		 * agree between libc++ and libstdc++), and at least one production
		 * consumer (IOFlowSynthetic's own QUEUE_DEPTH generator path)
		 * registers its first event at a fixed, shared timestamp during
		 * this exact pass, so the relative order these three loops visit
		 * multiple such objects in is not a cosmetic concern. */
		for (SimObject* obj : _ObjectRegistrationOrder) {
			if (!obj->IsTriggersSetUp()) {
				obj->SetupTriggers();
			}
		}

		for (SimObject* obj : _ObjectRegistrationOrder) {
			obj->ValidateSimulationConfig();
		}

		for (SimObject* obj : _ObjectRegistrationOrder) {
			obj->StartSimulation();
		}

		// Observational-only, disabled unless MQSIM_TELEMETRY_FILE
		// is set -- see SimulatorTelemetry.h for the full scope and cost
		// discussion. Constructed once per StartSimulation() call (reads the
		// environment once), not per event.
		SimulatorTelemetry telemetry;

		SimEvent* ev = nullptr;
		while (true) {
			if (_EventList->Count == 0 || stop) {
				break;
			}

			EventTreeNode* minNode = _EventList->GetMinNode();
			ev = minNode->FirstSimEvent;

			_sim_time = ev->Fire_time;

			while (ev != nullptr) {
				if(!ev->Ignore) {
					ev->Target_sim_object->ExecuteSimulatorEvent(ev);
					// ShouldSample() is the same single
					// cheap branch as before when telemetry is disabled; the
					// provider call below only ever happens on the rare call
					// where it returns true (see SimulatorTelemetry.h's own
					// class comment for why this is split into two calls
					// instead of one), and only when something has actually
					// registered a provider (see HostIOTelemetryProvider's
					// own comment in Engine.h for why this is a pure
					// interface call, not a direct IOFlowBase dependency).
					if (telemetry.ShouldSample(_sim_time)) {
						unsigned long long host_submitted = 0, host_completed = 0;
						bool host_counts_available = host_io_telemetry_provider_ != nullptr
							&& host_io_telemetry_provider_->GetAggregateHostIOCounts(host_submitted, host_completed);
						telemetry.WriteSnapshot(host_submitted, host_completed, host_counts_available);
					}
					/* Stage B2 physical-quiescence barrier.  Runs strictly
					 * after the event's own ExecuteSimulatorEvent returns --
					 * i.e. after every synchronous follow-on it triggered
					 * (GC/fold-back admission, overfull retry, suspend/
					 * resume dispatch, chip/channel-idle broadcast) has
					 * already happened, since none of those involve a
					 * further RegisterSimEvent boundary. A not-yet-executed
					 * sibling event at this same timestamp still shows its
					 * own busy/queued state until IT runs, so checking here
					 * (rather than waiting for the whole batch) can only
					 * delay release, never cause a premature one. The
					 * observer itself is responsible for deregistering
					 * (ClearPhaseBarrierObserver) -- see PhaseBarrierObserver's
					 * own comment in Engine.h for why the engine must not. */
					if (phase_barrier_observer_ != nullptr) {
						phase_barrier_observer_->CheckAndRelease();
					}
				}
				SimEvent* consumed_event = ev;
				ev = ev->Next_event;
				delete consumed_event;
			}
			_EventList->Remove(minNode);
		}

		/* Stage B2 physical-quiescence barrier: a deterministic failure
		 * condition, not an indefinite wait. MQSim's only way for state to
		 * change is a scheduled SimEvent (confirmed: RegisterSimEvent is the
		 * sole extension point), so an empty event queue is structural proof
		 * nothing can ever happen again. If a phase barrier is still
		 * registered at that exact point, the experiment ended with
		 * outstanding device work that never reached physical quiescence --
		 * reported as a hard, explicit failure, never as a successful run.
		 * An explicit StopSimulation() is a different, intentional pause
		 * (the caller may ResumeSimulation() later), so it is excluded here. */
		if (_EventList->Count == 0 && !stop && phase_barrier_observer_ != nullptr) {
			PRINT_ERROR("Engine::StartSimulation: the simulated event queue emptied while a "
				"multi-producer phase barrier was still registered -- outstanding device work "
				"never reached physical quiescence. This is a BLOCKED condition, not a "
				"successful simulation end.")
		}
	}

	void Engine::StopSimulation()
	{
		stop = true;
	}

	void Engine::ResumeSimulation()
	{
		stop = false;
	}

	bool Engine::HasStarted()
	{
		return started;
	}

	sim_time_type Engine::Time()
	{
		return _sim_time;
	}

	SimEvent* Engine::RegisterSimEvent(sim_time_type fireTime, SimObject* targetObject, void* parameters, int type)
	{
		SimEvent* ev = new SimEvent(fireTime, targetObject, parameters, type);
		DEBUG("RegisterEvent " << fireTime << " " << targetObject)
		_EventList->InsertSimEvent(ev);
		return ev;
	}

	void Engine::IgnoreSimEvent(SimEvent* ev)
	{
		ev->Ignore = true;
	}

	bool Engine::IsIntegratedExecutionMode()
	{
		return false;
	}
}