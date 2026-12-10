#ifndef SCATIMINGPROFILE_H
#define SCATIMINGPROFILE_H

#include "../sim/Sim_Defs.h"

namespace SSD_Components
{
	/* ONFI 6.0 SCA interface timing -- M1.3 Stage B.
	 *
	 * SPEC GROUNDING (ONFI 6.0 Final, Revision 6.0, 18 December 2025).
	 *
	 *   Table 5-9 "SCA Protocol AC Timings" (the source of every raw
	 *   constant below):
	 *     tCELCLK  = 20ns min  (CA_CE# setup to CA_CLK edge)
	 *     tCACI    =  4ns min  (CA_CLK input cycle time)
	 *     tCDL     = 400ns min (command-to-data-loading: Program/Change Row
	 *                Address 12h command's last CA_CLK edge to the START of
	 *                the DIN burst, "end of write pre-amble" -- i.e. this IS
	 *                the complete 12h-to-first-write-bit gap, already
	 *                including the SCE-to-DQS-low and write-preamble sub-
	 *                phases shown inside it in Figure 5-29; it is used here
	 *                whole, not summed with tSCD/tWPRE2 on top)
	 *     tSCR     = 50ns min  (CA_CLK final edge to RE_n low, for reads)
	 *     tRPRE2   = 30ns min  (RE_n pre-amble time)
	 *   Table 5-3 "SCA Header Definition Table": every CA input packet
	 *     (Command, Address, SCE, SCP, SCT, NTO, LUNSel) is a 4-bit header
	 *     plus an 8-bit body = 12 bits total (Sec 5.7.1).
	 *   Table 5-1 "SCA vs Conventional Protocol Summary": "CA bus input pins
	 *     used: CA[1:0]" (a 2-bit bus) and "CA bus input protocol: DDR".
	 *
	 *   DERIVED, NOT DIRECTLY TABULATED: the duration of one CA input
	 *   packet. A 2-bit-wide DDR bus moves 2 bits per clock edge * 2 edges
	 *   per cycle = 4 bits per CA_CLK cycle; a 12-bit packet therefore takes
	 *   12/4 = 3 cycles; at tCACI(min) = 4ns/cycle that is 3*4 = 12ns per
	 *   packet. This is a derivation from Table 5-3's packet structure and
	 *   Table 5-9's tCACI, not itself a spec-tabulated value -- flagged as
	 *   such (CAPacketTime_ns, below) rather than presented as if it had its
	 *   own table row.
	 *
	 *   tDBSY (dummy busy time between plane addresses in a multiplane
	 *   sequence) has the SAME vendor-optional status for SCA as for
	 *   Conventional: Figure 5-33's own notes state "The tDBSY busy time may
	 *   also be optional (see vendor datasheet)" for the SCA multiplane
	 *   program sequence, identically to the Conventional sequence's notes.
	 *   No numeric value is given in either protocol's section of the
	 *   specification; this profile reuses MQSim's existing Conventional
	 *   VENDOR_DEFINED constant for it rather than inventing an SCA-specific
	 *   number, since the spec itself makes no SCA/Conv distinction here.
	 *
	 * COMMAND/ADDRESS DURATION FORMULA SHAPE. Mirrors, rather than
	 * reinvents, the existing Conventional ReadCommandTime/ProgramCommandTime/
	 * EraseCommandTime convention (ONFIConventionalTimingProfile.cpp): a
	 * fixed per-plane packet count, with an inter-plane tDBSY gap for
	 * multiplane commands. What changes for SCA is which packets are
	 * counted and which constants parameterize each one -- NOT the
	 * fact that it's "N packets, +1 dummy-busy gap per extra plane":
	 *   - Read's/Erase's trailing "ready-to-output"/"CE to busy" terms
	 *     (Conventional's t_RR, t_WB) have no analogue IN THE CA-ONLY PHASE
	 *     for SCA: those effects now belong entirely to the DQ-phase setup
	 *     (ReadDataOutSetupTime below), applied once when the data burst
	 *     itself begins, not to the command/address packet count.
	 *   - Program's per-plane ALE-to-data-loading/postamble terms
	 *     (Conventional's t_ADL/t_WPST/t_WPSTH/t_CALS, repeated per plane)
	 *     have no per-plane analogue either: Table 5-1's SCA program
	 *     sequence ("80h-Addr-12h-SCE-DIN-SCT-LUNSel(opt)-10h") and its
	 *     multiplane variant (Sec 5.12.5 / Figure 5-33) both load data for
	 *     ALL addressed planes in ONE burst after the LAST plane's address,
	 *     not once per plane -- so WriteDataInSetupTime (tCDL) is applied
	 *     ONCE per command, at the single CA-phase-to-DQ-phase transition,
	 *     not per plane.
	 *
	 * Only ONFI 6.0 is in scope: SCA does not exist in ONFI 5.0 (a full-text
	 * search of the ONFI 5.0 Gold specification for "SCA" found zero
	 * matches, confirmed during the M1.0 architecture phase). This profile
	 * is built only for ONFI_Revision::ONFI_6_0; DeviceParameterSet rejects
	 * ONFI_Protocol_Mode=SCA under any other revision. PI-LTT is out of
	 * scope per the M1.3 task statement and is not modeled here.
	 *
	 * M1.4a CORRECTIONS (two mandatory CA packets the M1.4 audit found
	 * entirely unmodeled; both are genuine omissions, not stylistic
	 * choices -- see the two fields' own comments below for the spec
	 * citations and the derivation of their packet counts):
	 *
	 *   1. ReadColumnChangeTime_ns -- ONFI 6.0 Sec 5.9.6 "Data Output
	 *      Sequence Restrictions" (p.161): "After the latency time
	 *      associated with a LUN-level or plane-level NAND array read
	 *      command (ie. tR), a Change Read Column Enhanced or Change Read
	 *      Column (if supported by NAND vendor) command IS REQUIRED to be
	 *      issued prior to the SCE command that enables the output of
	 *      array data from the LUN." Table 6-2 Note 4 lists "06h-E0h" as
	 *      one of its own examples of a "2 command packet" sequence,
	 *      structurally the same shape as "00h-30h" (Read Page) and
	 *      "80h-12h" (Program) -- the SAME shape ReadCANDTime/
	 *      ProgramCANDTime already use their own "N packets" convention
	 *      for. This is unconditional: it applies even to a single-plane
	 *      read, which is WHY it is a genuine SCA-specific gap and not
	 *      shared with Conventional (Conventional's 00h-Addr-30h-tR
	 *      sequence positions the column pointer as part of the initial
	 *      read command itself and needs no analogous post-tR command for
	 *      a single plane -- Conventional's OWN EXISTING
	 *      ReadDataOutSetupTime_TwoPlane/ThreePlane/FourPlane already
	 *      charge a "change column" cost of exactly 6*t_WC, i.e. 6
	 *      cycles, between EXTRA planes, which is the precedent this
	 *      field's own packet count (6) is drawn from -- not a guess).
	 *
	 *   2. ProgramConfirmTime_ns -- Table 5-1's own Program Command
	 *      Sequence row places the confirm command strictly AFTER the DQ
	 *      phase and BEFORE tPROG for BOTH protocols ("...SCT-LUNSel(opt)-
	 *      10h-tPROG" for SCA; "...DIN-10h-tPROG" for Conventional).
	 *      Table 6-2 Note 2 confirms 10h is the trailing confirm command
	 *      for both Program AND Copyback. Per the sequence notation, 10h
	 *      carries no address cycles of its own (nothing appears between
	 *      it and the preceding SCT/LUNSel), so it is irreducibly exactly
	 *      ONE CA packet -- the minimum Table 5-3's own packet-structure
	 *      definition allows for any command, not an arbitrary guess.
	 *
	 * M1.4b CORRECTIONS (M1.4b audit).  Table 5-3 lists SCE and SCT as CA
	 * packets in their own right (alongside Command/Address/SCP/NTO/
	 * LUNSel), and Table 5-1's sequence notation places them as their own
	 * steps ("...12h-SCE-DIN-SCT-LUNSel(opt)-10h..."), distinct from the
	 * command/address packets around them. M1.4a modeled only their DQ-bus
	 * EFFECT (SCE starts/resumes a burst, SCT ends one) via
	 * SCAChannelArbiter::StartOrResumeDQBurst/TerminateDQBurst, with no CA-
	 * bus occupancy charged for issuing either packet -- a real gap: like
	 * 10h, each carries no address cycles of its own in the sequence
	 * notation, so each is irreducibly exactly ONE CA packet, by the same
	 * Table 5-3 minimum-packet-size reasoning as ProgramConfirmTime_ns:
	 *
	 *   3. SCETime_ns = t_CELCLK + 1*CAPacketTime_ns = 32ns.
	 *   4. SCTTime_ns = t_CELCLK + 1*CAPacketTime_ns = 32ns.
	 *
	 * Table 4-2's Conv./SCA applicability column states "tCCS is replaced
	 * by tCCSR and tCCSW in SCA protocol" for column-changing commands
	 * (tCCS itself: "Change Column setup time... used for commands that
	 * modify the column address", i.e. exactly Change Read/Write Column).
	 * tCCSR/tCCSW are never given a numeric value anywhere in the 309-page
	 * ONFI 6.0 Final text searched for this work (a genuine cross-
	 * reference gap in the specification itself, not something this
	 * profile can supply a number for); the functionally equivalent SCA
	 * gap -- the delay from a column-change-type command to when data may
	 * actually flow -- is already covered by the already-tabulated
	 * ReadDataOutSetupTime (tSCR+tRPRE2) and t_CDL (write) this profile
	 * uses, so no separate tCCSR/tCCSW term is added on top of those.
 *
 * M1.4d CORRECTION.  ReadCANDTime/ProgramCANDTime/ReadColumnChangeTime_ns's
 * own packet count ("6" above) and EraseCANDTime's ("4") were fixed
 * literals mirroring Conventional's own equally-fixed, undocumented
 * convention (M1.4c's own audit). ONFI 6.0 Sec 6.7.1.19 (Parameter Page
 * Byte 101, "Number of Address Cycles") states this is explicitly
 * device-dependent, not a universal constant, and its own illustrative
 * convention -- used "throughout this specification" -- is 2 column + 3
 * row address cycles, not whatever smaller count a fixed "6" or "4"
 * implied. read_program_packet_count/erase_packet_count/
 * column_change_packet_count are now computed by BuildSCAProfile from
 * DeviceParameterSet::Onfi_Column_Address_Cycles/Onfi_Row_Address_Cycles
 * (reference default 2/3, or an explicit device-specific override) --
 * see ONFITimingProfiles.cpp's own derivation comment for the exact
 * "opcode + column + row [+ trailing opcode]" packet-count formula per
 * operation. SCA has no legacy call site to preserve (it does not exist
 * under ONFI 5.0 or NVDDR2), so there is no frozen-default concern here
 * the way ONFIConventionalTimingProfile's own read_program_packet_count
 * has for NVDDR2; the defaults below exist only so a profile built
 * without explicit counts (e.g. in an isolated unit test) still gets a
 * well-defined, documented value.
 *
 * M1.4d TASK 6 FINDING (tCELCLK timing-boundary review) -- DOCUMENTATION
 * ONLY, NO CODE CHANGE.  Every CA micro-phase modeled here (ReadCANDTime,
 * ProgramCANDTime, EraseCANDTime, ReadColumnChangeTime_ns,
 * ProgramConfirmTime_ns, SCETime_ns, SCTTime_ns, SuspendCANDTime) charges
 * its own, unconditional t_CELCLK term, as though every single phase
 * boundary required a fresh tCELCLK re-charge. Table 5-9's own tR2W_CA
 * row describes tCELCLK differently: "Last CA output CA_CLK falling edge
 * to the CA_CLK rising edge which starts the next header = tCACOPST +
 * tCEH2 + tCELCLK" -- i.e. tCELCLK's full re-charge is tied to a CA
 * output-to-input DIRECTION TRANSITION (the bus was just driving output,
 * e.g. ending a read burst or a prior phase's own output drive, and must
 * now re-arm to accept a new input header), not to every phase boundary
 * within one continuous, uncontended, same-LUN INPUT sequence. Read
 * literally, this suggests the common case -- a single transaction's own
 * back-to-back CA input phases on one LUN with no intervening output --
 * may not need a fresh tCELCLK at every one of these phase boundaries,
 * meaning this profile's unconditional per-phase charge is a plausible
 * OVER-count there (never an under-count: every charged instance is a
 * real, specification-cited minimum, so the direction of any correction
 * is strictly toward LESS total CA occupancy, not more).
 *
 * This is NOT acted on here. Confirming it would require establishing,
 * for every (chip, LUN) CA-bus state SCAChannelArbiter/NVMPHYONFINVDDR2's
 * dispatch tracks, which phase boundaries are genuine output-to-input
 * transitions and which are continuous same-direction input -- a change
 * to the SCA resource/dispatch state machine this checkpoint's own scope
 * explicitly excludes ("If correcting this requires broader changes to
 * the SCA resource state machine, report that separately rather than
 * introducing an unreviewed refactor"). Reported here, flagged for
 * separate architectural review, exactly as M1.4c's own audit already
 * found it and M1.4b left it; nothing about the M1.4d address-cycle
 * correction changes this finding's status one way or the other -- it is
 * carried forward unresolved, not newly discovered or newly dismissed.
 *
 * tCCSR/tCCSW (see the Table 4-2 paragraph above) remain in the same
 * state: named by the specification, never given a numeric value
 * anywhere in the 309-page ONFI 6.0 Final text, and NOT claimed here to
 * be proven equivalent to tSCR+tRPRE2/t_CDL or to any other currently-
 * modeled constant -- those are simply the closest already-tabulated
 * substitutes this profile uses for the functionally analogous gap,
 * documented as such, not as a derivation of tCCSR/tCCSW's own value. */
	struct SCATimingProfile
	{
		/* M1.5a.  ca_window_turnaround_ns/t_scd_ns/t_wpre2_ns (defaults 50,
		 * 50, 25 -- ONFI 6.0 Table 5-9's tCLKLCE+tCEH2, tSCD, tWPRE2): see
		 * this struct's own field comments below and SCAChannelArbiter.h's
		 * CA selection-window model for how they are used. Defaulted so a
		 * caller that does not yet pass them explicitly (e.g. an isolated
		 * unit test) still gets a well-defined, spec-grounded profile. */
		SCATimingProfile(double two_unit_data_in_time, double two_unit_data_out_time,
			sim_time_type ca_packet_time, sim_time_type t_celclk, sim_time_type t_dbsy,
			sim_time_type t_cdl, sim_time_type read_dq_setup_time,
			unsigned int read_program_packet_count = 7, unsigned int erase_packet_count = 5,
			unsigned int column_change_packet_count = 7,
			sim_time_type ca_window_turnaround_ns = 50,
			sim_time_type t_scd_ns = 50, sim_time_type t_wpre2_ns = 25);

