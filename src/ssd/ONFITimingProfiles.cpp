#include <cmath>
#include <cstring>
#include <sstream>
#include "ONFITimingProfiles.h"

namespace SSD_Components
{
	/* ------------------------------------------------------------------
	 * Timing-mode (speed-bin) table.
	 *
	 * Source: ONFI 6.0 (Revision 6.0, 18 December 2025) section 4.15 "Timing
	 * Modes and Parameter Values" -- the per-mode cycle-time/frequency headers
	 * carried by Table 4-35 (jitter), Table 4-36 (data input, tDSC(avg)) and
	 * Table 4-38 (data output, tRC(avg)).  All three print the same cycle time
	 * for a given mode, so one value serves reads and writes.
	 *
	 * ONFI 5.0 defines modes 0-19 of this same table for NV-LPDDR4 (its
	 * Table 4-80 stops at Mode 19 / 1200MHz); ONFI 6.0 continues it to mode 26.
	 * The MHz column is the clock; the transfer rate below is twice it, because
	 * the interface is double-data-rate.
	 * ------------------------------------------------------------------ */
	static const ONFITimingMode kModeTable[] = {
		{  0, 30.000,   66 }, {  1, 25.000,   80 }, {  2, 15.000,  133 }, {  3, 12.000,  166 },
		{  4, 10.000,  200 }, {  5,  7.500,  266 }, {  6,  6.000,  333 }, {  7,  5.000,  400 },
		{  8,  3.750,  533 }, {  9,  3.000,  667 }, { 10,  2.500,  800 }, { 11,  1.875, 1066 },
		{ 12,  1.667, 1200 }, { 13,  1.500, 1333 }, { 14,  1.364, 1466 }, { 15,  1.250, 1600 },
		{ 16,  1.111, 1800 }, { 17,  1.000, 2000 }, { 18,  0.909, 2200 }, { 19,  0.833, 2400 },
		{ 20,  0.714, 2800 }, { 21,  0.625, 3200 }, { 22,  0.555, 3600 }, { 23,  0.500, 4000 },
		{ 24,  0.476, 4200 }, { 25,  0.455, 4400 }, { 26,  0.417, 4800 }
	};
	static const unsigned int kModeTableSize = sizeof(kModeTable) / sizeof(kModeTable[0]);

	/* Highest NV-LPDDR4 timing mode each revision defines. */
	static const unsigned int kHighestMode_ONFI_5_0 = 19; // 1200MHz => 2400 MT/s
	static const unsigned int kHighestMode_ONFI_6_0 = 26; // 2400MHz => 4800 MT/s

	/* ------------------------------------------------------------------
	 * Quantisation.
	 *
	 * MQSim's clock is integer nanoseconds (sim_time_type is uint64_t), but a few
	 * specification values are fractional (tWPST is 6.5ns).  A parameter that the
	 * specification states as a MINIMUM the host must honour is rounded UP, since
	 * waiting 6ns would violate a 6.5ns minimum; a parameter stated as a MAXIMUM
	 * device response is rounded DOWN for the same reason in reverse.  Every such
	 * rounding is at most 1ns and is reported in the sourcing record.
	 * ------------------------------------------------------------------ */
	static sim_time_type SpecMin(double ns) { return (sim_time_type)std::ceil(ns - 1e-9); }
	static sim_time_type SpecMax(double ns) { return (sim_time_type)std::floor(ns + 1e-9); }

