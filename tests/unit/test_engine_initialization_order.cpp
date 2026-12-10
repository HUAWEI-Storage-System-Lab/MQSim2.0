// Focused linked test: Engine::StartSimulation's three initialization
// passes (SetupTriggers, ValidateSimulationConfig, StartSimulation) visit
// registered objects in their actual AddObject registration order, not in
// _ObjectList's own unordered_map iteration order.
//
// Background: a cross-platform reproducibility investigation found that
// Engine::_ObjectList (std::unordered_map<std::string, SimObject*>) was
// iterated directly by these three passes, which is a standard-library
// implementation detail (std::hash<std::string> is not required to agree
// between libc++ and libstdc++) -- and that IOFlowSynthetic's own
// QUEUE_DEPTH generator path registers its first event at a fixed, shared
// timestamp during this exact pass, so the relative order in which
// multiple such objects are visited is not a cosmetic concern. See
// docs/ENGINE_INITIALIZATION_DETERMINISM.md for the full contract this
// test asserts.
//
// This test drives the real, unmodified Engine/EventTree classes (not
// reimplementations) through their own public interface. No production
// access level is widened, no friend or preprocessor hack is used.

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Engine.h"
#include "SimObject.h"

using MQSimEngine::Engine;
using MQSimEngine::SimEvent;
using MQSimEngine::SimObject;

namespace {

const char* const kTriggerMarker = "MQSIM-UNIT-TRIGGER";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// A shared external log every RecordingObject's own callbacks append their
// own ID to, in the order they are actually invoked -- the production
// behavior under test is revealed by this log's own contents, never
// reimplemented or guessed at.
std::vector<std::string>* g_setupLog = nullptr;
std::vector<std::string>* g_validateLog = nullptr;
std::vector<std::string>* g_startLog = nullptr;

class RecordingObject : public SimObject {
public:
	explicit RecordingObject(const std::string& id, bool registerEventAtFixedTime = false)
		: SimObject(id), registerEventAtFixedTime_(registerEventAtFixedTime) {}

	void SetupTriggers() override {
		if (g_setupLog) g_setupLog->push_back(ID());
		SimObject::SetupTriggers();
	}
	void ValidateSimulationConfig() override {
		if (g_validateLog) g_validateLog->push_back(ID());
	}
	void StartSimulation() override {
		if (g_startLog) g_startLog->push_back(ID());
		if (registerEventAtFixedTime_) {
			// Mirrors IOFlowSynthetic's own QUEUE_DEPTH generator path
			// (src/host/IOFlows/IOFlowSynthetic.cpp): multiple objects
			// registering an event at the SAME fixed timestamp during this
			// exact pass is the confirmed-relevant mechanism this
			// investigation is guarding against.
			Engine::Instance()->RegisterSimEvent((sim_time_type)1, this, nullptr, 0);
		}
	}
	void ExecuteSimulatorEvent(SimEvent* event) override {
		if (event != nullptr) executedEventOrder_->push_back(ID());
	}

