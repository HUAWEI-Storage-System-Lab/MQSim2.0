#ifndef ONFITIMINGPROFILES_H
#define ONFITIMINGPROFILES_H

#include <string>
#include "../sim/Sim_Defs.h"
#include "ONFIConventionalTimingProfile.h"
#include "SCATimingProfile.h"

namespace SSD_Components
{
	/* Which ONFI specification revision a channel's interface timing comes from.
	 *
	 * LEGACY is NOT "ONFI 4 or earlier".  It is MQSim's own pre-existing NV-DDR2
	 * constant set, which predates this work and does NOT match the NV-DDR2 value
	 * tables of any ONFI revision we have checked (its tADL is 70ns where ONFI 5.0
	 * Table 4-73 requires 400ns, for one).  Its provenance is a vendor/-legacy mix
	 * that was never recorded.  It is preserved bit-exactly for backward
	 * compatibility and is deliberately NOT re-derived from the specifications --
	 * doing so would silently change every existing configuration's results. */
	enum class ONFI_Revision { LEGACY, ONFI_5_0, ONFI_6_0 };

	/* Conventional drives one shared bus (CE#/CLE/ALE/WE#/RE#).  SCA (M1.3,
	 * ONFI 6.0 only -- a full-text search of the ONFI 5.0 Gold specification
	 * for "SCA" found zero matches) splits command/address onto a separate
	 * CA bus (see SCAChannelArbiter.h and SCATimingProfile.h); configurations
	 * naming SCA under any other revision are rejected explicitly. */
	enum class ONFI_Protocol_Mode { CONVENTIONAL, SCA };

	/* One row of the ONFI timing-mode table (a "speed bin").
	 *
	 * CycleTime_ns is tRC(avg) for reads and tDSC(avg) for writes; ONFI 6.0 lists
	 * them with identical per-mode values (Table 4-36 data input, Table 4-38 data
	 * output), so one number serves both.  Rate_MTps is the double-data-rate
	 * transfer rate, i.e. twice the clock frequency the tables print in MHz. */
	struct ONFITimingMode
	{
		unsigned int Mode;
		double CycleTime_ns;
		unsigned int Rate_MTps;
	};

	/* The interface-timing constants a user may override from XML.  Kept as a
	 * parallel present/value pair per parameter rather than sentinel values, so
	 * that "not stated" is distinguishable from any legal number, and so the
	 * provenance record can report exactly which parameters the user pinned. */
	enum class ONFITimingParam
	{
		t_RC, t_DSC, t_DBSY, t_CS, t_RR, t_WB, t_WC, t_ADL, t_CALS,
		t_DQSRE, t_RPRE, t_RHW, t_CCS, t_WPST, t_WPSTH, COUNT
	};

	struct ONFITimingOverrides
	{
		static const int ParamCount = (int)ONFITimingParam::COUNT;
		bool Present[ParamCount];
		double Value[ParamCount];

		ONFITimingOverrides()
		{
			for (int i = 0; i < ParamCount; i++) { Present[i] = false; Value[i] = 0.0; }
		}
		bool Any() const
		{
			for (int i = 0; i < ParamCount; i++) { if (Present[i]) return true; }
			return false;
		}
		void Set(ONFITimingParam p, double v) { Present[(int)p] = true; Value[(int)p] = v; }
		static const char* Name(ONFITimingParam p);
		/* Maps an XML element name of the form "ONFI_Override_<param>" to its
		 * parameter; returns false for any name that is not an override. */
		static bool ParamFromOverrideElement(const std::string& element_name, ONFITimingParam& out);
	};

	namespace ONFITiming
	{
		const ONFITimingMode* ModeTable();
		unsigned int ModeTableSize();

		/* Highest timing mode the given revision defines for NV-LPDDR4.
		 * ONFI 5.0 stops at mode 19 (1200MHz => 2400 MT/s); ONFI 6.0 extends the
		 * same table to mode 26 (2400MHz => 4800 MT/s).  This difference -- not the
		 * transfer rate on its own -- is what distinguishes the two revisions here. */
		unsigned int HighestModeFor(ONFI_Revision revision);
		bool ModeIsLegalFor(ONFI_Revision revision, unsigned int mode);
		/* Exact match only: a rate that is not a listed speed bin is rejected by the
		 * caller rather than rounded to a neighbouring mode. */
		bool ModeForRate(unsigned int rate_mt_s, unsigned int& mode_out);
		bool ModeInfo(unsigned int mode, ONFITimingMode& out);

