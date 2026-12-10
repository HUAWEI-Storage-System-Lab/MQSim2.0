// ONFI 5.0 / 6.0 NV-LPDDR4 Conventional and SCA timing profiles.
//
// WHAT THIS TEST PINS, and why it is written the way it is.
//
// Every expected duration below is a literal, arrived at by adding up the
// specification constants BY HAND -- not by calling the same equation the
// implementation uses.  A test that recomputed the formula would pass against
// any formula, including a wrong one; these literals fail if either the
// constants or the equation shape move.
//
// The specification values themselves come from:
//   ONFI 5.0  Table 4-77 (NV-LPDDR4 command and address)
//             Table 4-79 (NV-LPDDR4 data input)
//             Table 4-80 (NV-LPDDR4 data output; timing modes stop at Mode 19)
//   ONFI 6.0  Table 4-34 (command and address; note 3 covers NV-LPDDR4)
//             Table 4-36 (data input)
//             Table 4-38 (data output; timing modes continue to Mode 26)
//             section 4.15 (the timing-mode / speed-bin table)
//
// THE REVISION DIFFERENCE.  Only two constants differ between the revisions
// (tADL 400 -> 412ns, and the tDQSRE minimum, which this model does not use
// because it takes the maximum).  The substantive difference is the timing-mode
// ceiling: ONFI 5.0 stops at Mode 19 (2400 MT/s), ONFI 6.0 reaches Mode 26
// (4800 MT/s).  Both are asserted here, because "supports ONFI 6.0" must not
// reduce to "runs fast".
//
// LEGACY IS NOT TOUCHED.  The last case pins MQSim's pre-existing NV-DDR2
// constants, which do NOT match any ONFI table and are preserved deliberately.
//
// M1.4d: ADDRESS-CYCLE-DEPENDENT PACKET COUNTS.  ONFI 6.0 Sec 6.7.1.19
// (Parameter Page Byte 101) states column/row address-cycle counts are
// device-dependent; the specification's OWN documented reference convention
// ("throughout this specification examples are shown with 2-byte column
// addresses and 3-byte row addresses") is 2 column + 3 row cycles, not a
// universal hardware constant. BuildConventionalProfile/BuildSCAProfile
// therefore derive the actual command/address packet count as
// 2 + column_cycles + row_cycles (opcode + column + row + trailing confirm
// opcode) for Read/Program/Change-Read-Column-Enhanced, and 2 + row_cycles
// (erase has no column address at all) for Erase -- NOT a fixed "6" (or "4")
// for every device. Every BuildConventionalProfile/BuildSCAProfile call in
// this file that does not pass column_cycles/row_cycles explicitly gets the
// reference-default (2, 3), which resolves to 7 Read/Program packets and 5
// Erase packets -- NOT the 6/4 this file pinned before M1.4d. This is an
// intentional, specification-grounded behavior change for ONFI 5/6 NV-LPDDR4
// profiles (legacy NV-DDR2 is a completely separate, untouched code path --
// see caseLegacyUntouched -- and was never "6 packets" in the first place,
// it is simply whatever ONFIChannelNVDDR2's own hardcoded, frozen constants
// have always produced). caseAddressCycleConfigurations below demonstrates
// the 6-vs-7 (and 92ns-vs-104ns SCA) distinction directly, by building BOTH
// a 2-column/2-row and a 2-column/3-row profile side by side.

#include <algorithm>
#include <cmath>
#include <iostream>
#include <string>

#include "ONFITimingProfiles.h"

using SSD_Components::ONFIConventionalTimingProfile;
using SSD_Components::ONFI_Revision;
using SSD_Components::ONFITimingMode;
using SSD_Components::ONFITimingOverrides;
using SSD_Components::ONFITimingParam;
using SSD_Components::SCATimingProfile;
namespace ONFITiming = SSD_Components::ONFITiming;

namespace {

const char* const kTriggerMarker = "MQSIM-UNIT-TRIGGER";
int failures = 0;

void trigger(const char* what)
{
	std::cout << kTriggerMarker << " " << what << std::endl;
}

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	if (ok) {
		std::cout << "  PASS  " << what << std::endl;
		return;
	}
	failures++;
	std::cout << "  FAIL  " << what << std::endl;
	if (!detail.empty()) {
		std::cout << "          " << detail << std::endl;
	}
}

void checkEq(sim_time_type got, sim_time_type want, const std::string& what)
{
	check(got == want, what,
		"expected " + std::to_string(want) + ", got " + std::to_string(got));
}

// column_cycles/row_cycles default to (2, 3) -- the specification's own
// documented reference convention (see the M1.4d header comment above) --
// so every pre-existing call site keeps getting the same profile shape
// unless a test explicitly asks for different address-cycle counts.
ONFIConventionalTimingProfile build(ONFI_Revision rev, unsigned int mode,
	unsigned int column_cycles = 2, unsigned int row_cycles = 3)
{
	ONFITimingOverrides none;
	return ONFITiming::BuildConventionalProfile(rev, mode, none, column_cycles, row_cycles);
}

// ---------------------------------------------------------------------------
// The speed-bin table, and the rate/cycle-time relationship it encodes.
// ---------------------------------------------------------------------------
void caseModeTable()
{
	trigger("ONFITiming::ModeTable speed_bins_match_specification");

	check(ONFITiming::ModeTableSize() == 27,
		"the table carries modes 0-26",
		"size=" + std::to_string(ONFITiming::ModeTableSize()));

	ONFITimingMode m;
	check(ONFITiming::ModeInfo(15, m) && std::fabs(m.CycleTime_ns - 1.250) < 1e-9 && m.Rate_MTps == 1600,
		"Mode 15 is 1.25ns / 1600 MT/s (800MHz)");
	check(ONFITiming::ModeInfo(19, m) && std::fabs(m.CycleTime_ns - 0.833) < 1e-9 && m.Rate_MTps == 2400,
		"Mode 19 is 0.833ns / 2400 MT/s (1200MHz) -- ONFI 5.0's NV-LPDDR4 ceiling");
	check(ONFITiming::ModeInfo(26, m) && std::fabs(m.CycleTime_ns - 0.417) < 1e-9 && m.Rate_MTps == 4800,
		"Mode 26 is 0.417ns / 4800 MT/s (2400MHz) -- ONFI 6.0's NV-LPDDR4 ceiling");

	// A cycle time and a double-data-rate transfer rate are two views of one
	// number: tRC(ns) * rate(MT/s) == 2000.  Checked independently of any
	// implementation arithmetic, across the whole table.  Tolerance is
	// RELATIVE (1%), not absolute: the spec itself marks the low-speed modes'
	// clock as approximate ("~33 MHz", "~83 MHz", ...), and Rate_MTps is
	// additionally rounded to a whole MT/s, so the slowest modes carry the
	// largest absolute (though still small, ~1%) rounding error.
	bool consistent = true;
	std::string offender;
	for (unsigned int i = 0; i < ONFITiming::ModeTableSize(); i++) {
		const ONFITimingMode& e = ONFITiming::ModeTable()[i];
		const double product = e.CycleTime_ns * (double)e.Rate_MTps;
		if (std::fabs(product - 2000.0) / 2000.0 > 0.01) {
			consistent = false;
			offender = "mode " + std::to_string(e.Mode) + " -> " + std::to_string(product);
			break;
		}
	}
	check(consistent, "every mode satisfies tRC(ns) * rate(MT/s) == 2000 (double data rate), within 1%", offender);

	// Cycle times must strictly decrease as the mode index rises.
	bool monotonic = true;
	for (unsigned int i = 1; i < ONFITiming::ModeTableSize(); i++) {
		if (!(ONFITiming::ModeTable()[i].CycleTime_ns < ONFITiming::ModeTable()[i - 1].CycleTime_ns)) {
			monotonic = false;
			break;
		}
	}
	check(monotonic, "cycle time decreases strictly with mode index");
}

