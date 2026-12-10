// IOFlowTraceBased::GenerateNextRequest() never set
// Placement_Identifier on any request it built -- `new HostIORequest` (no
// parens) default-initializes that field's two uint16_t members to an
// INDETERMINATE value (HostIORequest.h's PlacementIdentifierType has no
// default member initializer and HostIORequest has no constructor), unlike
// every sibling flow (Synthetic, MultiProducerSynthetic, KvGen, Moe,
// KVSession), which all explicitly copy this flow's own configured
// fdpReclaimGroupIdentifier_/fdpPlacementHandle_ into it. On an FDP-enabled
// device this reached FlashBlockManagerFDP::validateFDPInfo's host-facing
// bounds check for every WRITE this flow generated, and failed with
// "The specified RUH or RGI in the host IO request is greater than the
// allowed maximum value." (or the sibling "RUH value is out of the
// allocated handle range!" check, same function) whenever that
// uninitialized memory did not happen to read back as zero -- reproduced
// directly on macOS with MallocPreScribble/MallocScribble, and also
// reproduced independently under Linux ARM64 qualification.
//
// WHAT THIS PINS, deterministically -- never relying on incidental memory
// contents the way the malloc-poisoning reproduction above does: a
// DISTINCTIVE, non-default, non-zero RUH (3; this device's NRG_=1 forces
// RGI=0 as the only ever-valid reclaim group, so RGI is pinned at 0 and
// RUH alone carries the non-default marker) must appear on
// Placement_Identifier for EVERY request type this flow builds -- READ,
// WRITE, and TRIM alike (the fix is applied unconditionally, matching
// every sibling flow's own unconditional pattern) -- immediately after
// construction, with no event loop or host-interface submission required.
// This test asserts the configured value deterministically rather than
// relying on an indeterminate value happening to differ from it: the
// malloc-poisoning reproduction described above is what demonstrates the
// pre-fix failure mode concretely, and is not repeated here as an
// automated check (environment-specific, not portable to every
// build/CI host) -- this test instead pins the CORRECT, fixed behavior
// in a way that fails deterministically if the two-line assignment
// this fix added is ever removed or bypassed again.
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

#include "IOFlowTraceBased.h"
#include "Engine.h"

using Host_Components::IOFlowTraceBased;
using Host_Components::HostIORequest;
using Host_Components::Host_IO_Request_Type;

namespace {

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "          " << detail << std::endl;
		}
		++failures;
	}
}

// A fresh flow whose trace file's FIRST (and only well-formed) line is of
// the requested type -- StartSimulation() reads exactly that line into
// current_trace_line with no event loop needed, so GenerateNextRequest()
// can be called exactly once immediately afterward.
HostIORequest* generateOneRequest(const std::string& trace_path, char type_code,
                                   uint16_t rgi, uint16_t ruh)
{
	{
		std::ofstream f(trace_path);
		f << "0 0 0 32 " << type_code << "\n";
	}
	auto* flow = new IOFlowTraceBased(
		"test.TraceBased.FdpPropagation", /*flow_id=*/0,
		/*start_lsa_on_device=*/0, /*end_lsa_on_device=*/(LHA_type)1000000,
		/*io_queue_id=*/1, /*nvme_submission_queue_size=*/64, /*nvme_completion_queue_size=*/64,
		IOFlowPriorityClass::HIGH, /*initial_occupancy_ratio=*/0,
		trace_path, Trace_Time_Unit::MICROSECOND, /*total_replay_count=*/1,
		/*percentage_to_be_simulated=*/100,
		HostInterface_Types::NVME, /*pcie_root_complex=*/nullptr, /*sata_hba=*/nullptr,
		/*enabled_logging=*/false, /*logging_period=*/0, /*logging_file_path=*/"",
		rgi, ruh, /*printPlaceHolder=*/0, /*consolePrint=*/nullptr);
	flow->StartSimulation();
	HostIORequest* req = flow->GenerateNextRequest();
	// Deliberately not deleting `flow`: GenerateNextRequest() may still be
	// referenced by it in a real event-driven run, and this is a short-lived
	// test process -- matching this suite's own established convention
	// (test_fdp_multi_producer_placement_configs.cpp deletes its flow, but
	// only after draining every request; a single-shot helper like this one
	// is simpler left alone, consistent with several sibling unit tests that
	// never free SimObjects they construct).
	return req;
}

} // namespace

