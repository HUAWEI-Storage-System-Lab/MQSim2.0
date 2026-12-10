#ifndef ENGINE_H
#define ENGINE_H

#include <iostream>
#include <unordered_map>
#include <vector>
#include "Sim_Defs.h"
#include "EventTree.h"
#include "SimObject.h"

namespace MQSimEngine {
	/* Stage B2 physical-quiescence barrier.  The engine's only extension
	 * point beyond "schedule a SimEvent for some SimObject" -- see
	 * Engine::RegisterPhaseBarrierObserver. At most one is ever registered
	 * (the approved support envelope is one controlled device and one
	 * phased multi-producer flow); the engine knows nothing about what the
	 * observer checks or does, only that CheckAndRelease() must be called
	 * after every event while registered, and that the observer itself is
	 * responsible for deregistering (via Engine::ClearPhaseBarrierObserver)
	 * once it has released -- never the engine, since a release can
	 * synchronously re-register for the NEXT boundary (see
	 * IOFlowMultiProducerSynthetic::CheckAndRelease), and the engine must
	 * not undo that. */
	class PhaseBarrierObserver {
	public:
		virtual ~PhaseBarrierObserver() = default;
		virtual void CheckAndRelease() = 0;
	};

	/* A SECOND extension point in the exact same
	 * shape as PhaseBarrierObserver above, and for the same reason: Engine
	 * must be able to ask for an aggregate host-request submitted/completed
	 * count (to hand to SimulatorTelemetry) WITHOUT acquiring a compile-time
	 * dependency on Host_Components::IOFlowBase or HostSystem.
	 *
	 * The first implementation of this feature called
	 * `dynamic_cast<Host_Components::IOFlowBase*>` directly inside
	 * Engine.cpp against every registered SimObject. That compiled and
	 * worked -- until the full tests/unit suite was run through its own
	 * bare `make` entry point (not just the explicit targets exercised
	 * while developing the feature): dynamic_cast needs IOFlowBase's own
	 * vtable/RTTI and GetGeneratedRequestCount()/GetServicedRequestCount()'s
	 * actual definitions, which pulled a NEW link-time dependency on
	 * IOFlowBase.cpp into Engine.o -- and dozens of the ~113 LINKED unit
	 * tests link Engine.o without IOFlowBase.o in their own TU_<test> list
	 * (they never needed it before), so linking them failed with "Undefined
	 * symbols ... typeinfo for Host_Components::IOFlowBase". Editing every
	 * affected TU_<test> list to add IOFlowBase.o (and ITS OWN transitive
	 * dependencies) would have been exactly the kind of error-prone, broad
	 * edit to ~1100 lines of pre-existing, carefully-curated per-test
	 * dependency lists this task has no business making. A pure abstract
	 * interface has no such problem: a pure virtual method with no
	 * registered implementation is never actually called, so nothing here
	 * requires IOFlowBase.cpp (or HostSystem.cpp) to be linked at all unless
	 * a caller registers a real provider -- exactly PhaseBarrierObserver's
	 * own, already-proven shape, reused rather than reinvented. */
	class HostIOTelemetryProvider {
	public:
		virtual ~HostIOTelemetryProvider() = default;
		virtual bool GetAggregateHostIOCounts(unsigned long long& submitted,
		                                       unsigned long long& completed) const = 0;
	};

	class Engine
	{
		friend class EventTree;
	public:
		Engine()
		{
			this->_EventList = new EventTree;
			started = false;
			stop = false;
			_sim_time = 0;
			phase_barrier_observer_ = nullptr;
			host_io_telemetry_provider_ = nullptr;
		}

		~Engine() {
			delete _EventList;
		}
		
		static Engine* Instance();
		sim_time_type Time();
		SimEvent* RegisterSimEvent(sim_time_type fireTime, SimObject* targetObject, void* parameters = nullptr, int type = 0);
		void IgnoreSimEvent(SimEvent*);
		void Reset();
		void AddObject(SimObject* obj);
		SimObject* GetObject(sim_object_id_type object_id);
		void RemoveObject(SimObject* obj);
		void StartSimulation();
		void StopSimulation();
		/* M2.7 Checkpoint E.  StopSimulation's exact complement: clears the
		 * same flag it sets, without Reset()'s own destructive side effects
		 * (clearing the event list, the object list, and simulated time).
		 * StartSimulation itself never clears `stop` -- by design, since
		 * its own exit check ("queue empty OR stop") must still see a
		 * PRIOR StopSimulation() take effect even if new events keep
		 * arriving; the caller that asked to stop is the one responsible
		 * for deciding it is done inspecting the paused state and ready to
		 * resume. Lets test code (see test_pslc_foldback_concurrency.cpp's
		 * own Rig::drainOneCompletion) call StopSimulation() from a signal
		 * handler to pause StartSimulation()'s loop at a specific event
		 * boundary, inspect state, then genuinely resume -- rather than
		 * being forced into Reset()'s full teardown just to drain again. */
		void ResumeSimulation();
		bool HasStarted();
		bool IsIntegratedExecutionMode();

		/* Stage B2 physical-quiescence barrier. Register/clear the single
		 * optional observer; see PhaseBarrierObserver's own comment above
		 * for the registration/deregistration contract. */
		void RegisterPhaseBarrierObserver(PhaseBarrierObserver* observer) { phase_barrier_observer_ = observer; }
		void ClearPhaseBarrierObserver() { phase_barrier_observer_ = nullptr; }
		bool HasPhaseBarrierObserver() const { return phase_barrier_observer_ != nullptr; }

		/* Register/clear the single optional host I/O
		 * telemetry provider; see HostIOTelemetryProvider's own comment
		 * above. At most one is ever registered (one HostSystem per
		 * simulation run), mirroring PhaseBarrierObserver exactly. Unlike
		 * that observer, THIS one's owner (main.cpp, or a unit test driving
		 * Engine directly) is expected to clear it itself before the
		 * HostSystem it points to is destroyed -- Engine::Reset() also
		 * clears it defensively (see Engine.cpp), so a scenario that resets
		 * between runs without an explicit Clear() cannot leave a dangling
		 * pointer into an already-destroyed HostSystem. */
		void RegisterHostIOTelemetryProvider(HostIOTelemetryProvider* provider) { host_io_telemetry_provider_ = provider; }
		void ClearHostIOTelemetryProvider() { host_io_telemetry_provider_ = nullptr; }
	private:
		sim_time_type _sim_time;
		EventTree* _EventList;
		std::unordered_map<sim_object_id_type, SimObject*> _ObjectList;
		/* Explicit registration order, consulted by StartSimulation()'s own
		 * three initialization passes instead of _ObjectList's own
		 * unordered_map iteration order -- see
		 * docs/ENGINE_INITIALIZATION_DETERMINISM.md. _ObjectList remains the
		 * O(1) lookup/duplicate-detection structure AddObject/GetObject/
		 * RemoveObject have always used; this vector exists only to answer
		 * "in what order was every currently-registered object added",
		 * which an unordered_map cannot answer by construction. */
		std::vector<SimObject*> _ObjectRegistrationOrder;
		bool stop;
		bool started;
		static Engine* _instance;
		PhaseBarrierObserver* phase_barrier_observer_;
		HostIOTelemetryProvider* host_io_telemetry_provider_;
	};
}

#define Simulator MQSimEngine::Engine::Instance()
#endif // !ENGINE_H
