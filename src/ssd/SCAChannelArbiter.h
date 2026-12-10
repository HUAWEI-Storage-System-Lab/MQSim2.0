#ifndef SCACHANNELARBITER_H
#define SCACHANNELARBITER_H

#include <vector>
#include "../sim/Sim_Defs.h"
#include "../nvm_chip/FlashMemory/FlashTypes.h"

namespace SSD_Components
{
	/* ONFI 6.0 SCA (Separate Command Address) resource model -- M1.3 Stage A.
	 *
	 * SPEC GROUNDING (ONFI 6.0 Final, Revision 6.0, 18 December 2025):
	 *
	 *   Sec 5.1 Introduction: "the SCA protocol separates command/address (CA)
	 *     and data busses, allowing concurrent command/address (CA) and data
	 *     traffic, improving NAND interface efficiency."
	 *   Sec 5.4: in the SCA protocol the CA_CE# signal only enables/disables
	 *     the CA bus for the LUNs on that CA_CE#, "while the DQ bus for those
	 *     LUNs are enabled/disabled via packets on the CA bus" -- i.e. DQ bus
	 *     control is decoupled from CA bus / chip-select activity.
	 *   Sec 5.9.1 (SCE): "used to start or resume a data burst on the DQ bus."
	 *   Sec 5.9.2 (SCP): "used to pause an on-going data burst on the DQ bus
	 *     ... SCP packet is required when pausing data for both resume data
	 *     burst on a LUN and start a data burst on other LUN. Consecutive
	 *     issuance of SCE packet without SCP packet is not allowed."
	 *   Sec 5.9.3 (SCT): "used to terminate an on-going data burst ... Once
	 *     the data burst on the LUN has been terminated, it cannot be resumed
	 *     again by an SCE packet." Terminating a PAUSED burst first requires
	 *     resuming it (SCE) before SCT may be issued.
	 *   Sec 5.13.1 / Table 5-4 (DQ vs non-DQ related commands): "DQ related
	 *     commands are not allowed to be issued to a die that is still
	 *     executing a prior DQ related command, has a paused data burst (by
	 *     SCP command), or already has a queued up DQ related command
	 *     awaiting data burst execution."
	 *   Sec 5.14 (Command Interleaving Examples), Figure 5-39/5-40: proper
	 *     interleaving shows a command/address sequence to a DIFFERENT LUN
	 *     proceeding on the (shared) CA bus while another LUN's DQ burst is
	 *     in progress or paused -- this is the concurrency this arbiter
	 *     exists to represent.
	 *
	 * MQSIM ADDRESS HIERARCHY -- VERIFIED, NOT ASSUMED.
	 *
	 * NVM::FlashMemory::PhysicalPageAddress (PhysicalPageAddress.h) carries
	 * Channel/Chip/Die/Plane/Block/Page; there is no separate LUN field
	 * anywhere in the source tree (a repository-wide search for "LUN" before
	 * this file existed found zero occurrences). Each NVM::FlashMemory::Die
	 * (Die.h) already carries its OWN independent busy/ready state --
	 * DieStatus, CommandFinishEvent, Expected_finish_time, CurrentCMD,
	 * Suspended/SuspendedCMD/RemainingSuspendedExecTime -- and is exactly the
	 * unit the PRE-EXISTING die-interleaving (ChipBookKeepingEntry::
	 * OngoingDieCMDTransfers) and suspend/resume mechanisms already treat as
	 * independently and concurrently schedulable within one chip. That is
	 * precisely the definition of an ONFI LUN: the independently-operable
	 * execution unit within a target (chip) that owns its own busy/ready
	 * state. MQSim's hierarchy is therefore
	 *     Channel > Chip (= ONFI Target, selected by CA_CE#) > Die (= LUN) > Plane > Block > Page,
	 * a ONE-TO-ONE die<->LUN mapping, already load-bearing in the existing
	 * array-side bookkeeping. This arbiter identifies a LUN as a
	 * (flash_chip_ID_type, flash_die_ID_type) pair throughout, consistent
	 * with that mapping; it introduces no new identifier space.
	 *
	 * TWO RESOURCES, BOTH PER-CHANNEL SINGLETONS, NEITHER PER-LUN.
	 *
	 * The CA[1:0]/CA_CLK wires and the DQ[7:0]/DQS/DBI wires are each a
	 * SINGLE shared bus for the whole channel: only one LUN's CA packet can
	 * physically be in flight at a time, and only one LUN's data can
	 * physically be on the DQ wires at a time. What is per-LUN is which LUN
	 * currently OWNS each resource -- exactly mirroring
	 * ONFIChannelBase::SetStatus's existing current_active_chip ownership
	 * field for the Conventional combined bus, extended here to two
	 * independently-owned resources instead of one. That independence is the
	 * entire mechanism that makes CA/DQ overlap possible: a CA packet
	 * addressed to LUN B can be serviced while LUN A still owns (actively
	 * bursting, or paused) the DQ bus, because acquiring the CA bus for LUN B
	 * neither reads nor modifies DQ-bus ownership.
	 *
	 * FAIRNESS. This arbiter enforces LEGALITY only (what Sections 5.9 and
	 * 5.13.1 permit or forbid); it defines no scheduling POLICY of its own.
	 * Ordering across contending LUNs is -- exactly as for the Conventional
	 * channel today -- the pre-existing TSU round-robin
	 * (TSUBase::Round_robin_turn_of_channel), which this arbiter does not
	 * touch and does not need to: fairness is inherited from the shared
	 * dispatch engine, not reimplemented here. */