	/* ------------------------------------------------------------------
	 * NV-LPDDR4 Conventional command/address and data-burst constants.
	 *
	 * ONFI 5.0 sources (onfi_5_0_gold.pdf):
	 *   Table 4-77 "NV-LPDDR4 Timing Parameter Values: Command and Address"
	 *   Table 4-79 "NV-LPDDR4 Timing Parameter Values: Data Input"
	 *   Table 4-80 "NV-LPDDR4 Timing Parameter Values: Data Output"
	 * ONFI 6.0 sources (onfi_6_0_final.pdf):
	 *   Table 4-34 "Command and Address Timing Parameter Values" (its note 3 states
	 *     the table applies to NV-LPDDR4 (LTT) and NV-LPDDR4 with VccQL (PI-LTT))
	 *   Table 4-36 "Data Input Timing Parameter Values"
	 *   Table 4-38 "Data Output Timing Parameter Values"
	 *
	 * Only two constants actually differ between the revisions: tADL (400 -> 412ns)
	 * and the tDQSRE minimum (2 -> 1ns).  The substantive revision difference is the
	 * timing-mode ceiling above, which is why transfer rate alone does not identify
	 * a generation.
	 *
	 * Two constants the model needs have NO value in either revision's parameter
	 * tables: tCCS (described in ONFI 6.0 Table 4-28 but given no number, appearing
	 * only in timing diagrams) and tDBSY (which ONFI 6.0 calls optional, "see vendor
	 * datasheet", in the notes to Table 5-1 and the multi-plane program sequences).
	 * Inventing a specification-looking figure for either would be exactly the error
	 * this work is meant to avoid, so MQSim's existing values are carried forward
	 * unchanged and reported as VENDOR_DEFINED.
	 * ------------------------------------------------------------------ */
	static const double kVendorDefined_tCCS_ns  = 300.0; // carried forward, not from spec
	static const double kVendorDefined_tDBSY_ns = 500.0; // carried forward, not from spec

	struct ConventionalSpecConstants
	{
		double t_ADL_min, t_CALS_min, t_CS_min, t_RHW_min, t_WC_min, t_RR_min, t_WB_max;
		double t_WPST_min, t_WPSTH_min, t_RPRE_min, t_DQSRE_max;
	};

	static ConventionalSpecConstants SpecConstantsFor(ONFI_Revision revision)
	{
		ConventionalSpecConstants c;
		// Common to both revisions (identical values in Table 4-77 and Table 4-34).
		c.t_CALS_min = 15.0;
		c.t_CS_min   = 20.0;
		c.t_RHW_min  = 100.0;
		c.t_WC_min   = 25.0;
		c.t_RR_min   = 20.0;
		c.t_WB_max   = 100.0;
		c.t_WPST_min  = 6.5;   // ONFI 5.0 Table 4-79 / ONFI 6.0 Table 4-36
		c.t_WPSTH_min = 25.0;  // ONFI 5.0 Table 4-79 / ONFI 6.0 Table 4-36
		c.t_RPRE_min  = 25.0;  // ONFI 5.0 Table 4-80 / ONFI 6.0 Table 4-38 (Conv. protocol)
		// Revision-specific.
		if (revision == ONFI_Revision::ONFI_5_0) {
			c.t_ADL_min    = 400.0; // Table 4-77
			c.t_DQSRE_max  = 25.0;  // Table 4-80 (min 2, max 25); worst-case device access window
		} else {
			c.t_ADL_min    = 412.0; // Table 4-34
			c.t_DQSRE_max  = 25.0;  // Table 4-38 (min 1.0, max 25)
		}
		return c;
	}

	const char* ONFITimingOverrides::Name(ONFITimingParam p)
	{
		switch (p) {
			case ONFITimingParam::t_RC:    return "t_RC";
			case ONFITimingParam::t_DSC:   return "t_DSC";
			case ONFITimingParam::t_DBSY:  return "t_DBSY";
			case ONFITimingParam::t_CS:    return "t_CS";
			case ONFITimingParam::t_RR:    return "t_RR";
			case ONFITimingParam::t_WB:    return "t_WB";
			case ONFITimingParam::t_WC:    return "t_WC";
			case ONFITimingParam::t_ADL:   return "t_ADL";
			case ONFITimingParam::t_CALS:  return "t_CALS";
			case ONFITimingParam::t_DQSRE: return "t_DQSRE";
			case ONFITimingParam::t_RPRE:  return "t_RPRE";
			case ONFITimingParam::t_RHW:   return "t_RHW";
			case ONFITimingParam::t_CCS:   return "t_CCS";
			case ONFITimingParam::t_WPST:  return "t_WPST";
			case ONFITimingParam::t_WPSTH: return "t_WPSTH";
			default: return "unknown";
		}
	}