	void SetExecutedEventOrderLog(std::vector<std::string>* log) { executedEventOrder_ = log; }

private:
	bool registerEventAtFixedTime_;
	std::vector<std::string>* executedEventOrder_ = nullptr;
};

// --- A. registration order drives all three initialization passes --------
void caseRegistrationOrderDrivesInitializationPasses()
{
	std::cout << kTriggerMarker << " registration_order_drives_initialization_passes" << std::endl;
	std::cout.flush();

	Engine::Instance()->Reset();
	std::vector<std::string> setupLog, validateLog, startLog;
	g_setupLog = &setupLog;
	g_validateLog = &validateLog;
	g_startLog = &startLog;

	// Deliberately NOT inserted in lexicographic ID order, and NOT in an
	// order designed to match (or deliberately mismatch) any particular
	// hash function's own bucket layout -- the point is that registration
	// order, whatever it is, is what must be followed.
	const std::vector<std::string> registrationOrder = {
		"SSDDevice.Channel.1.Chip.1", "SSDDevice", "SSDDevice.FTL",
		"SSDDevice.Channel.0.Chip.0", "SSDDevice.HostInterface", "IOFlow.0",
	};
	std::vector<RecordingObject*> objects;
	for (const std::string& id : registrationOrder) {
		auto* obj = new RecordingObject(id);
		objects.push_back(obj);
		Engine::Instance()->AddObject(obj);
	}

	Engine::Instance()->StartSimulation();

	check(setupLog == registrationOrder, "SetupTriggers visits objects in registration order");
	check(validateLog == registrationOrder, "ValidateSimulationConfig visits objects in registration order");
	check(startLog == registrationOrder, "StartSimulation visits objects in registration order");

	Engine::Instance()->Reset();
	for (auto* obj : objects) delete obj;
	g_setupLog = g_validateLog = g_startLog = nullptr;
}

// --- B. duplicate-object rejection ----------------------------------------
void caseDuplicateObjectRejection()
{
	std::cout << kTriggerMarker << " duplicate_object_rejection" << std::endl;
	std::cout.flush();

	Engine::Instance()->Reset();
	RecordingObject first("duplicate.id");
	RecordingObject second("duplicate.id");
	Engine::Instance()->AddObject(&first);

	bool threw = false;
	std::string message;
	try {
		Engine::Instance()->AddObject(&second);
	} catch (const std::invalid_argument& error) {
		threw = true;
		message = error.what();
	}
	check(threw, "AddObject throws on a duplicate ID");
	check(message == "Duplicate object key: duplicate.id", "the exception names the duplicate key");

	// The rejected second object must not have been partially registered --
	// a single registration pass must see exactly one "duplicate.id" visit.
	std::vector<std::string> startLog;
	g_startLog = &startLog;
	Engine::Instance()->StartSimulation();
	check(startLog == std::vector<std::string>{"duplicate.id"},
	      "a rejected duplicate AddObject leaves exactly one registration behind");

	Engine::Instance()->Reset();
	g_startLog = nullptr;
}

// --- C. object removal -----------------------------------------------------
void caseObjectRemoval()
{
	std::cout << kTriggerMarker << " object_removal" << std::endl;
	std::cout.flush();

	Engine::Instance()->Reset();
	RecordingObject a("a"), b("b"), c("c");
	Engine::Instance()->AddObject(&a);
	Engine::Instance()->AddObject(&b);
	Engine::Instance()->AddObject(&c);

	Engine::Instance()->RemoveObject(&b);

	// Removing an unregistered object must still be rejected, exactly as
	// before this change.
	RecordingObject neverAdded("never.added");
	bool threw = false;
	try {
		Engine::Instance()->RemoveObject(&neverAdded);
	} catch (const std::invalid_argument&) {
		threw = true;
	}
	check(threw, "RemoveObject rejects an unregistered object");

	std::vector<std::string> startLog;
	g_startLog = &startLog;
	Engine::Instance()->StartSimulation();
	check(startLog == (std::vector<std::string>{"a", "c"}),
	      "a removed object is visited by neither _ObjectList nor the registration-order pass, "
	      "and the remaining two keep their own relative order");

	Engine::Instance()->Reset();
	g_startLog = nullptr;
}

// --- D. simulator reset and repeated scenarios -----------------------------
void caseResetAndRepeatedScenarios()
{
	std::cout << kTriggerMarker << " reset_and_repeated_scenarios" << std::endl;
	std::cout.flush();

	for (int scenario = 0; scenario < 3; scenario++) {
		Engine::Instance()->Reset();
		RecordingObject first("scenario.first"), second("scenario.second");
		Engine::Instance()->AddObject(&first);
		Engine::Instance()->AddObject(&second);

		std::vector<std::string> startLog;
		g_startLog = &startLog;
		Engine::Instance()->StartSimulation();
		check(startLog == (std::vector<std::string>{"scenario.first", "scenario.second"}),
		      "repeated scenario " + std::to_string(scenario) + " gives the identical registration order");
		g_startLog = nullptr;
	}
	Engine::Instance()->Reset();
}

// --- E. trigger setup is called at most once per object -------------------
void caseTriggerSetupCalledOnce()
{
	std::cout << kTriggerMarker << " trigger_setup_called_once" << std::endl;
	std::cout.flush();

	Engine::Instance()->Reset();
	RecordingObject obj("single.setup");
	Engine::Instance()->AddObject(&obj);

	std::vector<std::string> setupLog;
	g_setupLog = &setupLog;
	Engine::Instance()->StartSimulation();
	check(obj.IsTriggersSetUp(), "SetupTriggers was invoked");
	check(setupLog.size() == 1, "SetupTriggers was invoked exactly once on the first pass");

	// A second StartSimulation() call (as happens across repeated internal
	// calls in production, e.g. ResumeSimulation-style re-entry) must not
	// call SetupTriggers again -- this is IsTriggersSetUp's own existing
	// contract, unaffected by this change, checked here directly rather
	// than assumed preserved.
	Engine::Instance()->StartSimulation();
	check(setupLog.size() == 1, "SetupTriggers is not invoked again on a second StartSimulation() call");

	Engine::Instance()->Reset();
	g_setupLog = nullptr;
}

// --- F. deterministic initial equal-timestamp event ordering, multi-flow --
void caseDeterministicInitialEventOrdering()
{
	std::cout << kTriggerMarker << " deterministic_initial_event_ordering" << std::endl;
	std::cout.flush();

	// Repeated several times: this must give the IDENTICAL execution order
	// every time, not merely "a" deterministic-looking order once.
	for (int attempt = 0; attempt < 5; attempt++) {
		Engine::Instance()->Reset();
		std::vector<std::string> executedOrder;

		// Three flows, each registering an event at the same fixed
		// timestamp during StartSimulation() -- mirroring
		// IOFlowSynthetic's own QUEUE_DEPTH generator path exactly, the
		// confirmed-relevant mechanism from this investigation.
		RecordingObject flowA("flow.A", /*registerEventAtFixedTime=*/true);
		RecordingObject flowB("flow.B", /*registerEventAtFixedTime=*/true);
		RecordingObject flowC("flow.C", /*registerEventAtFixedTime=*/true);
		flowA.SetExecutedEventOrderLog(&executedOrder);
		flowB.SetExecutedEventOrderLog(&executedOrder);
		flowC.SetExecutedEventOrderLog(&executedOrder);

		Engine::Instance()->AddObject(&flowA);
		Engine::Instance()->AddObject(&flowB);
		Engine::Instance()->AddObject(&flowC);

		Engine::Instance()->StartSimulation();

		check(executedOrder == (std::vector<std::string>{"flow.A", "flow.B", "flow.C"}),
		      "attempt " + std::to_string(attempt) +
		      ": three same-timestamp initial events fire in registration order, "
		      "matching the event tree's own documented FIFO tie-breaking "
		      "(EventTree::InsertSimEvent) applied to a now-deterministic registration order");

		Engine::Instance()->Reset();
	}
}

} // namespace

int main()
{
	caseRegistrationOrderDrivesInitializationPasses();
	caseDuplicateObjectRejection();
	caseObjectRemoval();
	caseResetAndRepeatedScenarios();
	caseTriggerSetupCalledOnce();
	caseDeterministicInitialEventOrdering();

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