// ---------------------------------------------------------------------------
// Revision ceilings: the actual ONFI 5.0 / 6.0 distinction.
// ---------------------------------------------------------------------------
void caseRevisionCeilings()
{
	trigger("ONFITiming::HighestModeFor revision_ceilings_differ");

	check(ONFITiming::HighestModeFor(ONFI_Revision::ONFI_5_0) == 19,
		"ONFI 5.0 NV-LPDDR4 stops at Mode 19");
	check(ONFITiming::HighestModeFor(ONFI_Revision::ONFI_6_0) == 26,
		"ONFI 6.0 NV-LPDDR4 reaches Mode 26");

	check(ONFITiming::ModeIsLegalFor(ONFI_Revision::ONFI_5_0, 19),
		"Mode 19 is legal under ONFI 5.0");
	check(!ONFITiming::ModeIsLegalFor(ONFI_Revision::ONFI_5_0, 20),
		"Mode 20 is REJECTED under ONFI 5.0 -- 2800 MT/s is not an ONFI 5.0 speed bin");
	check(ONFITiming::ModeIsLegalFor(ONFI_Revision::ONFI_6_0, 20),
		"Mode 20 is legal under ONFI 6.0");
	check(ONFITiming::ModeIsLegalFor(ONFI_Revision::ONFI_6_0, 26),
		"Mode 26 is legal under ONFI 6.0");
	check(!ONFITiming::ModeIsLegalFor(ONFI_Revision::ONFI_6_0, 27),
		"Mode 27 does not exist in either revision");
	check(!ONFITiming::ModeIsLegalFor(ONFI_Revision::LEGACY, 0),
		"the legacy NV-DDR2 profile has no ONFI timing mode at all");
}

// ---------------------------------------------------------------------------
// Rate -> mode resolution is exact, never rounded to a neighbour.
// ---------------------------------------------------------------------------
void caseRateResolution()
{
	trigger("ONFITiming::ModeForRate rate_matches_a_speed_bin_exactly");

	unsigned int mode = 9999;
	check(ONFITiming::ModeForRate(2400, mode) && mode == 19, "2400 MT/s resolves to Mode 19");
	check(ONFITiming::ModeForRate(4800, mode) && mode == 26, "4800 MT/s resolves to Mode 26");
	check(ONFITiming::ModeForRate(1600, mode) && mode == 15, "1600 MT/s resolves to Mode 15");
	check(!ONFITiming::ModeForRate(3000, mode),
		"3000 MT/s is NOT a defined speed bin and is refused rather than rounded");
	check(!ONFITiming::ModeForRate(300, mode),
		"300 MT/s (MQSim's legacy default rate) is not an NV-LPDDR4 speed bin");
}