		/* Builds the NV-LPDDR4 Conventional profile for a revision and timing mode,
		 * then applies any user overrides.  revision must not be LEGACY.
		 *
		 * M1.4d.  column_cycles/row_cycles are the resolved (reference-default
		 * or explicit-override) ONFI_Column_Address_Cycles/ONFI_Row_Address_Cycles
		 * -- see DeviceParameterSet::ValidateAndAbortOnError, which is where
		 * these are actually resolved; this function takes them as plain
		 * parameters rather than reading DeviceParameterSet directly, since
		 * DeviceParameterSet.h already includes this header and a reverse
		 * include would be circular. Defaults (2, 3) match the
		 * specification's own documented reference convention (Sec
		 * 6.7.1.19), so a caller that does not yet pass explicit cycles
		 * (e.g. an isolated unit test) still gets a well-defined profile. */
		ONFIConventionalTimingProfile BuildConventionalProfile(ONFI_Revision revision,
			unsigned int timing_mode, const ONFITimingOverrides& overrides,
			unsigned int column_cycles = 2, unsigned int row_cycles = 3);

		/* Human-readable sourcing for each constant in the built profile: the
		 * specification table it came from, or VENDOR_DEFINED / USER_OVERRIDE.
		 * Recorded in the run's physical-configuration provenance so a result can
		 * be traced back to the numbers that produced it.
		 *
		 * M1.4d.  column_cycles, row_cycles and the two is_override flags:
		 * the SAME resolved values and _Seen flags passed to BuildConventionalProfile for this
		 * profile, so the disclosure cannot drift from what was actually
		 * built. Defaults match BuildConventionalProfile's own reference
		 * defaults (2, 3, both reference-default i.e. not overridden). */
		std::string DescribeParameterSourcing(ONFI_Revision revision, const ONFITimingOverrides& overrides,
			unsigned int column_cycles = 2, unsigned int row_cycles = 3,
			bool column_cycles_is_override = false, bool row_cycles_is_override = false);

		/* Builds the ONFI 6.0 SCA profile for a timing mode (revision is
		 * always ONFI_6_0 -- SCA does not exist in ONFI 5.0). Shares the
		 * resolved mode's data-burst rate with BuildConventionalProfile
		 * (Table 4-36/4-38 apply to both protocols); the command/address
		 * and DQ-setup constants are SCA's own (Table 5-9), see
		 * SCATimingProfile.h. No user overrides: M1.3 does not expose SCA-
		 * specific ONFI_Override_* parameters (the Conventional overrides'
		 * symbols do not correspond to SCA's constants one-for-one; see the
		 * M1.3 deliverable for this scope decision). column_cycles/row_cycles:
		 * see BuildConventionalProfile's own comment above -- identical
		 * meaning and identical reference defaults. */
		SCATimingProfile BuildSCAProfile(unsigned int timing_mode,
			unsigned int column_cycles = 2, unsigned int row_cycles = 3);

		/* Sourcing disclosure for the SCA profile, parallel to
		 * DescribeParameterSourcing above. column_cycles/row_cycles/
		 * is_override flags: same meaning as DescribeParameterSourcing's. */
		std::string DescribeSCAParameterSourcing(unsigned int column_cycles = 2, unsigned int row_cycles = 3,
			bool column_cycles_is_override = false, bool row_cycles_is_override = false);

		const char* RevisionName(ONFI_Revision revision);
		const char* ProtocolModeName(ONFI_Protocol_Mode mode);

		/* Parsers for the XML enum spellings; each returns false (leaving out_
		 * unchanged) for anything it does not recognize, so the caller decides
		 * how to report an unrecognized value rather than this header. */
		bool RevisionFromString(const std::string& s, ONFI_Revision& out);
		bool ProtocolModeFromString(const std::string& s, ONFI_Protocol_Mode& out);
	}
}

#endif // !ONFITIMINGPROFILES_H
