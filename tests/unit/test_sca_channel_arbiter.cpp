// The ONFI 6.0 SCA resource arbiter, in isolation (M1.3 Stage A).
//
// This is the standalone resource model: CA-bus and DQ-bus availability,
// ownership/release, the per-LUN DQ-related-command ordering restriction
// (Sec 5.13.1), and SCE/SCP/SCT state transitions (Sec 5.9.1-5.9.3) -- all
// exercised directly against SCAChannelArbiter, with no simulator Engine, no
// channel, no PHY. Integration with the shared PHY event engine (actually
// driving these transitions from command dispatch) is Stage B's concern and
// is tested separately.
//
// MQSIM ADDRESS HIERARCHY.  SCAChannelArbiter.h documents, and this file
// exercises as a precondition of every case, that MQSim's (chip, die) pair is
// used as the LUN identifier: there is no separate LUN field anywhere in the
// source tree, and each NVM::FlashMemory::Die already carries its own
// independent busy/ready state, suspend/resume bookkeeping, exactly what an
// ONFI LUN is. Two different dies of the SAME chip are therefore two
// different LUNs for every case below ("cross-LUN" in this file always means
// a different (chip, die) pair, same or different chip).
#include <iostream>
#include <string>

#include "SCAChannelArbiter.h"

using SSD_Components::SCAChannelArbiter;
using SSD_Components::SCACABusStatus;
using SSD_Components::SCADQBurstStatus;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER SCAChannelArbiter resource_ownership_and_state_transitions";

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) {
		++failures;
		if (!detail.empty()) { std::cout << "          " << detail << std::endl; }
	}
}