		/* Shared with the Conventional profile at the same timing mode: the
		 * per-mode cycle time (Table 4-36/4-38) governs the physical
		 * data-burst rate once the DQ bus is actively transferring, and
		 * those tables are explicitly headed as applicable to both Conv.
		 * and SCA protocols -- the data RATE does not change between
		 * protocols, only how bus ownership and command/address packets are
		 * arbitrated. */
		double TwoUnitDataInTime;
		double TwoUnitDataOutTime;

		// The raw/derived constants, carried for provenance disclosure.
		sim_time_type CAPacketTime_ns; // DERIVED, see class comment
		sim_time_type t_CELCLK;
		sim_time_type t_DBSY;          // VENDOR_DEFINED
		sim_time_type t_CDL;           // = WriteDataInSetupTime
		sim_time_type ReadDataOutSetupTime; // tSCR + tRPRE2

		/* M1.5a.  CA selection-window turnaround (Table 5-9 tCLKLCE + tCEH2,
		 * 20+30=50ns default): the minimum time a FRESH selection's earliest
		 * CA_CLK edge must follow the SAME LUN's own immediately preceding
		 * release -- see SCAChannelArbiter.h's CA selection-window model.
		 * Not charged for an immediate, zero-elapsed-time continuation of
		 * that LUN's own prior window (e.g. SCT followed directly by the
		 * 10h confirm, M1.5 Gate 1 finding F1); charged, and enforced as a
		 * floor on the dispatch time (not merely added after the fact), for
		 * every genuine deassert/reassert (finding F2). */
		sim_time_type CAWindowTurnaround_ns;

