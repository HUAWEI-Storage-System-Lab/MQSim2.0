// Lightweight, standalone cross-platform EXECUTION-ORDER diagnostic.
//
// Companion to random_portability_diagnostic.cpp (same directory):
// that tool investigated and substantially weakened the random-number-
// conversion hypothesis for the reviewer's reported Linux/macOS numerical
// differences. This tool investigates the revised, confirmed-causal
// hypothesis: iteration order over `unordered_map`/`unordered_set`
// containers whose SELECTION or ORDERING affects simulation state, not
// merely point lookups (which are order-independent by construction).
//
// Two independently-comparable sections, both exercising REAL production
// code (not reimplementations):
//
//   A. MQSimEngine::Engine's own `_ObjectList`
//      (std::unordered_map<std::string, SimObject*>) iteration order,
//      exercised through Engine::StartSimulation()'s real, public
//      three-pass initialization loop (SetupTriggers / ValidateSimulation
//      Config / StartSimulation), using the SAME realistic object-ID
//      strings this project's own StorageSubsystemBuilder.cpp actually
//      constructs (see that file's own `device->ID() + ".FTL"`-style
//      concatenations) for a representative single-SSD device (Example
//      06's own topology). Confirmed causal mechanism for why this
//      matters: IOFlowSynthetic's own QUEUE_DEPTH generator path
//      registers its FIRST request-generation event at a FIXED, SHARED
//      timestamp (`(sim_time_type)1`, see IOFlowSynthetic.cpp) during
//      this exact StartSimulation() pass -- for any configuration with
//      more than one such flow, their relative initial-event order
//      depends on this iteration order, which is a standard-library
//      implementation detail (std::hash<std::string> is NOT standardized
//      to agree between libc++ and libstdc++).
//
//   B. The exact key type and container shape
//      TSUBase::issueCommandToChip's "baseline multiplane dispatch" path
//      uses internally (std::unordered_map<flash_page_ID_type, ...>,
//      i.e. uint32_t keys, nested one level inside
//      std::unordered_map<flash_die_ID_type, ...>) -- CONFIRMED causal in
//      this investigation via a controlled, isolated, reverted
//      source-level experiment (see docs/CROSS_PLATFORM_RNG_INVESTIGATION.md's
//      sibling report, or the final report this diagnostic accompanies):
//      forcing a sorted (platform-independent) visitation order over this
//      exact container, instead of its native iteration order, changed
//      Example 06's conventional-FDP arm's own
//      total_gc_executions/total_gc_page_movement/
//      device_response_time_write_us substantially (and reproducibly) on
//      this one macOS build alone, while leaving the ZNS arm (no GC
//      pressure) completely unaffected -- direct evidence this exact
//      traversal order can change simulation state, not merely a
//      suspicion. This section does not re-run the simulator; it
//      populates the identical key type/shape directly and prints the
//      resulting iteration order for platform comparison.
//
// USAGE
//   g++ -std=c++17 -I ../../../src -I ../../../src/sim -I ../../../src/utils \
//     execution_order_diagnostic.cpp \
//     ../../../src/sim/Engine.cpp ../../../src/sim/EventTree.cpp \
//     ../../../src/utils/LogicalAddressPartitioningUnit.cpp \
//     -o /tmp/exec_order_diag
//   /tmp/exec_order_diag > my_output.txt
//   diff against execution_order_diagnostic.macos_baseline.txt
//
// A clean diff on EITHER section is direct, empirical evidence that
// section's own container produces the SAME iteration order on both
// platforms (ruling that specific mechanism out); a difference pinpoints
// exactly which container disagrees.
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

#include "Engine.h"
#include "SimObject.h"