// ---------------------------------------------------------------------------
// ONFI 6.0 command/address durations, summed by hand.
//
// Mode 21 => tRC = tDSC = 0.625ns (3200 MT/s).  Constants (ns):
//   tCS 20, tWC 25, tWB 100, tRR 20, tADL 412, tCALS 15,
//   tWPST ceil(6.5)=7, tWPSTH 25, tRPRE 25, tDQSRE 25, tDBSY 500
//
// column_cycles/row_cycles default to (2, 3) -- ONFI 6.0 Sec 6.7.1.19's own
// documented reference convention (M1.4d) -- so N (read_program_packet_count)
// = 2+2+3 = 7, NOT the fixed "6" this file pinned before M1.4d; M
// (erase_packet_count) = 2+row_cycles = 2+3 = 5 (erase has no column address,
// per ONFI 6.0 Sec 6.21/Fig 6-28's own Block Erase sequence). See
// caseAddressCycleConfigurations for the explicit 2-column/2-row (N=6, M=4)
// case this file pinned previously, built side by side with this one.
// ---------------------------------------------------------------------------
void caseONFI6Durations()
{
	trigger("ONFITiming::BuildConventionalProfile onfi6_durations_match_hand_sum");
	const ONFIConventionalTimingProfile p = build(ONFI_Revision::ONFI_6_0, 21);

	check(p.ReadProgramPacketCount == 7, "ONFI6 reference-default (2 column + 3 row) resolves to 7 Read/Program packets");
	check(p.EraseResolvedPacketCount == 5, "ONFI6 reference-default resolves to 5 Erase packets (2 + 3 row, no column)");

	// Read: tCS + 7*tWC + tWB + tRR = 20 + 175 + 100 + 20
	checkEq(p.ReadCommandTime[1], 315, "ONFI6 single-plane read command/address = 315ns (7-packet address phase)");
	// Each extra plane inserts tDBSY + 7*tWC = 500 + 175 = 675
	checkEq(p.ReadCommandTime[2], 990,  "ONFI6 two-plane read = 990ns (+675 per extra plane)");
	checkEq(p.ReadCommandTime[3], 1665, "ONFI6 three-plane read = 1665ns");
	checkEq(p.ReadCommandTime[4], 2340, "ONFI6 four-plane read = 2340ns");

	// Program: tCS + 7*tWC + tADL + tWPST + tWPSTH + tWB = 20+175+412+7+25+100
	// = 739, PLUS the M1.4b confirm correction (t_confirm = tWC = 25, once
	// per command, see ONFIConventionalTimingProfile.h's constructor
	// comment): 739+25 = 764.
	checkEq(p.ProgramCommandTime[1], 764, "ONFI6 single-plane program command/address = 764ns (739 + 25 confirm)");
	// 20 + (150+412+7+15+100=684) + 500 + (175+412+7+25+100=719) = 1923, +25 confirm
	checkEq(p.ProgramCommandTime[2], 1948, "ONFI6 two-plane program = 1948ns (1923 + 25 confirm)");
	checkEq(p.ProgramCommandTime[3], 3132, "ONFI6 three-plane program = 3132ns (3107 + 25 confirm)");
	checkEq(p.ProgramCommandTime[4], 4316, "ONFI6 four-plane program = 4316ns (4291 + 25 confirm)");

	// Erase: tCS + 5*tWC + tWB = 20 + 125 + 100; each extra plane adds tDBSY+5*tWC+tWB = 725
	checkEq(p.EraseCommandTime[1], 245,  "ONFI6 single-plane erase = 245ns (5-packet, row-only address phase)");
	checkEq(p.EraseCommandTime[2], 970,  "ONFI6 two-plane erase = 970ns");
	checkEq(p.EraseCommandTime[3], 1695, "ONFI6 three-plane erase = 1695ns");
	checkEq(p.EraseCommandTime[4], 2420, "ONFI6 four-plane erase = 2420ns");

	// Suspend: tCS + 3*tWC = 20 + 75 (fixed "3", not address-cycle-dependent)
	checkEq(p.ProgramSuspendCommandTime, 95, "ONFI6 program-suspend command = 95ns");
	checkEq(p.EraseSuspendCommandTime,   95, "ONFI6 erase-suspend command = 95ns");

	// Data-out setup: tRPRE + tDQSRE = 25 + 25 (no address-cycle dependency)
	checkEq(p.ReadDataOutSetupTime, 50, "ONFI6 read data-out setup = 50ns (tRPRE + tDQSRE)");

	// tWPST is specified as 6.5ns and the clock is integer ns, so a MINIMUM
	// rounds up: 6 would violate the specification.
	checkEq(p.t_WPST, 7, "tWPST 6.5ns quantises UP to 7ns (a minimum must not be undercut)");
	checkEq(p.t_ADL, 412, "ONFI6 tADL is 412ns (Table 4-34)");
}

// ---------------------------------------------------------------------------
// ONFI 5.0, and the tADL-driven delta that distinguishes it.
// ---------------------------------------------------------------------------
void caseONFI5Durations()
{
	trigger("ONFITiming::BuildConventionalProfile onfi5_differs_from_onfi6_by_tADL");
	const ONFIConventionalTimingProfile p5 = build(ONFI_Revision::ONFI_5_0, 19);
	const ONFIConventionalTimingProfile p6 = build(ONFI_Revision::ONFI_6_0, 19);

	checkEq(p5.t_ADL, 400, "ONFI5 tADL is 400ns (Table 4-77)");

	// Read command/address does not involve tADL, so the revisions agree there.
	checkEq(p5.ReadCommandTime[1], 315, "ONFI5 single-plane read = 315ns (7-packet address phase)");
	check(p5.ReadCommandTime[1] == p6.ReadCommandTime[1],
		"read command/address is identical across revisions (it has no tADL term)");

	// Program carries tADL once per address phase: one plane => 12ns apart.
	// 727 + 25 confirm (M1.4b, same t_confirm for both revisions -- it does
	// not involve tADL, so the 12ns/24ns deltas below are unaffected by it).
	checkEq(p5.ProgramCommandTime[1], 752, "ONFI5 single-plane program = 752ns (727 + 25 confirm)");
	check(p6.ProgramCommandTime[1] - p5.ProgramCommandTime[1] == 12,
		"single-plane program differs by exactly 12ns, the tADL delta",
		"p5=" + std::to_string(p5.ProgramCommandTime[1]) + " p6=" + std::to_string(p6.ProgramCommandTime[1]));
	// Two planes carry two address phases => twice the delta. This delta is
	// independent of the address-cycle packet count (N/N1 cancel out of the
	// subtraction), so it is unaffected by the M1.4d default change.
	check(p6.ProgramCommandTime[2] - p5.ProgramCommandTime[2] == 24,
		"two-plane program differs by 24ns -- the delta scales with address phases",
		"p5=" + std::to_string(p5.ProgramCommandTime[2]) + " p6=" + std::to_string(p6.ProgramCommandTime[2]));

	// Erase has no tADL either.
	check(p5.EraseCommandTime[1] == p6.EraseCommandTime[1],
		"erase command/address is identical across revisions");
}

// ---------------------------------------------------------------------------
// Data-burst duration, derived independently from the transfer rate.
//
// The implementation computes (bytes / width / 2) * tRC.  An independent route
// to the same quantity: at R MT/s on a W-byte bus the channel moves R*W/1000
// bytes per ns, so the burst takes bytes*1000/(R*W) ns.  Both must agree.
// Unaffected by M1.4d: the data-burst formula has no address-cycle term.
// ---------------------------------------------------------------------------
void caseDataBurstTiming()
{
	trigger("ONFITiming::BuildConventionalProfile data_burst_matches_transfer_rate");

	struct Cell { unsigned int mode; unsigned int rate; unsigned int width; unsigned int bytes; };
	const Cell cells[] = {
		{ 21, 3200, 1, 16832 },  // 16KiB page + 448B metadata, 1-byte bus
		{ 26, 4800, 1, 16832 },
		{ 19, 2400, 2, 16832 },
		{ 15, 1600, 1,  4096 }
	};

	for (unsigned int i = 0; i < sizeof(cells) / sizeof(cells[0]); i++) {
		const Cell& c = cells[i];
		const ONFIConventionalTimingProfile p = build(ONFI_Revision::ONFI_6_0, c.mode);

		// What the model will compute (same expression ONFIChannelBase uses).
		const double modelled = ((double)c.bytes / (double)c.width / 2.0) * p.TwoUnitDataInTime;
		// Independent derivation straight from the advertised transfer rate.
		const double from_rate = (double)c.bytes * 1000.0 / ((double)c.rate * (double)c.width);

		const std::string label = "mode " + std::to_string(c.mode) + " @" + std::to_string(c.rate)
			+ " MT/s, width " + std::to_string(c.width) + ", " + std::to_string(c.bytes) + "B";
		check(std::fabs(modelled - from_rate) / from_rate < 0.002,
			"data burst agrees with the rate-derived duration: " + label,
			"modelled=" + std::to_string(modelled) + " from_rate=" + std::to_string(from_rate));
	}

	// Doubling the rate halves the burst.
	const ONFIConventionalTimingProfile fast = build(ONFI_Revision::ONFI_6_0, 26); // 4800
	const ONFIConventionalTimingProfile slow = build(ONFI_Revision::ONFI_6_0, 19); // 2400
	check(std::fabs(slow.TwoUnitDataInTime / fast.TwoUnitDataInTime - 2.0) < 0.01,
		"2400 MT/s takes twice as long per unit as 4800 MT/s",
		"slow=" + std::to_string(slow.TwoUnitDataInTime) + " fast=" + std::to_string(fast.TwoUnitDataInTime));

	// Command/address timing is rate-independent: it is set by tCS/tWC/tWB/tRR,
	// none of which are functions of the data rate.
	check(fast.ReadCommandTime[1] == slow.ReadCommandTime[1],
		"command/address duration does NOT change with transfer rate -- only the data burst does");
}