	bool ONFITimingOverrides::ParamFromOverrideElement(const std::string& element_name, ONFITimingParam& out)
	{
		static const std::string prefix = "ONFI_Override_";
		if (element_name.compare(0, prefix.size(), prefix) != 0) {
			return false;
		}
		const std::string suffix = element_name.substr(prefix.size());
		for (int i = 0; i < ParamCount; i++) {
			if (suffix == Name((ONFITimingParam)i)) {
				out = (ONFITimingParam)i;
				return true;
			}
		}
		return false;
	}

	namespace ONFITiming
	{
		const ONFITimingMode* ModeTable() { return kModeTable; }
		unsigned int ModeTableSize() { return kModeTableSize; }

		unsigned int HighestModeFor(ONFI_Revision revision)
		{
			switch (revision) {
				case ONFI_Revision::ONFI_5_0: return kHighestMode_ONFI_5_0;
				case ONFI_Revision::ONFI_6_0: return kHighestMode_ONFI_6_0;
				default: return 0;
			}
		}

		bool ModeIsLegalFor(ONFI_Revision revision, unsigned int mode)
		{
			if (revision == ONFI_Revision::LEGACY) {
				return false;
			}
			return mode <= HighestModeFor(revision);
		}

		bool ModeForRate(unsigned int rate_mt_s, unsigned int& mode_out)
		{
			for (unsigned int i = 0; i < kModeTableSize; i++) {
				if (kModeTable[i].Rate_MTps == rate_mt_s) {
					mode_out = kModeTable[i].Mode;
					return true;
				}
			}
			return false;
		}

		bool ModeInfo(unsigned int mode, ONFITimingMode& out)
		{
			for (unsigned int i = 0; i < kModeTableSize; i++) {
				if (kModeTable[i].Mode == mode) { out = kModeTable[i]; return true; }
			}
			return false;
		}