	enum class SCACABusStatus { IDLE, BUSY };
	/* IDLE/ACTIVE only: "paused" is NOT a third state of this single shared
	 * resource.  Table 5-4 / Sec 5.13.1's "has a paused data burst" is a
	 * PER-LUN condition -- more than one LUN can simultaneously have a
	 * burst paused and awaiting resumption, exactly as more than one die can
	 * simultaneously be suspended on the array side today
	 * (DieBookKeepingEntry::RemainingSuspendedExecTime, one per die). Only
	 * ONE LUN can be actively bursting at a time (that part IS exclusive,
	 * since only one LUN's data can physically be on the DQ wires); "paused"
	 * is tracked per-LUN below (IsDQBurstPaused/GetPausedRemainingTime), not
	 * as a value of this enum. An earlier version of this arbiter modeled
	 * PAUSED as a single additional state of this same field and was
	 * SELF-CAUGHT as wrong by this file's own Stage A test (a scenario
	 * pausing two different LUNs in turn found the first LUN's paused state
	 * silently overwritten by the second) before Stage A was committed. */
	enum class SCADQBurstStatus { IDLE, ACTIVE };

	class SCAChannelArbiter
	{
	public:
		SCAChannelArbiter(unsigned int chipCount, unsigned int dieCountPerChip);

		// --- CA bus: single per-channel resource, one packet at a time -----
		SCACABusStatus GetCABusStatus() const { return ca_status_; }
		bool CABusOwnedBy(flash_chip_ID_type chipId, flash_die_ID_type dieId) const;
		// Acquires the CA bus for (chipId, dieId). PRINT_ERROR if already BUSY
		// for a DIFFERENT LUN -- the same illegal-transition discipline
		// ONFIChannelBase::SetStatus already enforces for the Conventional
		// combined bus, extended to this resource.
		void AcquireCABus(flash_chip_ID_type chipId, flash_die_ID_type dieId);
		// M1.5a.  `now` defaults to 0 so pre-existing callers that never
		// cared about CA selection-window continuity (this arbiter is also
		// exercised standalone, with no simulated clock at all, by
		// test_sca_channel_arbiter.cpp's resource-ownership cases) keep
		// compiling unchanged; every PRODUCTION call site (NVMPHYONFINVDDR2)
		// passes Simulator->Time() explicitly. Records (chipId, dieId)'s
		// release instant -- see the CA selection-window model below -- so a
		// LATER acquisition for the SAME (chipId, dieId) can tell a true,
		// zero-elapsed-time continuation of this exact window apart from a
		// genuine deassert/reassert, without any caller-supplied hint.
		void ReleaseCABus(sim_time_type now = 0);