// ---------------------------------------------------------------------------
// M1.3 Stage B.  SCA (Separate Command Address) command/address durations,
// summed by hand from ONFI 6.0 Table 5-9 -- same discipline as
// caseONFI6Durations above: these are independent literals, not a
// re-evaluation of SCATimingProfile's own formula.
//
// Mode 21 => tRC = tDSC = 0.625ns (3200 MT/s, identical to Conventional:
// Table 4-36/4-38 apply the same per-mode cycle time to both protocols).
// Constants (ns): tCELCLK=20, tCACI=4, tCDL=400, tSCR=50, tRPRE2=30,
// tDBSY=500 (VENDOR_DEFINED, same constant Conventional reuses).
//
// CAPacketTime is DERIVED, not tabulated: one CA input packet (Table 5-3) is
// a 4-bit header + 8-bit body = 12 bits; CA[1:0] is a 2-bit DDR bus = 4
// bits/cycle; 12/4 = 3 cycles; at tCACI(min)=4ns/cycle that is 3*4 = 12ns.
//
// column_cycles/row_cycles again default to (2, 3) -- see the M1.4d header
// comment -- so read_program_packet_count = column_change_packet_count =
// 2+2+3 = 7 and erase_packet_count = 2+3 = 5.
// ---------------------------------------------------------------------------
void caseSCADurations()
{
	trigger("ONFITiming::BuildSCAProfile sca_durations_match_hand_sum");
	const SCATimingProfile p = ONFITiming::BuildSCAProfile(21);

	check(p.ReadProgramPacketCount == 7, "SCA reference-default resolves to 7 Read/Program CA packets");
	check(p.EraseResolvedPacketCount == 5, "SCA reference-default resolves to 5 Erase CA packets");
	check(p.ColumnChangeResolvedPacketCount == 7, "SCA reference-default resolves to 7 Change-Read-Column-Enhanced CA packets");

	checkEq(p.CAPacketTime_ns, 12, "derived CA packet time = 3 cycles * 4ns = 12ns");
	checkEq(p.t_CELCLK, 20, "tCELCLK = 20ns (Table 5-9)");
	checkEq(p.t_DBSY, 500, "tDBSY is VENDOR_DEFINED, the same 500ns Conventional reuses");
	checkEq(p.t_CDL, 400, "tCDL = 400ns (Table 5-9)");
	checkEq(p.ReadDataOutSetupTime, 80, "read data-out setup = tSCR + tRPRE2 = 50 + 30 = 80ns");

	// Read: tCELCLK + 7*CAPacketTime = 20 + 84
	checkEq(p.ReadCANDTime[1], 104, "SCA single-plane read CA-phase = 104ns (7-packet address phase)");
	// Each extra plane: + tDBSY + 7*CAPacketTime = 500 + 84 = 584
	checkEq(p.ReadCANDTime[2], 688,  "SCA two-plane read CA-phase = 688ns (+584 per extra plane)");
	checkEq(p.ReadCANDTime[3], 1272, "SCA three-plane read CA-phase = 1272ns");
	checkEq(p.ReadCANDTime[4], 1856, "SCA four-plane read CA-phase = 1856ns");

	// Erase: tCELCLK + 5*CAPacketTime = 20 + 60
	checkEq(p.EraseCANDTime[1], 80,   "SCA single-plane erase CA-phase = 80ns (5-packet, row-only address phase)");
	// Each extra plane: + tDBSY + 5*CAPacketTime = 500 + 60 = 560
	checkEq(p.EraseCANDTime[2], 640,  "SCA two-plane erase CA-phase = 640ns (+560 per extra plane)");
	checkEq(p.EraseCANDTime[3], 1200, "SCA three-plane erase CA-phase = 1200ns");
	checkEq(p.EraseCANDTime[4], 1760, "SCA four-plane erase CA-phase = 1760ns");

	// Program: tCELCLK + 7*CAPacketTime = 20 + 84 (only the LAST plane
	// carries the full 7-packet count; see SCATimingProfile.cpp's comment).
	checkEq(p.ProgramCANDTime[1], 104,   "SCA single-plane program CA-phase = 104ns");
	// Each earlier plane: tDBSY + 6*CAPacketTime = 500 + 72 = 572, inserted
	// before the final plane's 7-packet phase.
	checkEq(p.ProgramCANDTime[2], 676,  "SCA two-plane program CA-phase = 676ns (20 + 572 + 84)");
	checkEq(p.ProgramCANDTime[3], 1248, "SCA three-plane program CA-phase = 1248ns (20 + 2*572 + 84)");
	checkEq(p.ProgramCANDTime[4], 1820, "SCA four-plane program CA-phase = 1820ns (20 + 3*572 + 84)");

	// Write's single data-loading gap equals tCDL, applied once per command
	// regardless of plane count (data for all planes loads in ONE burst).
	checkEq(p.WriteDataInSetupTime, 400, "SCA write data-in setup = tCDL = 400ns");

	// Suspend: tCELCLK + 3*CAPacketTime = 20 + 36 (fixed "3", not
	// address-cycle-dependent)
	checkEq(p.SuspendCANDTime, 56, "SCA suspend CA-phase = 56ns");

	// ---- M1.4a corrections, M1.4d-corrected packet counts: two mandatory CA
	// packets the M1.4 audit found entirely unmodeled (ONFI 6.0 Sec 5.9.6 and
	// Table 5-1/6-2 respectively). Hand-derived exactly like every value
	// above -- not a re-evaluation of SCATimingProfile's own formula.
	//
	// Change Read Column Enhanced (06h-Col-Row-E0h, ONFI 6.0 Sec 6.21 Fig
	// 6-28) re-sends the FULL column+row address -- the same "opcode +
	// address + confirm" shape as a plain Read, confirmed independently
	// against the spec's own figure in the M1.4c/M1.4d audits -- so it gets
	// the IDENTICAL formula (2 + column_cycles + row_cycles), not a
	// separately-justified packet count:
	//   tCELCLK + 7*CAPacketTime = 20 + 7*12 = 104ns
	// (M1.4c found this exact 104ns figure as one of two candidate
	// derivations, but could not PROVE 7 over 6 as a single universal
	// packet count; M1.4d resolves the dispute by making the count
	// geometry-aware rather than fixed -- see caseAddressCycleConfigurations
	// for the 2-column/2-row configuration where this same formula
	// legitimately yields 92ns instead, the OTHER candidate from the M1.4c
	// audit.)
	checkEq(p.ReadColumnChangeTime_ns, 104,
		"SCA mandatory Change Read Column Enhanced CA phase = 104ns at the (2,3) reference default (Sec 5.9.6/6.21)");
	check(p.ReadColumnChangeTime_ns == p.ReadCANDTime[1],
		"the column-change phase has the SAME duration as the initial read CA phase at this "
		"configuration -- both resolve the IDENTICAL '2+column_cycles+row_cycles' formula, "
		"not because they share one underlying field");

	// 10h program-confirm (after SCT, before tPROG): irreducibly ONE CA
	// packet -- per Table 5-1's sequence notation ("...SCT-LUNSel(opt)-
	// 10h-tPROG") nothing appears between 10h and what precedes it, so it
	// carries no address cycles and is NOT a function of column/row cycles;
	// Table 5-3's packet structure fixes the minimum duration of any single
	// command packet at CAPacketTime_ns:
	//   tCELCLK + 1*CAPacketTime = 20 + 12 = 32ns
	checkEq(p.ProgramConfirmTime_ns, 32,
		"SCA mandatory 10h program-confirm CA phase = 32ns (Table 5-1/6-2 Note 2)");

	// M1.4b: SCE and SCT, each its own CA packet (Table 5-3), each
	// irreducibly ONE packet by the same reasoning as 10h above --
	// Table 5-1's sequence notation ("...12h-SCE-DIN-SCT-LUNSel(opt)-
	// 10h...") shows neither carries address cycles of its own:
	//   tCELCLK + 1*CAPacketTime = 20 + 12 = 32ns (both)
	checkEq(p.SCETime_ns, 32, "SCA mandatory SCE CA phase = 32ns (Table 5-1/5-3)");
	checkEq(p.SCTTime_ns, 32, "SCA mandatory SCT CA phase = 32ns (Table 5-1/5-3)");
	check(p.SCETime_ns == p.SCTTime_ns && p.SCTTime_ns == p.ProgramConfirmTime_ns,
		"SCE, SCT and 10h share the same duration -- all three are irreducibly "
		"one address-less CA packet under the same Table 5-3 minimum");

	// The data-burst RATE is shared with Conventional at the same mode: this
	// is Table 4-36/4-38's own claim, checked independently here rather than
	// assumed.
	const ONFIConventionalTimingProfile conv = build(ONFI_Revision::ONFI_6_0, 21);
	check(std::fabs(p.TwoUnitDataInTime - conv.TwoUnitDataInTime) < 1e-9,
		"SCA's data-in burst rate is identical to Conventional's at the same mode (Table 4-36)");
	check(std::fabs(p.TwoUnitDataOutTime - conv.TwoUnitDataOutTime) < 1e-9,
		"SCA's data-out burst rate is identical to Conventional's at the same mode (Table 4-38)");

	// A different mode changes the CA-phase NOT AT ALL (tCELCLK/tCACI are
	// not functions of the data rate) but changes the data-burst rate.
	const SCATimingProfile p26 = ONFITiming::BuildSCAProfile(26);
	check(p26.ReadCANDTime[1] == p.ReadCANDTime[1],
		"SCA CA-phase duration does NOT change with transfer rate -- only the data burst does");
	check(p26.TwoUnitDataInTime < p.TwoUnitDataInTime,
		"a higher timing mode (26 vs 21) yields a shorter SCA data-burst unit time");

	// ---- tCDL anchoring (M1.4a Step 5) ---------------------------------
	// Table 5-9's own Note 1 cross-checks tCDL against Conventional's tADL:
	// tCDL = tADL - 3*tCACI. ONFI 6.0 tADL = 412ns (Table 4-34, already
	// pinned in caseONFI6Durations); 3*tCACI = 3*4 = 12ns. 412 - 12 = 400,
	// matching the table's own directly-tabulated minimum exactly -- this
	// is NOT a coincidence the implementation could get wrong silently: if
	// CAPacketTime_ns or tCACI ever changed, this independent cross-check
	// would catch a tCDL that no longer agrees with the Note 1 relationship,
	// even though t_CDL itself is read as a literal constant, not computed
	// from tADL, in the implementation. (tADL is not a function of
	// column/row address cycles, so this cross-check is unaffected by
	// M1.4d.)
	{
		const ONFIConventionalTimingProfile onfi6 = build(ONFI_Revision::ONFI_6_0, 21);
		const sim_time_type cross_checked_tCDL = onfi6.t_ADL - 3 * 4; // 3*tCACI(min)
		checkEq(p.t_CDL, cross_checked_tCDL,
			"tCDL agrees with Table 5-9 Note 1's own cross-check: tADL - 3*tCACI = 412 - 12 = 400ns");
	}
	// tCDL is charged EXACTLY ONCE per command (in WriteDataInSetupTime, at
	// the CA-phase-to-DQ-phase transition) -- not summed again with tSCD
	// (50ns) or tWPRE2 (25ns) on top, which the spec's own Table 5-9 row
	// for tCDL explicitly describes as sub-phases ALREADY INSIDE the
	// 12h-to-DIN-start gap, not additional intervals stacked after it.
	check(p.WriteDataInSetupTime == p.t_CDL,
		"WriteDataInSetupTime equals t_CDL exactly -- tSCD/tWPRE2 are not added again on top "
		"(they are sub-phases Table 5-9 already describes as occurring INSIDE the tCDL window)");

	const std::string sourcing = ONFITiming::DescribeSCAParameterSourcing();
	check(sourcing.find("CAPacketTime=DERIVED(Table5-3+Table5-9)") != std::string::npos,
		"the sourcing record discloses CAPacketTime as DERIVED, not tabulated");
	check(sourcing.find("t_DBSY=VENDOR_DEFINED") != std::string::npos,
		"the sourcing record discloses tDBSY as VENDOR_DEFINED, same as Conventional");
	check(sourcing.find("ReadColumnChangeTime=DERIVED") != std::string::npos,
		"the sourcing record discloses the new Change Read Column Enhanced phase's provenance");
	check(sourcing.find("ProgramConfirmTime=DERIVED") != std::string::npos,
		"the sourcing record discloses the new 10h confirm phase's provenance");
	check(sourcing.find("SCETime=DERIVED") != std::string::npos,
		"the sourcing record discloses SCE's own CA-phase provenance (M1.4b)");
	check(sourcing.find("SCTTime=DERIVED") != std::string::npos,
		"the sourcing record discloses SCT's own CA-phase provenance (M1.4b)");
	check(sourcing.find("SuspendCANDTime=NOT_ONFI_SPECIFIED") != std::string::npos,
		"the sourcing record now discloses SuspendCANDTime -- a full-text search of the "
		"309-page ONFI 6.0 Final specification for \"suspend\" returns zero matches, so "
		"this value is NOT an ONFI requirement, unlike every other field disclosed here "
		"(M1.4 audit Task 5/6 finding; previously this field was computed and reported as "
		"an effective parameter but never appeared in this sourcing string at all)");
	check(sourcing.find("ONFI_Column_Address_Cycles=ONFI6.0:Sec6.7.1.19-reference-default(2)") != std::string::npos,
		"the sourcing record discloses the resolved column address-cycle count and its "
		"reference-default (not user-override) source (M1.4d)");
	check(sourcing.find("ONFI_Row_Address_Cycles=ONFI6.0:Sec6.7.1.19-reference-default(3)") != std::string::npos,
		"the sourcing record discloses the resolved row address-cycle count and its "
		"reference-default source (M1.4d)");
	check(sourcing.find("ColumnChangeResolvedPacketCount=DERIVED") != std::string::npos,
		"the sourcing record discloses the resolved Change-Read-Column-Enhanced packet count's "
		"derivation (M1.4d)");
}