		/* M1.5a.  tSCD (Table 5-9, 50ns default): SCE's own final CA_CLK
		 * edge to DQS going low. tWPRE2 (25ns default): the DQS write
		 * pre-amble duration. Used together as the EARLIEST the data-in
		 * burst may start counting from SCE's actual completion, which the
		 * program data-loading deadline (see t_CDL's own Fig 5-29 citation
		 * and startDataInBurstSCA's own comment) is the MAX against, not
		 * simply summed on top of t_CDL -- see Gate 1 finding F3. */
		sim_time_type t_SCD;
		sim_time_type t_WPRE2;

		/* M1.4a. Mandatory Change Read Column Enhanced CA phase: issued
		 * once per transaction (every plane of a multiplane read gets its
		 * own, exactly like Conventional's existing per-extra-plane
		 * change-column cost), after array-read completes and before SCE
		 * starts that transaction's own data-out burst. = t_CELCLK +
		 * 6*CAPacketTime_ns, i.e. the SAME shape and packet count as
		 * ReadCANDTime[1] (see class comment for the Table 6-2 Note 4 /
		 * Conventional-precedent justification for "6"). ONFI 6.0 Sec
		 * 5.9.6; ONFI_Protocol_Mode=SCA only -- Conventional's single-plane
		 * read needs no analogous command. */
		sim_time_type ReadColumnChangeTime_ns;