		ONFIConventionalTimingProfile BuildConventionalProfile(ONFI_Revision revision,
			unsigned int timing_mode, const ONFITimingOverrides& ov,
			unsigned int column_cycles, unsigned int row_cycles)
		{
			ONFITimingMode mode_info;
			if (!ModeInfo(timing_mode, mode_info)) {
				PRINT_ERROR("ONFI timing mode " << timing_mode << " is not a defined speed bin.")
			}
			const ConventionalSpecConstants c = SpecConstantsFor(revision);

			/* tRC and tDSC are the mode's cycle time.  They stay double because the
			 * data-burst duration multiplies them by a byte count before it is added
			 * to the clock, so quantising here would compound per transfer. */
			double t_RC  = mode_info.CycleTime_ns;
			double t_DSC = mode_info.CycleTime_ns;

			sim_time_type t_DBSY  = SpecMin(kVendorDefined_tDBSY_ns);
			sim_time_type t_CS    = SpecMin(c.t_CS_min);
			sim_time_type t_RR    = SpecMin(c.t_RR_min);
			sim_time_type t_WB    = SpecMax(c.t_WB_max);
			sim_time_type t_WC    = SpecMin(c.t_WC_min);
			sim_time_type t_ADL   = SpecMin(c.t_ADL_min);
			sim_time_type t_CALS  = SpecMin(c.t_CALS_min);
			sim_time_type t_DQSRE = SpecMax(c.t_DQSRE_max);
			sim_time_type t_RPRE  = SpecMin(c.t_RPRE_min);
			sim_time_type t_RHW   = SpecMin(c.t_RHW_min);
			sim_time_type t_CCS   = SpecMin(kVendorDefined_tCCS_ns);
			sim_time_type t_WPST  = SpecMin(c.t_WPST_min);
			sim_time_type t_WPSTH = SpecMin(c.t_WPSTH_min);

			/* User overrides win over everything above, and are recorded as such. */
			if (ov.Present[(int)ONFITimingParam::t_RC])    t_RC    = ov.Value[(int)ONFITimingParam::t_RC];
			if (ov.Present[(int)ONFITimingParam::t_DSC])   t_DSC   = ov.Value[(int)ONFITimingParam::t_DSC];
			if (ov.Present[(int)ONFITimingParam::t_DBSY])  t_DBSY  = (sim_time_type)ov.Value[(int)ONFITimingParam::t_DBSY];
			if (ov.Present[(int)ONFITimingParam::t_CS])    t_CS    = (sim_time_type)ov.Value[(int)ONFITimingParam::t_CS];
			if (ov.Present[(int)ONFITimingParam::t_RR])    t_RR    = (sim_time_type)ov.Value[(int)ONFITimingParam::t_RR];
			if (ov.Present[(int)ONFITimingParam::t_WB])    t_WB    = (sim_time_type)ov.Value[(int)ONFITimingParam::t_WB];
			if (ov.Present[(int)ONFITimingParam::t_WC])    t_WC    = (sim_time_type)ov.Value[(int)ONFITimingParam::t_WC];
			if (ov.Present[(int)ONFITimingParam::t_ADL])   t_ADL   = (sim_time_type)ov.Value[(int)ONFITimingParam::t_ADL];
			if (ov.Present[(int)ONFITimingParam::t_CALS])  t_CALS  = (sim_time_type)ov.Value[(int)ONFITimingParam::t_CALS];
			if (ov.Present[(int)ONFITimingParam::t_DQSRE]) t_DQSRE = (sim_time_type)ov.Value[(int)ONFITimingParam::t_DQSRE];
			if (ov.Present[(int)ONFITimingParam::t_RPRE])  t_RPRE  = (sim_time_type)ov.Value[(int)ONFITimingParam::t_RPRE];
			if (ov.Present[(int)ONFITimingParam::t_RHW])   t_RHW   = (sim_time_type)ov.Value[(int)ONFITimingParam::t_RHW];
			if (ov.Present[(int)ONFITimingParam::t_CCS])   t_CCS   = (sim_time_type)ov.Value[(int)ONFITimingParam::t_CCS];
			if (ov.Present[(int)ONFITimingParam::t_WPST])  t_WPST  = (sim_time_type)ov.Value[(int)ONFITimingParam::t_WPST];
			if (ov.Present[(int)ONFITimingParam::t_WPSTH]) t_WPSTH = (sim_time_type)ov.Value[(int)ONFITimingParam::t_WPSTH];

			/* M1.4b.  ONFI 5.0/6.0 NV-LPDDR4 Conventional, unlike legacy
			 * NV-DDR2 (ONFIChannelNVDDR2's own hardcoded instantiation,
			 * which never passes this argument and keeps its default
			 * false), models the Program sequence's trailing 10h confirm
			 * command's own t_WC transfer time -- see
			 * ONFIConventionalTimingProfile.h's constructor comment for
			 * why no fresh t_CS re-assertion is needed here (the channel
			 * is one combined resource held continuously through the
			 * whole dispatch, so nothing could have taken CE# away from
			 * this chip in between DIN and 10h). */
			/* M1.4d.  Read/Program: opcode + column + row + trailing
			 * confirm opcode (e.g. 00h-Col-Row-30h / 80h-Col-Row-10h) --
			 * 2 fixed byte-cycles plus the configured address-cycle
			 * counts. Erase: opcode + row-only-address + trailing confirm
			 * opcode (60h-Row-D0h) -- erase has no column address at all
			 * (ONFI 6.0 Sec 6.21/Fig 6-28's own Block Erase sequence shows
			 * only row bytes between the two opcodes), so only row_cycles
			 * contributes, not column_cycles. */
			const unsigned int read_program_packet_count = 2 + column_cycles + row_cycles;
			const unsigned int erase_packet_count = 2 + row_cycles;
			return ONFIConventionalTimingProfile(t_RC, t_DSC, t_DBSY, t_CS, t_RR, t_WB, t_WC,
				t_ADL, t_CALS, t_DQSRE, t_RPRE, t_RHW, t_CCS, t_WPST, t_WPSTH,
				/*model_confirm_command=*/true,
				read_program_packet_count, erase_packet_count);
		}