// ---------------------------------------------------------------------------
// M1.4d.  Address-cycle configurations: the 6-vs-7 (Conventional) and
// 92ns-vs-104ns (SCA) distinction, demonstrated directly by building BOTH a
// 2-column/2-row and a 2-column/3-row profile side by side, rather than
// relying on one of them being "the default". A 2-column/2-row device
// reproduces EXACTLY the fixed packet counts (6 Read/Program, 4 Erase) and
// EXACTLY the 92ns SCA Change-Read-Column-Enhanced duration this file (and
// the M1.4a/b/c work before it) pinned prior to M1.4d -- proving that value
// was never "wrong", only device-specific; a 2-column/3-row device -- the
// specification's own documented reference convention -- legitimately needs
// 7/5 packets and 104ns, the OTHER figure M1.4c's audit found but could not
// prove over the first. Both are correct for their respective geometries;
// neither is a universal constant. This is the central, specification-
// grounded resolution M1.4d's geometry-aware design delivers.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// M1.5a.  The program data-in burst's earliest legal start (Gate 1 finding
// F3): a MAXIMUM of two independent absolute deadlines, never their sum.
// ONFI 6.0 Table 5-9's own tCDL row is measured from the 12h command's final
// CA_CLK edge (Fig 5-29's tCDL bracket spans from there THROUGH the entire
// SCE packet to just before the data burst), so SCE's own duration is
// already nested inside tCDL's 400ns window in the common case; tSCD(50)+
// tWPRE2(25) are the SEPARATE, SCE-completion-anchored floor that binds
// instead whenever SCE itself was delayed past that window by CA contention.
//
// This does NOT drive NVMPHYONFINVDDR2::startDataInBurstSCA directly (that
// needs a running Engine -- see test_sca_dispatch.py for the end-to-end,
// protocol-level consequences of the real dispatch code, confirmed
// unaffected by this correction). It is an INDEPENDENT derivation of the
// max-of-two-deadlines design Stage 4 specifies, built from this profile's
// own real t_CDL/t_SCD/t_WPRE2/t_CELCLK/CAPacketTime_ns constants -- not a
// restatement of the implementation's own expression.
// ---------------------------------------------------------------------------
void caseProgramDataLoadingDeadline()
{
	trigger("SCATimingProfile program_data_loading_deadline_is_a_maximum_not_a_sum");
	const SCATimingProfile p = ONFITiming::BuildSCAProfile(21);

	checkEq(p.t_CDL, 400, "tCDL = 400ns (Table 5-9)");
	checkEq(p.t_SCD, 50, "tSCD = 50ns (Table 5-9)");
	checkEq(p.t_WPRE2, 25, "tWPRE2 = 25ns (Table 5-9)");
	checkEq(p.CAWindowTurnaround_ns, 50, "CA selection-window turnaround = tCLKLCE(20)+tCEH2(30) = 50ns (Table 5-9)");

	// Scenario A (uncontended): SCE runs as an immediate, same-instant
	// continuation of 12h's own CA phase (costs only CAPacketTime_ns, no
	// fresh tCELCLK -- see scheduleCAPhase's own M1.5a comment and Fig
	// 5-29's touching "12h | SCE" boxes), well inside the 400ns tCDL window.
	{
		const sim_time_type t12h = 10000;
		const sim_time_type tsce = t12h + p.CAPacketTime_ns; // continuation: +12ns
		const sim_time_type tcdl_deadline = t12h + p.t_CDL;
		const sim_time_type sce_deadline = tsce + p.t_SCD + p.t_WPRE2;
		check(tcdl_deadline > sce_deadline,
			"uncontended: tCDL's own deadline (12h-completion + 400ns) is LATER than SCE's "
			"completion-plus-75ns floor -- tCDL alone governs",
			"tcdl_deadline=" + std::to_string(tcdl_deadline) + " sce_deadline=" + std::to_string(sce_deadline));
		checkEq(std::max(tcdl_deadline, sce_deadline), t12h + 400,
			"data burst starts at 12h-completion + tCDL exactly -- not a moment later, "
			"since SCE's own 12ns is already inside that window, not stacked on top of it");
	}

	// Scenario B (contended): a DIFFERENT LUN holds the CA bus for 1000ns
	// after 12h completes, so THIS LUN's SCE only runs after that -- a
	// genuinely FRESH selection (t_CELCLK + 1 packet), pushing SCE's own
	// completion, and therefore the data-loading floor anchored to it, past
	// the nominal tCDL deadline. Stage 4's explicit contended case.
	{
		const sim_time_type t12h = 10000;
		const sim_time_type contention_delay = 1000;
		const sim_time_type tsce = t12h + contention_delay + p.t_CELCLK + p.CAPacketTime_ns;
		const sim_time_type tcdl_deadline = t12h + p.t_CDL;
		const sim_time_type sce_deadline = tsce + p.t_SCD + p.t_WPRE2;
		check(sce_deadline > tcdl_deadline,
			"contended: SCE's delayed completion pushes its own floor PAST the nominal tCDL "
			"deadline -- the data burst must wait for the later one",
			"tcdl_deadline=" + std::to_string(tcdl_deadline) + " sce_deadline=" + std::to_string(sce_deadline));
		checkEq(std::max(tcdl_deadline, sce_deadline), sce_deadline,
			"the data burst starts at SCE's own completion-plus-75ns floor, not silently "
			"clipped back to the nominal (now-already-passed) tCDL deadline");
	}
}