// A small, fixed geometry every case shares: 2 chips, 2 dies/chip -- four
// distinct LUNs, enough to exercise same-chip and cross-chip LUN pairs.
SCAChannelArbiter makeArbiter() { return SCAChannelArbiter(2, 2); }

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- 1. CA acquisition and release. -----------------------------------
	{
		SCAChannelArbiter a = makeArbiter();
		check(a.GetCABusStatus() == SCACABusStatus::IDLE, "1: CA bus starts IDLE");
		a.AcquireCABus(0, 0);
		check(a.GetCABusStatus() == SCACABusStatus::BUSY, "1: AcquireCABus makes it BUSY");
		check(a.CABusOwnedBy(0, 0), "1: ...owned by (chip 0, die 0)");
		check(!a.CABusOwnedBy(0, 1), "1: ...and NOT owned by a different die on the same chip");
		a.ReleaseCABus();
		check(a.GetCABusStatus() == SCACABusStatus::IDLE, "1: ReleaseCABus returns it to IDLE");
		check(!a.CABusOwnedBy(0, 0), "1: ...and ownership is cleared");
		// Re-acquire for a DIFFERENT LUN after release: must succeed cleanly.
		a.AcquireCABus(1, 1);
		check(a.CABusOwnedBy(1, 1), "1: the CA bus can be re-acquired for a different LUN after release");
	}

	// ---- 2. DQ acquisition and release (SCE start, then complete/terminate). ----
	{
		SCAChannelArbiter a = makeArbiter();
		check(a.GetDQBusStatus() == SCADQBurstStatus::IDLE, "2: DQ bus starts IDLE");
		check(a.StartOrResumeDQBurst(0, 0), "2: SCE on an IDLE DQ bus succeeds (starts a fresh burst)");
		check(a.GetDQBusStatus() == SCADQBurstStatus::ACTIVE, "2: ...DQ bus is now ACTIVE");
		check(a.DQBusOwnedBy(0, 0), "2: ...owned by (chip 0, die 0)");
		a.TerminateDQBurst(0, 0);
		check(a.GetDQBusStatus() == SCADQBurstStatus::IDLE, "2: SCT (burst completion) returns DQ bus to IDLE");
		check(!a.DQBusOwnedBy(0, 0), "2: ...and ownership is cleared");
	}

	// ---- 3. CA/DQ overlap: a DIFFERENT LUN's CA packet is serviceable while
	//         this LUN's DQ burst is ACTIVE -- the two resources are
	//         independent, which is the entire SCA concurrency mechanism. ----
	{
		SCAChannelArbiter a = makeArbiter();
		check(a.StartOrResumeDQBurst(0, 0), "3: LUN (0,0) starts a DQ burst");
		a.AcquireCABus(1, 1); // a DIFFERENT LUN's command/address phase
		check(a.GetCABusStatus() == SCACABusStatus::BUSY && a.CABusOwnedBy(1, 1),
			"3: LUN (1,1)'s CA packet is serviced while (0,0) still owns an ACTIVE DQ burst");
		check(a.GetDQBusStatus() == SCADQBurstStatus::ACTIVE && a.DQBusOwnedBy(0, 0),
			"3: ...and (0,0)'s DQ burst is undisturbed by that CA activity");
		a.ReleaseCABus();
		// The DQ owner can even use the CA bus itself (e.g. a Change Read
		// Column Enhanced) without disturbing its own burst ownership.
		a.AcquireCABus(0, 0);
		check(a.DQBusOwnedBy(0, 0) && a.GetDQBusStatus() == SCADQBurstStatus::ACTIVE,
			"3: the DQ owner itself using the CA bus does not reset its own DQ ownership");
	}

	// ---- 4. Same-LUN conflicts. --------------------------------------------
	{
		SCAChannelArbiter a = makeArbiter();
		a.AcquireCABus(0, 0);
		// CA bus re-acquire for the SAME LUN while already owned is legal
		// (e.g. a multi-packet address sequence); CA_CLK packet-by-packet
		// transfer is modeled at a coarser grain by Stage B, but the
		// resource-ownership check itself must not reject the same owner.
		a.AcquireCABus(0, 0);
		check(a.CABusOwnedBy(0, 0), "4: re-acquiring the CA bus for its own current owner is legal");

		a.ReleaseCABus();
		check(a.StartOrResumeDQBurst(0, 1), "4: a different LUN (0,1) starts its own DQ burst");
		check(a.DQBusOwnedBy(0, 1), "4: ...and owns it, independent of chip 0's other die");

		// Sec 5.9.2: "Consecutive issuance of SCE packet without SCP packet
		// is not allowed." A second LUN cannot SCE while (0,1)'s burst is
		// still ACTIVE.
		check(!a.StartOrResumeDQBurst(1, 0), "4: a DIFFERENT LUN's SCE is refused while (0,1) is ACTIVE "
			"-- it must be paused first");
		check(a.DQBusOwnedBy(0, 1) && a.GetDQBusStatus() == SCADQBurstStatus::ACTIVE,
			"4: ...and ownership/state are unchanged by the refused attempt");
	}

	// ---- 5. Cross-LUN concurrency via pause: SCP the active owner, SCE the
	//         new owner, then SCE-resume the original and complete it. -------
	{
		SCAChannelArbiter a = makeArbiter();
		check(a.StartOrResumeDQBurst(0, 0), "5: LUN (0,0) starts a DQ burst");
		a.PauseDQBurst(0, 0, 1234); // SCP, with 1234ns remaining (caller-supplied)
		check(a.GetDQBusStatus() == SCADQBurstStatus::IDLE,
			"5: SCP returns the shared DQ bus to IDLE -- pausing releases the physical resource");
		check(a.IsDQBurstPaused(0, 0), "5: ...and records (0,0) as having a paused burst");
		check(a.GetPausedRemainingTime(0, 0) == 1234, "5: the remaining time is preserved exactly as given");

		check(a.StartOrResumeDQBurst(1, 1), "5: a DIFFERENT LUN (1,1) can now SCE, since (0,0) is paused, "
			"not ACTIVE");
		check(a.DQBusOwnedBy(1, 1), "5: ...and owns the DQ bus");
		a.TerminateDQBurst(1, 1);
		check(a.GetDQBusStatus() == SCADQBurstStatus::IDLE, "5: (1,1)'s burst completes (SCT) and releases the DQ bus");

		// (0,0) resumes and finishes -- the resource correctly cycles back to
		// the LUN that was paused, rather than being permanently displaced.
		check(a.StartOrResumeDQBurst(0, 0), "5: (0,0) resumes (SCE) after being displaced");
		check(a.DQBusOwnedBy(0, 0) && a.GetDQBusStatus() == SCADQBurstStatus::ACTIVE,
			"5: ...and is ACTIVE again, owning the DQ bus");
		a.TerminateDQBurst(0, 0);
		check(a.GetDQBusStatus() == SCADQBurstStatus::IDLE, "5: (0,0) completes cleanly after resuming");
	}

	// ---- 6. Resource ownership invariants. ---------------------------------
	{
		SCAChannelArbiter a = makeArbiter();
		// A LUN that never acquired anything owns nothing.
		check(!a.CABusOwnedBy(0, 0) && !a.DQBusOwnedBy(0, 0),
			"6: a freshly constructed arbiter has no CA or DQ owner");

		a.AcquireCABus(0, 0);
		a.StartOrResumeDQBurst(1, 1);
		// CA and DQ ownership are independent fields: different LUNs can
		// simultaneously own each, and neither query reports a false owner.
		check(a.CABusOwnedBy(0, 0) && !a.CABusOwnedBy(1, 1),
			"6: CA bus ownership correctly distinguishes the two LUNs");
		check(a.DQBusOwnedBy(1, 1) && !a.DQBusOwnedBy(0, 0),
			"6: DQ bus ownership correctly distinguishes the two LUNs (independent of CA)");

		// Outstanding DQ-command flags are per-LUN and start clear.
		check(!a.HasOutstandingDQCommand(0, 0) && !a.HasOutstandingDQCommand(1, 1),
			"6: outstanding-DQ-command flags start clear for every LUN");
		a.SetOutstandingDQCommand(0, 0, true);
		check(a.HasOutstandingDQCommand(0, 0) && !a.HasOutstandingDQCommand(0, 1),
			"6: setting the flag for one LUN does not affect a different LUN (even same chip)");
		a.SetOutstandingDQCommand(0, 0, false);
		check(!a.HasOutstandingDQCommand(0, 0), "6: the flag clears explicitly, not just by a timer");
	}

	// ---- 7. No permanently stranded commands: a LUN displaced by PAUSE can
	//         always eventually resume and complete, even after several other
	//         LUNs have cycled through the DQ bus in between. ----------------
	{
		SCAChannelArbiter a = makeArbiter();
		check(a.StartOrResumeDQBurst(0, 0), "7: LUN A (0,0) starts");
		a.PauseDQBurst(0, 0, 500);

		// Two more LUNs fully cycle through the DQ bus while A waits, paused.
		check(a.StartOrResumeDQBurst(0, 1), "7: LUN B (0,1) starts while A is paused");
		a.TerminateDQBurst(0, 1);
		check(a.StartOrResumeDQBurst(1, 0), "7: LUN C (1,0) starts after B completes");
		a.PauseDQBurst(1, 0, 200);
		check(a.StartOrResumeDQBurst(1, 1), "7: LUN D (1,1) starts while C is paused");

		// At this instant TWO different LUNs (A and C) are simultaneously
		// paused, each with its own distinct remaining time -- the exact
		// scenario an earlier, single-slot version of this arbiter got
		// wrong (pausing C silently overwrote A's paused state). Checked
		// here, before D even completes, so this is a genuine concurrent
		// condition, not merely two that happened sequentially.
		check(a.IsDQBurstPaused(0, 0) && a.IsDQBurstPaused(1, 0),
			"7: LUNs A and C are BOTH paused at the same time, independently");
		check(a.GetPausedRemainingTime(0, 0) == 500 && a.GetPausedRemainingTime(1, 0) == 200,
			"7: ...each retaining its own distinct remaining time, not the other's");

		a.TerminateDQBurst(1, 1);

		// A is still exactly where it was left -- paused, with its original
		// remaining time intact -- and can still resume and complete.
		check(a.IsDQBurstPaused(0, 0),
			"7: LUN A's paused state survived two other LUNs cycling through the DQ bus");
		check(a.GetPausedRemainingTime(0, 0) == 500, "7: ...with its remaining time unchanged");
		check(a.StartOrResumeDQBurst(0, 0), "7: LUN A resumes successfully");
		a.TerminateDQBurst(0, 0);
		check(a.GetDQBusStatus() == SCADQBurstStatus::IDLE, "7: LUN A completes -- nothing was permanently stranded");

		// LUN C, paused earlier, is in the same position.
		check(a.GetPausedRemainingTime(1, 0) == 200, "7: LUN C's paused remaining time also survived untouched");
		check(a.StartOrResumeDQBurst(1, 0), "7: LUN C also resumes successfully");
		a.TerminateDQBurst(1, 0);
		check(a.GetDQBusStatus() == SCADQBurstStatus::IDLE, "7: LUN C completes too -- no LUN was left stranded");
	}

	// ---- 8. M1.5a: CA selection-window continuity -- a same-instant,
	//         same-LUN continuation is distinguished from a genuine
	//         deassert/reassert PURELY from state (no caller hint), per
	//         Gate 1 findings F1/F2 and ONFI 6.0 Table 5-9's tCELCLK.
	//         Independent expectation: a LUN that has never acquired the
	//         CA bus has no continuation to speak of (first use is always
	//         FRESH); one that just released it NOW may continue for free
	//         ONLY at that exact instant, never a nanosecond later -- both
	//         facts follow directly from tCELCLK being defined as "CA_CE#
	//         setup to CA_CLK edge" (a NEW assertion's own requirement),
	//         not from this arbiter's own implementation. ----------------
	{
		SCAChannelArbiter a = makeArbiter();
		check(!a.IsImmediateContinuation(0, 0, 1000),
			"8: a LUN that has never used the CA bus has no continuation at any time -- its first use is always FRESH");
		check(a.EarliestLegalReassertionTime(0, 0, 50) == 0,
			"8: ...and its first use carries no turnaround floor (nothing to turn around from)");

		a.AcquireCABus(0, 0);
		a.ReleaseCABus(1000); // (chip 0, die 0) releases at t=1000
		check(a.IsImmediateContinuation(0, 0, 1000),
			"8: re-acquiring at the EXACT release instant (t=1000) is an immediate continuation");
		check(!a.IsImmediateContinuation(0, 0, 1001),
			"8: ...but even 1ns later is NOT a continuation -- some simulated time elapsed, so the "
			"selection was genuinely deasserted and reasserted");
		check(a.EarliestLegalReassertionTime(0, 0, 50) == 1050,
			"8: the earliest legal FRESH reassertion is last_release(1000) + turnaround(50) = 1050 -- "
			"Table 5-9's tCLKLCE(20)+tCEH2(30)");
	}

	// ---- 9. Selection of another target never inherits the outgoing
	//         owner's history -- CA_CE# is a per-target signal (Sec 5.4),
	//         so a DIFFERENT LUN's own continuation/turnaround is governed
	//         solely by ITS OWN prior release, never by whichever LUN the
	//         CA bus happened to belong to a moment before. -------------
	{
		SCAChannelArbiter a = makeArbiter();
		a.AcquireCABus(0, 0);
		a.ReleaseCABus(500); // (0,0) releases at t=500
		a.AcquireCABus(1, 1);
		a.ReleaseCABus(500); // (1,1) ALSO releases at t=500 (e.g. a 1-packet phase)

		// A later acquisition for (0,0) at the SAME instant (1,1) released is
		// still correctly classified against (0,0)'s OWN history, not (1,1)'s.
		check(a.IsImmediateContinuation(0, 0, 500),
			"9: (0,0) re-acquiring at t=500 continues ITS OWN window (it released at 500 too)");
		check(a.IsImmediateContinuation(1, 1, 500),
			"9: (1,1) re-acquiring at t=500 continues independently -- not confused with (0,0)'s identical timestamp");
		check(!a.IsImmediateContinuation(0, 1, 500),
			"9: a THIRD, never-used LUN (0,1) at that same instant is still correctly FRESH -- "
			"shared timestamps never manufacture a continuation for an uninvolved LUN");
	}

	// ---- 10. Equal-timestamp resource release for TWO different LUNs
	//          (CA_CE# is per-target, Sec 5.4 -- chip 0's and chip 1's own
	//          CA_CE# are physically independent signals, so one target's
	//          selection history is never evidence about another's): each
	//          LUN's own continuation determination at that shared instant
	//          is independently correct, undisturbed by the other's. -------
	{
		SCAChannelArbiter a = makeArbiter();
		a.AcquireCABus(0, 0);
		a.ReleaseCABus(2000);
		// A DIFFERENT chip releases at the SAME instant.
		a.AcquireCABus(1, 0);
		a.ReleaseCABus(2000);
		check(a.IsImmediateContinuation(1, 0, 2000),
			"10: (1,0)'s own acquire-then-release at t=2000 is internally consistent with its own history");
		check(a.IsImmediateContinuation(0, 0, 2000),
			"10: (0,0) re-acquiring at t=2000 is STILL its own valid continuation -- a different "
			"chip's CA_CE# activity at the identical instant has no bearing on chip 0's own selection");
		check(!a.IsImmediateContinuation(0, 0, 2001),
			"10: ...but at t=2001, strictly after, (0,0) is definitely not a continuation -- real "
			"time elapsed since its own t=2000 release, whatever else happened in between");
	}

	if (failures != 0) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
		return 1;
	}
	std::cout << "RESULT: PASS" << std::endl;
	return 0;
}