		std::string DescribeParameterSourcing(ONFI_Revision revision, const ONFITimingOverrides& ov,
			unsigned int column_cycles, unsigned int row_cycles,
			bool column_cycles_is_override, bool row_cycles_is_override)
		{
			const bool five = (revision == ONFI_Revision::ONFI_5_0);
			const char* cmd_table  = five ? "ONFI5.0:Table4-77" : "ONFI6.0:Table4-34";
			const char* din_table  = five ? "ONFI5.0:Table4-79" : "ONFI6.0:Table4-36";
			const char* dout_table = five ? "ONFI5.0:Table4-80" : "ONFI6.0:Table4-38";

			struct Row { ONFITimingParam p; const char* src; };
			const Row rows[] = {
				{ ONFITimingParam::t_RC,    five ? "ONFI5.0:4.15-mode-table" : "ONFI6.0:4.15-mode-table" },
				{ ONFITimingParam::t_DSC,   five ? "ONFI5.0:4.15-mode-table" : "ONFI6.0:4.15-mode-table" },
				{ ONFITimingParam::t_DBSY,  "VENDOR_DEFINED" },
				{ ONFITimingParam::t_CS,    cmd_table },
				{ ONFITimingParam::t_RR,    cmd_table },
				{ ONFITimingParam::t_WB,    cmd_table },
				{ ONFITimingParam::t_WC,    cmd_table },
				{ ONFITimingParam::t_ADL,   cmd_table },
				{ ONFITimingParam::t_CALS,  cmd_table },
				{ ONFITimingParam::t_DQSRE, dout_table },
				{ ONFITimingParam::t_RPRE,  dout_table },
				{ ONFITimingParam::t_RHW,   cmd_table },
				{ ONFITimingParam::t_CCS,   "VENDOR_DEFINED" },
				{ ONFITimingParam::t_WPST,  din_table },
				{ ONFITimingParam::t_WPSTH, din_table }
			};

			std::ostringstream out;
			for (unsigned int i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
				if (i) out << ",";
				out << ONFITimingOverrides::Name(rows[i].p) << "=";
				out << (ov.Present[(int)rows[i].p] ? "USER_OVERRIDE" : rows[i].src);
			}
			/* M1.4b.  The trailing 10h confirm command's own t_WC transfer
			 * time (see BuildConventionalProfile's own call site comment);
			 * not an ONFITimingParam/override slot of its own since it is
			 * not a separate constant, just t_WC reused once more -- cited
			 * here by name so it is not silently missing from this record
			 * the way SCA's equivalent was before M1.4a/b. */
			out << ",t_confirm=DERIVED(" << cmd_table << ":t_WC,once-per-command,not-per-plane)";
			/* M1.4d.  Column/row address-cycle counts and the packet
			 * counts derived from them, so this sourcing string discloses
			 * the same values that were actually used to build the
			 * profile it describes (the caller passes the resolved
			 * DeviceParameterSet::Onfi_Column/Row_Address_Cycles and
			 * their _Seen flags; this function does not itself depend on
			 * DeviceParameterSet, for the same reverse-include reason
			 * BuildConventionalProfile takes them as plain parameters --
			 * see ONFITimingProfiles.h). */
			out << ",ONFI_Column_Address_Cycles=" << (column_cycles_is_override ? "USER_OVERRIDE" : "ONFI6.0:Sec6.7.1.19-reference-default")
				<< "(" << column_cycles << ")"
				<< ",ONFI_Row_Address_Cycles=" << (row_cycles_is_override ? "USER_OVERRIDE" : "ONFI6.0:Sec6.7.1.19-reference-default")
				<< "(" << row_cycles << ")"
				<< ",ReadProgramPacketCount=DERIVED(2+column_cycles+row_cycles)"
				<< ",EraseResolvedPacketCount=DERIVED(2+row_cycles)";
			return out.str();
		}