void caseAddressCycleConfigurations()
{
	trigger("ONFITiming::BuildConventionalProfile and BuildSCAProfile address_cycle_configurations_both_correct");

	// ---- 2 column + 2 row: N=6, M=4 (Conventional); N=K=6, M=4 (SCA) -----
	{
		const ONFIConventionalTimingProfile conv = build(ONFI_Revision::ONFI_6_0, 21, /*column_cycles=*/2, /*row_cycles=*/2);
		check(conv.ReadProgramPacketCount == 6, "2-column/2-row resolves to 6 Read/Program packets");
		check(conv.EraseResolvedPacketCount == 4, "2-column/2-row resolves to 4 Erase packets (2 + 2 row)");
		checkEq(conv.ReadCommandTime[1], 290, "2-column/2-row Conventional read = 290ns (6-packet address phase)");
		checkEq(conv.ProgramCommandTime[1], 739, "2-column/2-row Conventional program = 739ns (714 + 25 confirm)");
		checkEq(conv.EraseCommandTime[1], 220, "2-column/2-row Conventional erase = 220ns (4-packet, row-only)");

		const SCATimingProfile sca = ONFITiming::BuildSCAProfile(21, /*column_cycles=*/2, /*row_cycles=*/2);
		check(sca.ReadProgramPacketCount == 6, "2-column/2-row SCA resolves to 6 Read/Program CA packets");
		check(sca.EraseResolvedPacketCount == 4, "2-column/2-row SCA resolves to 4 Erase CA packets");
		check(sca.ColumnChangeResolvedPacketCount == 6, "2-column/2-row SCA resolves to 6 Change-Read-Column-Enhanced CA packets");
		checkEq(sca.ReadCANDTime[1], 92, "2-column/2-row SCA read CA-phase = 92ns");
		checkEq(sca.EraseCANDTime[1], 68, "2-column/2-row SCA erase CA-phase = 68ns");
		checkEq(sca.ReadColumnChangeTime_ns, 92,
			"2-column/2-row SCA Change Read Column Enhanced = 92ns -- the SAME figure M1.4a/b/c "
			"pinned, now proven correct for THIS geometry specifically, not universally");
	}

	// ---- 2 column + 3 row (the reference default): N=7, M=5; N=K=7 (SCA) --
	{
		const ONFIConventionalTimingProfile conv = build(ONFI_Revision::ONFI_6_0, 21, /*column_cycles=*/2, /*row_cycles=*/3);
		check(conv.ReadProgramPacketCount == 7, "2-column/3-row resolves to 7 Read/Program packets");
		check(conv.EraseResolvedPacketCount == 5, "2-column/3-row resolves to 5 Erase packets (2 + 3 row)");
		checkEq(conv.ReadCommandTime[1], 315, "2-column/3-row Conventional read = 315ns (7-packet address phase)");
		checkEq(conv.ProgramCommandTime[1], 764, "2-column/3-row Conventional program = 764ns (739 + 25 confirm)");
		checkEq(conv.EraseCommandTime[1], 245, "2-column/3-row Conventional erase = 245ns (5-packet, row-only)");

		const SCATimingProfile sca = ONFITiming::BuildSCAProfile(21, /*column_cycles=*/2, /*row_cycles=*/3);
		check(sca.ReadProgramPacketCount == 7, "2-column/3-row SCA resolves to 7 Read/Program CA packets");
		check(sca.EraseResolvedPacketCount == 5, "2-column/3-row SCA resolves to 5 Erase CA packets");
		check(sca.ColumnChangeResolvedPacketCount == 7, "2-column/3-row SCA resolves to 7 Change-Read-Column-Enhanced CA packets");
		checkEq(sca.ReadCANDTime[1], 104, "2-column/3-row SCA read CA-phase = 104ns");
		checkEq(sca.EraseCANDTime[1], 80, "2-column/3-row SCA erase CA-phase = 80ns");
		checkEq(sca.ReadColumnChangeTime_ns, 104,
			"2-column/3-row SCA Change Read Column Enhanced = 104ns -- the OTHER figure M1.4c's "
			"audit found, now proven correct for THIS (the specification's own reference) "
			"geometry, resolving the 92-vs-104 dispute by making both correct, each for its "
			"own device");
	}

	// ---- A larger column count changes ONLY the column-dependent term -----
	{
		const ONFIConventionalTimingProfile wide_column = build(ONFI_Revision::ONFI_6_0, 21, /*column_cycles=*/4, /*row_cycles=*/3);
		check(wide_column.ReadProgramPacketCount == 9, "4-column/3-row resolves to 9 Read/Program packets (2+4+3)");
		check(wide_column.EraseResolvedPacketCount == 5,
			"erase packet count is UNAFFECTED by column_cycles -- erase has no column address at all");
		checkEq(wide_column.EraseCommandTime[1], 245,
			"erase timing is identical to the 2-column/3-row case -- column_cycles never reaches the erase formula");
	}
}