namespace {

// A trivial concrete SimObject whose three required overrides do nothing
// but record that they were called, in order, by printing this object's
// own ID -- so the REAL Engine::StartSimulation()'s own, unmodified
// three-pass loop (src/sim/Engine.cpp) is what reveals _ObjectList's
// iteration order, not a reimplementation of it.
class DiagnosticObject : public MQSimEngine::SimObject {
public:
    explicit DiagnosticObject(const std::string& id) : MQSimEngine::SimObject(id) {}
    void SetupTriggers() override {
        std::printf("  SetupTriggers:          %s\n", ID().c_str());
        MQSimEngine::SimObject::SetupTriggers();
    }
    void ValidateSimulationConfig() override {
        std::printf("  ValidateSimulationConfig: %s\n", ID().c_str());
    }
    void StartSimulation() override {
        std::printf("  StartSimulation:        %s\n", ID().c_str());
    }
    void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
};

// Realistic object-ID strings, copied from how
// src/storage_subsystem/StorageSubsystemBuilder.cpp actually names these
// exact objects for a representative single-SSD device (Example 06's own
// topology shape: one SSDDevice, its PHY/FTL/TSU/AddressMappingUnit/
// GCandWLUnit/DataCache, its HostInterface, and a representative set of
// per-channel/chip FlashChip objects) -- not an arbitrary string list.
std::vector<std::string> RepresentativeObjectIDs() {
    std::vector<std::string> ids = {
        "SSDDevice",
        "SSDDevice.PHY",
        "SSDDevice.FTL",
        "SSDDevice.FTL.TSU",
        "SSDDevice.FTL.AddressMappingUnit",
        "SSDDevice.FTL.GCandWLUnit",
        "SSDDevice.DataCache",
        "SSDDevice.HostInterface",
        "IOFlow.0",
    };
    // A representative channel/chip FlashChip set -- Example 06's own
    // ssdconfig*.xml geometry (2 channels), matching
    // "device->ID() + \".Channel.\" + ch + \".Chip.\" + chip" exactly.
    for (int ch = 0; ch < 2; ch++) {
        for (int chip = 0; chip < 2; chip++) {
            ids.push_back("SSDDevice.Channel." + std::to_string(ch) + ".Chip." + std::to_string(chip));
        }
    }
    return ids;
}

void PrintObjectListIterationOrder() {
    std::printf("=== A. MQSimEngine::Engine::_ObjectList iteration order (via the real, unmodified StartSimulation()) ===\n");
    MQSimEngine::Engine::Instance()->Reset();
    std::vector<DiagnosticObject*> objects;
    for (const std::string& id : RepresentativeObjectIDs()) {
        auto* obj = new DiagnosticObject(id);
        objects.push_back(obj);
        MQSimEngine::Engine::Instance()->AddObject(obj);
    }
    std::printf("-- pass 1: SetupTriggers --\n");
    std::printf("-- pass 2: ValidateSimulationConfig --\n");
    std::printf("-- pass 3: StartSimulation --\n");
    std::printf("(order below is pass 1, then pass 2, then pass 3, exactly as Engine::StartSimulation() itself runs them)\n");
    MQSimEngine::Engine::Instance()->StartSimulation();
    MQSimEngine::Engine::Instance()->Reset();
    for (auto* obj : objects) delete obj;
}

void PrintPageIdMapIterationOrder() {
    std::printf("\n=== B. unordered_map<uint32_t, ...> iteration order (TSUBase's own dieToPageToTr inner-map key type/shape) ===\n");
    // A representative set of distinct page IDs within one die -- the
    // exact VALUES are illustrative (any identical key set is equally
    // valid for comparing iteration order across platforms); what matters
    // is that both platforms populate the identical key set and report
    // their own native iteration order over it.
    const std::vector<uint32_t> representative_page_ids = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    };
    std::unordered_map<uint32_t, int> page_map;
    for (uint32_t id : representative_page_ids) page_map[id] = static_cast<int>(id);

    std::printf("insertion order was: ");
    for (uint32_t id : representative_page_ids) std::printf("%u ", id);
    std::printf("\nnative iteration order is:  ");
    for (const auto& kv : page_map) std::printf("%u ", kv.first);
    std::printf("\n");
}

} // namespace

int main() {
    std::printf("MQSIM-EXECUTION-ORDER-DIAGNOSTIC v1\n");
    std::printf("Record the compiler/stdlib used to produce THIS output alongside it.\n\n");

    PrintObjectListIterationOrder();
    PrintPageIdMapIterationOrder();

    return 0;
}