		/* ------------------------------------------------------------------
		 * CA SELECTION-WINDOW MODEL (M1.5a).
		 *
		 * ONFI 6.0 Sec 5.17.2 / Table 5-9 defines three timings around a CA_CE#
		 * transition that this arbiter's plain BUSY/IDLE ownership state does
		 * not by itself capture:
		 *   tCELCLK  (20ns min): CA_CE# LOW (assert) to the first CA_CLK edge
		 *            of a NEW selection -- paid only when a selection is
		 *            genuinely opening, never for a packet that continues one
		 *            already open.
		 *   tCLKLCE  (20ns min): a selection's own last CA_CLK edge to CA_CE#
		 *            going HIGH (deassert).
		 *   tCEH2    (30ns min): the minimum HIGH (deselected) pulse width
		 *            before CA_CE# may go LOW again for the NEXT selection.
		 * tCLKLCE and tCEH2 together are the minimum turnaround between one
		 * selection's last packet and the next selection's first CA_CLK edge,
		 * whenever the two are genuinely separate windows; M1.4a/b/d charged
		 * tCELCLK unconditionally at every CA phase and charged tCLKLCE/tCEH2
		 * nowhere at all (M1.5 Gate 1 findings F1/F2).
		 *
		 * THE CENTRAL QUESTION this model answers, for one (chipId, dieId):
		 * "is the packet about to be transmitted the immediate, zero-gap
		 * continuation of THIS SAME LUN's own immediately preceding CA
		 * activity, or does it follow either (a) a real elapsed interval
		 * since that LUN last held the bus (a deassert/reassert of its own
		 * selection), or (b) no prior activity at all (its first-ever use)?"
		 * A DIFFERENT LUN acquiring is always case (b)/(a) from THAT LUN's
		 * own perspective -- CA_CE# is a per-target signal (Sec 5.4; Table
		 * 5-2 allows multiple independent CA_CE# per channel), so one LUN's
		 * selection history never constrains a different LUN's own tCELCLK/
		 * turnaround accounting; only the CA[1:0]/CA_CLK wire-sharing
		 * mutual-exclusion AcquireCABus already enforces is shared across
		 * LUNs. "Selection of another target" therefore needs no state
		 * beyond what each LUN's own history already answers.
		 *
		 * STATE-DERIVED, NOT A CALLER HINT: classification reads only
		 * `now` (the caller's own Simulator->Time()) against this LUN's own
		 * recorded release instant -- it is never told "this is/isn't a
		 * continuation" by the dispatch code calling it. Two operations at
		 * the same timestamp are NOT assumed to share a window merely for
		 * being equal in time: same-timestamp only means CONTINUATION when
		 * it is additionally THIS SAME LUN'S own immediately preceding
		 * release instant -- a different LUN's packet at that same instant
		 * is impossible anyway (AcquireCABus's own mutual exclusion), and a
		 * LATER packet for this same LUN at a timestamp strictly after its
		 * own last release is a deassert/reassert, never a continuation,
		 * however small the elapsed interval.
		 *
		 * TRANSITION TABLE (see NVMPHYONFINVDDR2.cpp's SCA dispatch for the
		 * concrete operation sequences this classifies):
		 *   ---------------------------------------------------------------
		 *   | Prior release time for  | now             | Classification  |
		 *   | this (chipId, dieId)    |                 |                 |
		 *   |--------------------------------------------------------------|
		 *   | never (first use)       | any             | FRESH (no floor)|
		 *   | T (a real prior value)  | now == T        | CONTINUATION    |
		 *   | T (a real prior value)  | now > T         | FRESH (floor =  |
		 *   |                         |                 | T+tCLKLCE+tCEH2)|
		 *   ---------------------------------------------------------------
		 * FRESH pays this LUN's own t_CELCLK; CONTINUATION pays none. Either
		 * way, the packet(s)' own CAPacketTime_ns transmission cost is
		 * unaffected -- this model governs only the SELECTION overhead
		 * around it. */

		// True iff (chipId, dieId) acquiring the CA bus AT time `now` is the
		// exact, zero-elapsed-time continuation of its OWN immediately
		// preceding release (see the model comment above) -- i.e. no fresh
		// tCELCLK or tCLKLCE/tCEH2 turnaround applies. False for a LUN that
		// has never used the CA bus, and false whenever ANY simulated time
		// has elapsed since this LUN's own last release, however small.
		bool IsImmediateContinuation(flash_chip_ID_type chipId, flash_die_ID_type dieId, sim_time_type now) const;
		// The earliest time (chipId, dieId) may legally begin a FRESH
		// selection (pay a NEW tCELCLK), given its own selection history:
		// last_release + tCLKLCE + tCEH2 (turnaround_ns, supplied by the
		// caller so this class keeps no ONFI timing constant of its own --
		// same separation of concerns as PauseDQBurst's caller-supplied
		// remaining_time). Returns 0 (no floor) for a LUN that has never
		// used the CA bus -- its first selection is never constrained by a
		// turnaround that never began. Meaningless (and not meant to be
		// called) when IsImmediateContinuation is true for the same (chipId,
		// dieId, now).
		sim_time_type EarliestLegalReassertionTime(flash_chip_ID_type chipId, flash_die_ID_type dieId,
			sim_time_type turnaround_ns) const;