// ---------------------------------------------------------------------------
// Overrides, and the sourcing record that must disclose them.
// ---------------------------------------------------------------------------
void caseOverrides()
{
	trigger("ONFITiming::BuildConventionalProfile overrides_win_and_are_disclosed");

	ONFITimingOverrides ov;
	ov.Set(ONFITimingParam::t_ADL, 123);
	const ONFIConventionalTimingProfile p = ONFITiming::BuildConventionalProfile(
		ONFI_Revision::ONFI_6_0, 21, ov);

	checkEq(p.t_ADL, 123, "an overridden tADL replaces the specification value");
	// 20 + 175 + 123 + 7 + 25 + 100 = 450, + 25 confirm (M1.4b) = 475
	// (reference-default 7-packet address phase, M1.4d)
	checkEq(p.ProgramCommandTime[1], 475, "the override propagates into the derived program duration");
	checkEq(p.t_CS, 20, "parameters that were not overridden keep their specification value");

	const std::string sourcing = ONFITiming::DescribeParameterSourcing(ONFI_Revision::ONFI_6_0, ov);
	check(sourcing.find("t_ADL=USER_OVERRIDE") != std::string::npos,
		"the sourcing record marks tADL as USER_OVERRIDE");
	check(sourcing.find("t_CS=ONFI6.0:Table4-34") != std::string::npos,
		"the sourcing record cites the table for parameters taken from the specification");
	check(sourcing.find("t_CCS=VENDOR_DEFINED") != std::string::npos,
		"tCCS is disclosed as VENDOR_DEFINED -- ONFI gives it no numeric value");
	check(sourcing.find("t_DBSY=VENDOR_DEFINED") != std::string::npos,
		"tDBSY is disclosed as VENDOR_DEFINED -- ONFI calls it optional, see vendor datasheet");

	const std::string sourcing5 = ONFITiming::DescribeParameterSourcing(ONFI_Revision::ONFI_5_0, ONFITimingOverrides());
	check(sourcing5.find("t_ADL=ONFI5.0:Table4-77") != std::string::npos,
		"ONFI 5.0 sourcing cites its own command/address table");

	// M1.4b: the Conventional confirm-command correction is disclosed too,
	// for both revisions -- it is not an override-table slot (nothing to
	// mark USER_OVERRIDE), just a cited derivation appended once.
	check(sourcing.find("t_confirm=DERIVED(ONFI6.0:Table4-34:t_WC") != std::string::npos,
		"ONFI 6.0 sourcing discloses the confirm-command correction and its table");
	check(sourcing5.find("t_confirm=DERIVED(ONFI5.0:Table4-77:t_WC") != std::string::npos,
		"ONFI 5.0 sourcing discloses the confirm-command correction and its own table");

	// M1.4d: the resolved address-cycle counts and derived packet counts are
	// disclosed with their default source, even when the call did not pass
	// explicit column_cycles/row_cycles (both calls above rely on this
	// function's own (2,3) defaults).
	check(sourcing.find("ONFI_Column_Address_Cycles=ONFI6.0:Sec6.7.1.19-reference-default(2)") != std::string::npos,
		"the sourcing record discloses the column address-cycle count (reference default) (M1.4d)");
	check(sourcing.find("ONFI_Row_Address_Cycles=ONFI6.0:Sec6.7.1.19-reference-default(3)") != std::string::npos,
		"the sourcing record discloses the row address-cycle count (reference default) (M1.4d)");
	check(sourcing.find("ReadProgramPacketCount=DERIVED(2+column_cycles+row_cycles)") != std::string::npos,
		"the sourcing record discloses how the Read/Program packet count was derived (M1.4d)");
	check(sourcing.find("EraseResolvedPacketCount=DERIVED(2+row_cycles)") != std::string::npos,
		"the sourcing record discloses how the Erase packet count was derived, and that it does "
		"not depend on column_cycles (M1.4d)");
}