		/* ------------------------------------------------------------------
		 * ONFI 6.0 SCA constants.
		 *
		 * Source: ONFI 6.0 Table 5-9 "SCA Protocol AC Timings":
		 *   tCELCLK = 20ns min, tCACI = 4ns min, tCDL = 400ns min,
		 *   tSCR = 50ns min, tRPRE2 = 30ns min.
		 * Table 5-3 "SCA Header Definition Table": every CA input packet is
		 * 4-bit header + 8-bit body = 12 bits.
		 *
		 * CAPacketTime is DERIVED (see SCATimingProfile.h's own comment for
		 * the full derivation): 12 bits / (2-bit DDR bus = 4 bits/cycle) = 3
		 * cycles; 3 * tCACI(min, 4ns) = 12ns.
		 * ------------------------------------------------------------------ */
		static const sim_time_type kSCA_t_CELCLK_ns = 20;
		static const sim_time_type kSCA_t_CACI_ns = 4;
		static const sim_time_type kSCA_CAPacketTime_ns = 3 * kSCA_t_CACI_ns; // derived, see above
		static const sim_time_type kSCA_t_CDL_ns = 400;
		static const sim_time_type kSCA_t_SCR_ns = 50;
		static const sim_time_type kSCA_t_RPRE2_ns = 30;
		static const sim_time_type kSCA_ReadDataOutSetupTime_ns = kSCA_t_SCR_ns + kSCA_t_RPRE2_ns;
		/* M1.5a.  Gate 1 findings F1/F2/F3: tCLKLCE/tCEH2 (the CA selection-
		 * window turnaround -- see SCAChannelArbiter.h's CA selection-window
		 * model) and tSCD/tWPRE2 (the SCE-completion-anchored data-loading
		 * floor -- see SCATimingProfile.h's own field comments and
		 * startDataInBurstSCA's deadline-max comment) were entirely
		 * unmodeled before this correction. */
		static const sim_time_type kSCA_t_CLKLCE_ns = 20;
		static const sim_time_type kSCA_t_CEH2_ns = 30;
		static const sim_time_type kSCA_CAWindowTurnaround_ns = kSCA_t_CLKLCE_ns + kSCA_t_CEH2_ns;
		static const sim_time_type kSCA_t_SCD_ns = 50;
		static const sim_time_type kSCA_t_WPRE2_ns = 25;

		SCATimingProfile BuildSCAProfile(unsigned int timing_mode,
			unsigned int column_cycles, unsigned int row_cycles)
		{
			ONFITimingMode mode_info;
			if (!ModeInfo(timing_mode, mode_info)) {
				PRINT_ERROR("ONFI SCA timing mode " << timing_mode << " is not a defined speed bin.")
			}
			// Table 4-36/4-38 apply this per-mode cycle time to both Conv.
			// and SCA protocols; see BuildConventionalProfile's own use of
			// the identical mapping.
			const double t_RC = mode_info.CycleTime_ns;
			const double t_DSC = mode_info.CycleTime_ns;

			/* M1.4d.  Same packet-count shape as BuildConventionalProfile's
			 * Read/Program/Erase (opcode+column+row+confirm; erase is row-
			 * only). Change Read Column Enhanced (06h-Col-Row-E0h, ONFI 6.0
			 * Sec 6.21 Fig 6-28) re-sends the FULL column+row address, the
			 * same "opcode + address + confirm" shape as a plain Read --
			 * confirmed independently against the spec's own figure in the
			 * M1.4c/M1.4d audits -- so it gets the identical formula, not
			 * a separately-justified one. */
			const unsigned int read_program_packet_count = 2 + column_cycles + row_cycles;
			const unsigned int erase_packet_count = 2 + row_cycles;
			const unsigned int column_change_packet_count = 2 + column_cycles + row_cycles;

			return SCATimingProfile(t_RC, t_DSC, kSCA_CAPacketTime_ns, kSCA_t_CELCLK_ns,
				(sim_time_type)kVendorDefined_tDBSY_ns, kSCA_t_CDL_ns, kSCA_ReadDataOutSetupTime_ns,
				read_program_packet_count, erase_packet_count, column_change_packet_count,
				kSCA_CAWindowTurnaround_ns, kSCA_t_SCD_ns, kSCA_t_WPRE2_ns);
		}

