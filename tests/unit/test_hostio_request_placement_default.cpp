// HostIORequest.h's own PlacementIdentifierType had no
// default member initializer, so `new HostIORequest` (no parens, the
// pattern every IOFlow construction site uses) left
// Placement_Identifier.Reclaim_Group_Identifier/placementHandle at an
// INDETERMINATE value whenever a construction site never explicitly set
// them. An earlier fix addressed this for IOFlowTraceBased specifically;
// this fix found the SAME gap still open in IOFlowZNS and fixed it at
// the shared type itself, so neither IOFlowZNS nor any future IOFlow needs
// to remember to set it:
//
//   struct PlacementIdentifierType {
//       uint16_t Reclaim_Group_Identifier = 0;
//       uint16_t placementHandle = 0;
//   };
//
// 0/0 is this project's own existing, established convention for "no FDP
// placement requested" -- see HostIORequest.h's own comment on this type
// for why this is not an arbitrary zero.
//
// WHAT THIS PINS, deterministically: `new HostIORequest` (no parens)
// leaves Placement_Identifier at exactly {0, 0} -- the C++ language's own
// default-member-initializer guarantee, not an indeterminate value that
// happens to read back as zero on this allocator. This is checked
// directly against the shared type (the smallest, most principled place
// to test the actual fix), and does not need malloc-poisoning the way
// the original pre-fix reproduction did -- a default member initializer's
// effect is deterministic language behavior, not dependent on incidental
// heap contents.
#include <cstdio>
#include <iostream>
#include <string>

#include "HostIORequest.h"

using Host_Components::HostIORequest;
using Host_Components::PlacementIdentifierType;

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
		failures++;
	}
}

}  // namespace

int main()
{
	// A: the type's own default, constructed directly (aggregate init).
	{
		PlacementIdentifierType p;
		check(p.Reclaim_Group_Identifier == 0 && p.placementHandle == 0,
		      "A: PlacementIdentifierType's own default is {0, 0}",
		      "rgi=" + std::to_string(p.Reclaim_Group_Identifier)
		          + " ruh=" + std::to_string(p.placementHandle));
	}

	// B: the exact pattern every IOFlow construction site actually uses --
	// `new HostIORequest`, no parens, no explicit Placement_Identifier
	// assignment -- the construction shape that left this field
	// indeterminate before this task's own fix.
	{
		HostIORequest* r = new HostIORequest;
		check(r->Placement_Identifier.Reclaim_Group_Identifier == 0
		          && r->Placement_Identifier.placementHandle == 0,
		      "B: `new HostIORequest` with no explicit Placement_Identifier "
		      "assignment default-initializes it to {0, 0}, not an "
		      "indeterminate value",
		      "rgi=" + std::to_string(r->Placement_Identifier.Reclaim_Group_Identifier)
		          + " ruh=" + std::to_string(r->Placement_Identifier.placementHandle));
		delete r;
	}

	// C: repeated across many allocations -- a single lucky zero is not
	// evidence of a language guarantee, but this is still a reasonable,
	// cheap, deterministic sanity sweep (every one of these must read
	// {0, 0}, not merely "most of them").
	{
		bool all_zero = true;
		for (int i = 0; i < 1000; i++) {
			HostIORequest* r = new HostIORequest;
			if (r->Placement_Identifier.Reclaim_Group_Identifier != 0
			    || r->Placement_Identifier.placementHandle != 0) {
				all_zero = false;
			}
			delete r;
		}
		check(all_zero, "C: 1000 repeated allocations all default to {0, 0}");
	}

	// D: an explicit assignment still overrides the default, same as
	// every IOFlow that sets its own configured FDP identifiers does --
	// the default member initializer must not make the field read-only
	// or otherwise interfere with ordinary assignment.
	{
		HostIORequest* r = new HostIORequest;
		r->Placement_Identifier.Reclaim_Group_Identifier = 7;
		r->Placement_Identifier.placementHandle = 3;
		check(r->Placement_Identifier.Reclaim_Group_Identifier == 7
		          && r->Placement_Identifier.placementHandle == 3,
		      "D: an explicit assignment after construction still overrides the default");
		delete r;
	}

	std::cout << "  failures=" << failures << std::endl;
	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