// ---------------------------------------------------------------------------
// The legacy NV-DDR2 constants are NOT re-derived from the specifications.
// ---------------------------------------------------------------------------
void caseLegacyUntouched()
{
	trigger("ONFIConventionalTimingProfile legacy_nvddr2_constants_preserved");

	// Exactly the defaults ONFIChannelNVDDR2 has always applied -- this
	// constructor call never passes read_program_packet_count/
	// erase_packet_count, so it gets their defaults (6, 4), completely
	// independent of BuildConventionalProfile/BuildSCAProfile's own M1.4d
	// address-cycle derivation (ONFIChannelNVDDR2.cpp never calls either
	// Build* function at all).
	const ONFIConventionalTimingProfile legacy(6, 6, 500, 20, 20, 100, 25, 70, 15, 15, 15, 100, 300, 6, 15);

	check(legacy.ReadProgramPacketCount == 6 && legacy.EraseResolvedPacketCount == 4,
		"legacy's constructor defaults (6 Read/Program, 4 Erase) are completely untouched by M1.4d");
	checkEq(legacy.ReadCommandTime[1], 290, "legacy single-plane read = 290ns");
	// 20 + 150 + 70 + 6 + 15 + 100. M1.4b's model_confirm_command defaults
	// to false and this constructor call never passes it -- legacy stays
	// at 361, NOT 386, proving the ONFI5/6-only confirm correction left
	// legacy completely untouched.
	checkEq(legacy.ProgramCommandTime[1], 361,
		"legacy single-plane program = 361ns, UNCHANGED by the M1.4b Conventional "
		"confirm correction (model_confirm_command defaults to false)");
	checkEq(legacy.EraseCommandTime[1], 220, "legacy single-plane erase = 220ns");
	checkEq(legacy.t_ADL, 70, "legacy tADL stays 70ns and is NOT replaced by the ONFI 400/412ns value");

	// The legacy program duration must differ from both ONFI profiles: this is
	// the guard against someone "tidying" legacy onto spec constants.
	const ONFIConventionalTimingProfile p6 = build(ONFI_Revision::ONFI_6_0, 21);
	check(legacy.ProgramCommandTime[1] != p6.ProgramCommandTime[1],
		"legacy program timing is deliberately NOT the ONFI 6.0 value");
}

} // namespace

int main()
{
	caseModeTable();
	caseRevisionCeilings();
	caseRateResolution();
	caseONFI6Durations();
	caseONFI5Durations();
	caseDataBurstTiming();
	caseSCADurations();
	caseProgramDataLoadingDeadline();
	caseAddressCycleConfigurations();
	caseOverrides();
	caseLegacyUntouched();

	if (failures != 0) {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
		return 1;
	}
	std::cout << "RESULT: PASS" << std::endl;
	return 0;
}