		std::string DescribeSCAParameterSourcing(unsigned int column_cycles, unsigned int row_cycles,
			bool column_cycles_is_override, bool row_cycles_is_override)
		{
			/* M1.4a.  Every effective parameter this profile reports is
			 * disclosed here, classified into exactly one of: an ONFI
			 * REQUIREMENT/table-cited bound (ONFI6.0:...), a value this
			 * codebase assumes because the spec documents the feature as
			 * optional with no numeric value (VENDOR_DEFINED), a value
			 * mechanically derived from other cited spec constants
			 * (DERIVED(...)), or a value the ONFI 6.0 specification does
			 * not define at all -- confirmed by a full-text search of the
			 * 309-page Final document for "suspend", which returned zero
			 * matches -- carried over from MQSim's pre-existing,
			 * non-ONFI, simulator-level Conventional suspend convention
			 * (NOT_ONFI_SPECIFIED). Previously, SuspendCANDTime was
			 * computed and reported as an effective parameter but never
			 * appeared in this sourcing string at all; that omission is
			 * corrected here (M1.4 audit, Task 5/6). */
			std::ostringstream out;
			out << "t_RC=ONFI6.0:4.15-mode-table,t_DSC=ONFI6.0:4.15-mode-table,"
				<< "t_CELCLK=ONFI6.0:Table5-9,t_CACI=ONFI6.0:Table5-9,"
				<< "CAPacketTime=DERIVED(Table5-3+Table5-9),"
				<< "t_DBSY=VENDOR_DEFINED,t_CDL=ONFI6.0:Table5-9,"
				<< "t_SCR=ONFI6.0:Table5-9,t_RPRE2=ONFI6.0:Table5-9,"
				<< "ReadColumnChangeTime=DERIVED(ONFI6.0:Sec5.9.6+Table6-2Note4+Table5-9),"
				<< "ProgramConfirmTime=DERIVED(ONFI6.0:Table5-1+Table5-3+Table5-9),"
				<< "SCETime=DERIVED(ONFI6.0:Table5-1+Table5-3+Table5-9),"
				<< "SCTTime=DERIVED(ONFI6.0:Table5-1+Table5-3+Table5-9),"
				<< "SuspendCANDTime=NOT_ONFI_SPECIFIED:MIRRORS_CONVENTIONAL,"
				<< "tCLKLCE=ONFI6.0:Table5-9,tCEH2=ONFI6.0:Table5-9,"
				<< "CAWindowTurnaround=DERIVED(tCLKLCE+tCEH2),"
				<< "t_SCD=ONFI6.0:Table5-9,t_WPRE2=ONFI6.0:Table5-9";
			/* M1.4d.  Same disclosure shape as DescribeParameterSourcing's
			 * (see that function's own comment); ReadColumnChangeTime's
			 * resolved packet count (K) is reported separately here since
			 * it is its own derivation, not shared with Read/Program's N. */
			out << ",ONFI_Column_Address_Cycles=" << (column_cycles_is_override ? "USER_OVERRIDE" : "ONFI6.0:Sec6.7.1.19-reference-default")
				<< "(" << column_cycles << ")"
				<< ",ONFI_Row_Address_Cycles=" << (row_cycles_is_override ? "USER_OVERRIDE" : "ONFI6.0:Sec6.7.1.19-reference-default")
				<< "(" << row_cycles << ")"
				<< ",ReadProgramPacketCount=DERIVED(2+column_cycles+row_cycles)"
				<< ",EraseResolvedPacketCount=DERIVED(2+row_cycles)"
				<< ",ColumnChangeResolvedPacketCount=DERIVED(2+column_cycles+row_cycles)";
			return out.str();
		}

		const char* RevisionName(ONFI_Revision revision)
		{
			switch (revision) {
				case ONFI_Revision::ONFI_5_0: return "ONFI_5_0";
				case ONFI_Revision::ONFI_6_0: return "ONFI_6_0";
				default: return "LEGACY";
			}
		}

		const char* ProtocolModeName(ONFI_Protocol_Mode mode)
		{
			return (mode == ONFI_Protocol_Mode::SCA) ? "SCA" : "CONVENTIONAL";
		}

		bool RevisionFromString(const std::string& s, ONFI_Revision& out)
		{
			if (s == "LEGACY") { out = ONFI_Revision::LEGACY; return true; }
			if (s == "ONFI_5_0") { out = ONFI_Revision::ONFI_5_0; return true; }
			if (s == "ONFI_6_0") { out = ONFI_Revision::ONFI_6_0; return true; }
			return false;
		}

		bool ProtocolModeFromString(const std::string& s, ONFI_Protocol_Mode& out)
		{
			if (s == "CONVENTIONAL") { out = ONFI_Protocol_Mode::CONVENTIONAL; return true; }
			if (s == "SCA") { out = ONFI_Protocol_Mode::SCA; return true; }
			return false;
		}
	}
}