int main()
{
	std::cout << "MQSIM-UNIT-TRIGGER IOFlowTraceBased::GenerateNextRequest "
		"trace_based_fdp_placement_propagation" << std::endl;

	const uint16_t kRgi = 0;   // this device's NRG_=1 -- 0 is the only ever-valid reclaim group
	const uint16_t kRuh = 3;   // distinctive, non-default, non-zero, within MAXPIDS_=9

	char trace_path[] = "/tmp/q2a_unit_trace_XXXXXX";
	int fd = mkstemp(trace_path);
	if (fd >= 0) { close(fd); }

	{
		HostIORequest* req = generateOneRequest(trace_path, '0' /* ASCIITraceWriteCode */, kRgi, kRuh);
		check(req != nullptr, "A: a WRITE request is generated from the trace");
		if (req != nullptr) {
			check(req->Type == Host_IO_Request_Type::WRITE, "A: it really is a WRITE request");
			check(req->Placement_Identifier.Reclaim_Group_Identifier == kRgi,
				"A: a WRITE request's Placement_Identifier.Reclaim_Group_Identifier carries this "
				"flow's own configured value, not indeterminate memory",
				"got " + std::to_string(req->Placement_Identifier.Reclaim_Group_Identifier)
					+ ", expected " + std::to_string(kRgi));
			check(req->Placement_Identifier.placementHandle == kRuh,
				"A: a WRITE request's Placement_Identifier.placementHandle carries this flow's own "
				"configured, distinctive RUH value, not indeterminate memory",
				"got " + std::to_string(req->Placement_Identifier.placementHandle)
					+ ", expected " + std::to_string(kRuh));
		}
	}

	{
		HostIORequest* req = generateOneRequest(trace_path, '1' /* ASCIITraceReadCode (anything not W/T) */, kRgi, kRuh);
		check(req != nullptr, "B: a READ request is generated from the trace");
		if (req != nullptr) {
			check(req->Type == Host_IO_Request_Type::READ, "B: it really is a READ request");
			check(req->Placement_Identifier.Reclaim_Group_Identifier == kRgi
				&& req->Placement_Identifier.placementHandle == kRuh,
				"B: a READ request's Placement_Identifier is deterministically set from this "
				"flow's own configuration too (reads do not currently use it downstream, but "
				"it must not be left indeterminate either)",
				"rgi=" + std::to_string(req->Placement_Identifier.Reclaim_Group_Identifier)
					+ " ruh=" + std::to_string(req->Placement_Identifier.placementHandle));
		}
	}

	{
		HostIORequest* req = generateOneRequest(trace_path, '2' /* ASCIITraceTrimCode */, kRgi, kRuh);
		check(req != nullptr, "C: a TRIM (deallocate) request is generated from the trace");
		if (req != nullptr) {
			check(req->Type == Host_IO_Request_Type::TRIM, "C: it really is a TRIM request");
			check(req->Placement_Identifier.Reclaim_Group_Identifier == kRgi
				&& req->Placement_Identifier.placementHandle == kRuh,
				"C: a TRIM request's Placement_Identifier is deterministically set from this "
				"flow's own configuration too (the original defect's own reproduction: TRIM-M's "
				"GC differential exercises TRIM on an FDP-enabled device, and this flow's WRITE "
				"requests in that same trace are what actually reached the validation bound)",
				"rgi=" + std::to_string(req->Placement_Identifier.Reclaim_Group_Identifier)
					+ " ruh=" + std::to_string(req->Placement_Identifier.placementHandle));
		}
	}

	std::remove(trace_path);

	std::cout << "  failures=" << failures << std::endl;
	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