		/* M1.4a. Mandatory final program-confirm (10h) CA phase: issued
		 * once per command (not per plane -- a multiplane/one-shot bundle
		 * loads all its data in one burst, so it is confirmed once, same
		 * as WriteDataInSetupTime), after the DQ data-in burst terminates
		 * (SCT) and before FlashChip::startCommandExecution (tPROG) may
		 * run. = t_CELCLK + 1*CAPacketTime_ns, the minimum Table 5-3's
		 * packet structure allows for an address-less command (see class
		 * comment). Applies equally to copyback-write (Table 6-2 Note 2:
		 * "10h command to confirm the Program or Copyback operation"). */
		sim_time_type ProgramConfirmTime_ns;

		/* M1.4b.  SCE and SCT, modeled as their own CA-bus-occupying
		 * phases (see class comment). Both 32ns = t_CELCLK + 1 packet. */
		sim_time_type SCETime_ns;
		sim_time_type SCTTime_ns;

		// CA-bus-only command/address phase duration, per plane count.
		sim_time_type ReadCANDTime[5];
		sim_time_type ProgramCANDTime[5];
		sim_time_type EraseCANDTime[5];

		// Write's single data-loading gap (CA-phase end -> DQ-phase start),
		// applied once per command regardless of plane count (see class
		// comment). Equal to t_CDL; kept as its own named field for
		// readability at call sites.
		sim_time_type WriteDataInSetupTime;

		// A short CA packet sequence used to suspend an in-progress
		// operation, mirroring Conventional's identical treatment of program-
		// suspend and erase-suspend as the same formula (ONFIConventional
		// TimingProfile.cpp computes ProgramSuspendCommandTime and
		// EraseSuspendCommandTime identically); SCA does the same here.
		sim_time_type SuspendCANDTime;

		/* M1.4d.  The resolved packet counts this instance was actually
		 * built with, carried for provenance disclosure. */
		unsigned int ReadProgramPacketCount;
		unsigned int EraseResolvedPacketCount;
		unsigned int ColumnChangeResolvedPacketCount;
	};
}

#endif // !SCATIMINGPROFILE_H
