#include "ONFIConventionalTimingProfile.h"

namespace SSD_Components
{
	ONFIConventionalTimingProfile::ONFIConventionalTimingProfile(double t_RC, double t_DSC,
		sim_time_type t_DBSY, sim_time_type t_CS, sim_time_type t_RR,
		sim_time_type t_WB, sim_time_type t_WC, sim_time_type t_ADL, sim_time_type t_CALS,
		sim_time_type t_DQSRE, sim_time_type t_RPRE, sim_time_type t_RHW, sim_time_type t_CCS,
		sim_time_type t_WPST, sim_time_type t_WPSTH, bool model_confirm_command,
		unsigned int read_program_packet_count, unsigned int erase_packet_count)
		: t_RC(t_RC), t_DSC(t_DSC), t_DBSY(t_DBSY), t_CS(t_CS), t_RR(t_RR), t_WB(t_WB), t_WC(t_WC), t_ADL(t_ADL),
		t_CALS(t_CALS), t_DQSRE(t_DQSRE), t_RPRE(t_RPRE), t_RHW(t_RHW), t_CCS(t_CCS), t_WPST(t_WPST), t_WPSTH(t_WPSTH),
		ReadProgramPacketCount(read_program_packet_count), EraseResolvedPacketCount(erase_packet_count)
	{
		/* M1.4b.  10h's own one-byte transfer time (t_WC), charged once per
		 * command (not per plane -- see header comment), only when the
		 * caller opts in. 0 when not modeling it, so every ProgramCommandTime
		 * formula below is byte-for-byte identical to its pre-M1.4b value
		 * unless model_confirm_command is explicitly true. */
		const sim_time_type t_confirm = model_confirm_command ? t_WC : 0;

		/* M1.4d.  N (= read_program_packet_count) replaces the literal "6"
		 * everywhere it appeared; the "5" an earlier plane's address-only
		 * phase used is N-1, preserving the EXACT pre-existing relationship
		 * (one fewer cycle than the last plane, which alone carries the
		 * trailing confirm/postamble terms) now that N is no longer
		 * hardcoded. Every call site that does not pass the new trailing
		 * arguments gets N=6 (the header's own default), so this is
		 * byte-for-byte identical to the pre-M1.4d formula unless the
		 * caller explicitly asks for a different N -- in particular,
		 * legacy NVDDR2's own hardcoded instantiation never does. */
		const sim_time_type N = (sim_time_type)read_program_packet_count;
		const sim_time_type N1 = N - 1;

		ReadCommandTime[1] = t_CS + N * t_WC + t_WB + t_RR;
		ReadCommandTime[2] = t_CS + N * t_WC + t_DBSY + N * t_WC + t_WB + t_RR;
		ReadCommandTime[3] = t_CS + N * t_WC + t_DBSY + N * t_WC + t_DBSY + N * t_WC + t_WB + t_RR;
		ReadCommandTime[4] = t_CS + N * t_WC + t_DBSY + N * t_WC + t_DBSY + N * t_WC + t_DBSY + N * t_WC + t_WB + t_RR;
		ReadDataOutSetupTime = t_RPRE + t_DQSRE;
		ReadDataOutSetupTime_TwoPlane = t_RPRE + t_DQSRE + t_RHW + N * t_WC + t_CCS + t_RPRE + t_DQSRE;
		ReadDataOutSetupTime_ThreePlane = t_RPRE + t_DQSRE + t_RHW + N * t_WC + t_CCS + t_RPRE + t_DQSRE + t_RHW + N * t_WC + t_CCS + t_RPRE + t_DQSRE;
		ReadDataOutSetupTime_FourPlane = t_RPRE + t_DQSRE + t_RHW + N * t_WC + t_CCS + t_RPRE + t_DQSRE + t_RHW + N * t_WC + t_CCS + t_RPRE + t_DQSRE + t_RHW + N * t_WC + t_CCS + t_RPRE + t_DQSRE;
		TwoUnitDataInTime = t_RC;

		ProgramCommandTime[1] = t_CS + N * t_WC + t_ADL + t_WPST + t_WPSTH + t_WB + t_confirm;
		ProgramCommandTime[2] = t_CS + (N1 * t_WC + t_ADL + t_WPST + t_CALS + t_WB) + t_DBSY + (N * t_WC + t_ADL + t_WPST + t_WPSTH + t_WB) + t_confirm;
		ProgramCommandTime[3] = t_CS + (N1 * t_WC + t_ADL + t_WPST + t_CALS + t_WB) + t_DBSY + (N1 * t_WC + t_ADL + t_WPST + t_CALS + t_WB) + t_DBSY + (N * t_WC + t_ADL + t_WPST + t_WPSTH + t_WB) + t_confirm;
		ProgramCommandTime[4] = t_CS + (N1 * t_WC + t_ADL + t_WPST + t_CALS + t_WB) + t_DBSY + (N1 * t_WC + t_ADL + t_WPST + t_CALS + t_WB) + t_DBSY + (N1 * t_WC + t_ADL + t_WPST + t_CALS + t_WB) + t_DBSY + (N * t_WC + t_ADL + t_WPST + t_WPSTH + t_WB) + t_confirm;
		TwoUnitDataOutTime = t_DSC;
		ProgramSuspendCommandTime = t_CS + t_WC * 3;

		/* M1.4d.  M (= erase_packet_count) replaces the literal "4"
		 * everywhere it appeared, symmetrically for every plane (Erase's
		 * pre-existing formula, unlike Program's, never had a "one fewer
		 * cycle for earlier planes" asymmetry -- preserved as-is). */
		const sim_time_type M = (sim_time_type)erase_packet_count;
		EraseCommandTime[1] = t_CS + M * t_WC + t_WB;
		EraseCommandTime[2] = t_CS + M * t_WC + t_WB + (t_DBSY + M * t_WC + t_WB);
		EraseCommandTime[3] = t_CS + M * t_WC + t_WB + (t_DBSY + M * t_WC + t_WB) + (t_DBSY + M * t_WC + t_WB);
		EraseCommandTime[4] = t_CS + M * t_WC + t_WB + (t_DBSY + M * t_WC + t_WB) + (t_DBSY + M * t_WC + t_WB) + (t_DBSY + M * t_WC + t_WB);
		EraseSuspendCommandTime = t_CS + t_WC * 3;
	}
}