		// --- DQ bus: single per-channel resource, persists across CA activity ---
		SCADQBurstStatus GetDQBusStatus() const { return dq_status_; }
		bool DQBusOwnedBy(flash_chip_ID_type chipId, flash_die_ID_type dieId) const;
		// SCE (Sec 5.9.1): start a fresh burst (DQ bus IDLE), or resume a
		// burst THIS SAME LUN previously paused (clears that LUN's paused
		// state). Sec 5.9.2 forbids issuing SCE for a DIFFERENT LUN while one
		// is ACTIVE ("consecutive SCE packet issuance without SCP packet is
		// not allowed"); that combination returns false rather than silently
		// preempting the current owner -- the caller must PauseDQBurst the
		// owner first. A LUN that is itself currently paused may always SCE
		// (resume), regardless of what else is ACTIVE or paused.
		bool StartOrResumeDQBurst(flash_chip_ID_type chipId, flash_die_ID_type dieId);
		// SCP (Sec 5.9.2): pause the active burst, recording its remaining
		// time as a PER-LUN fact (so multiple different LUNs may be paused
		// at once -- see the enum's own comment). remaining_time is supplied
		// by the caller (computed the same way the pre-existing array-side
		// suspend already does, Expected_finish_time - Simulator->Time()) so
		// this class has no notion of simulated time and is fully
		// unit-testable without a running Engine. PRINT_ERROR if (chipId,
		// dieId) is not the current ACTIVE owner.
		void PauseDQBurst(flash_chip_ID_type chipId, flash_die_ID_type dieId, sim_time_type remaining_time);
		bool IsDQBurstPaused(flash_chip_ID_type chipId, flash_die_ID_type dieId) const;
		sim_time_type GetPausedRemainingTime(flash_chip_ID_type chipId, flash_die_ID_type dieId) const;
		// SCT (Sec 5.9.3): terminate. Non-resumable afterward. Sec 5.9.3
		// requires resuming a PAUSED burst via SCE before it may be
		// terminated ("To terminate a paused data burst ... the data burst
		// must be resumed first by an SCE packet prior to issuance of the
		// SCT packet"); this method therefore requires (chipId, dieId) to be
		// the current ACTIVE owner, exactly like PauseDQBurst -- callers
		// model "terminate a paused burst" as StartOrResumeDQBurst then
		// TerminateDQBurst, not as a single call that silently resumes on
		// the caller's behalf.
		void TerminateDQBurst(flash_chip_ID_type chipId, flash_die_ID_type dieId);

		// --- Per-LUN DQ-related-command ordering restriction (Sec 5.13.1, Table 5-4) ---
		// "DQ related commands are not allowed to be issued to a die that is
		// still executing a prior DQ related command, has a paused data
		// burst ... or already has a queued up DQ related command awaiting
		// data burst execution." One flag per LUN is sufficient to represent
		// all three conditions for MQSim's purposes: the flag is set the
		// moment a DQ-related command is accepted for a LUN and cleared only
		// when that LUN's data burst has fully completed (not merely
		// paused), so it reads true throughout exactly the window the spec
		// forbids a second DQ-related command from being issued to that LUN.
		bool HasOutstandingDQCommand(flash_chip_ID_type chipId, flash_die_ID_type dieId) const;
		void SetOutstandingDQCommand(flash_chip_ID_type chipId, flash_die_ID_type dieId, bool value);

	private:
		/* chip_count_ was write-only (set at construction, never read) --
		 * index() below, the only place a chip/die pair is ever turned into
		 * a flat offset, uses die_count_per_chip_ alone. Removed rather than
		 * left to silence -Wunused-private-field; the constructor still
		 * takes chipCount as a parameter (needed to size the per-(chip,die)
		 * vectors below) but no longer stores it separately. */
		unsigned int die_count_per_chip_;
		unsigned int index(flash_chip_ID_type chipId, flash_die_ID_type dieId) const
		{
			return (unsigned int)chipId * die_count_per_chip_ + (unsigned int)dieId;
		}

		SCACABusStatus ca_status_;
		bool ca_owner_set_;
		flash_chip_ID_type ca_owner_chip_;
		flash_die_ID_type ca_owner_die_;

		// M1.5a.  Per-(chip,die) CA selection-window history: the simulated
		// time this LUN last released the CA bus, or INVALID_TIME if it has
		// never acquired it. Indexed exactly like outstanding_dq_command_
		// below. Never cleared by AcquireCABus -- it is a HISTORY, read only
		// by IsImmediateContinuation/EarliestLegalReassertionTime, not by
		// CABusOwnedBy/GetCABusStatus (which remain the current-instant
		// ownership truth, unchanged).
		std::vector<sim_time_type> ca_last_release_time_;

		SCADQBurstStatus dq_status_;
		bool dq_owner_set_;
		flash_chip_ID_type dq_owner_chip_;
		flash_die_ID_type dq_owner_die_;

		std::vector<bool> outstanding_dq_command_; // indexed by index(chip,die)
		std::vector<bool> dq_paused_;                       // indexed by index(chip,die)
		std::vector<sim_time_type> dq_paused_remaining_time_; // indexed by index(chip,die)
	};
}

#endif // !SCACHANNELARBITER_H
