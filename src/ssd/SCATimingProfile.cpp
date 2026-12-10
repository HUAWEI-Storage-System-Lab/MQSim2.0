#include "SCATimingProfile.h"

namespace SSD_Components
{
	SCATimingProfile::SCATimingProfile(double two_unit_data_in_time, double two_unit_data_out_time,
		sim_time_type ca_packet_time, sim_time_type t_celclk, sim_time_type t_dbsy,
		sim_time_type t_cdl, sim_time_type read_dq_setup_time,
		unsigned int read_program_packet_count, unsigned int erase_packet_count,
		unsigned int column_change_packet_count,
		sim_time_type ca_window_turnaround_ns, sim_time_type t_scd_ns, sim_time_type t_wpre2_ns)
		: TwoUnitDataInTime(two_unit_data_in_time), TwoUnitDataOutTime(two_unit_data_out_time),
		  CAPacketTime_ns(ca_packet_time), t_CELCLK(t_celclk), t_DBSY(t_dbsy), t_CDL(t_cdl),
		  ReadDataOutSetupTime(read_dq_setup_time),
		  CAWindowTurnaround_ns(ca_window_turnaround_ns), t_SCD(t_scd_ns), t_WPRE2(t_wpre2_ns),
		  ReadProgramPacketCount(read_program_packet_count), EraseResolvedPacketCount(erase_packet_count),
		  ColumnChangeResolvedPacketCount(column_change_packet_count)
	{
		/* M1.4d.  N/M/K replace the literal "6"/"4"/"6" this formula
		 * previously hardcoded (M1.4c's own audit found no provable,
		 * universal justification for any single fixed count -- ONFI 6.0
		 * Sec 6.7.1.19 states address-cycle counts are device-dependent).
		 * Read/Erase CA-phase: N (or M) packets, +1 (dummy-busy + N/M-packet)
		 * gap per extra plane. No trailing ready/busy term here -- that
		 * effect now belongs to the DQ-phase setup, applied once,
		 * separately (see ONFIChannelBase/NVMPHYONFINVDDR2's SCA dispatch,
		 * Stage B). */
		const sim_time_type N = (sim_time_type)read_program_packet_count;
		const sim_time_type M = (sim_time_type)erase_packet_count;
		const sim_time_type N1 = N - 1;

		ReadCANDTime[1] = t_CELCLK + N * CAPacketTime_ns;
		ReadCANDTime[2] = ReadCANDTime[1] + t_DBSY + N * CAPacketTime_ns;
		ReadCANDTime[3] = ReadCANDTime[2] + t_DBSY + N * CAPacketTime_ns;
		ReadCANDTime[4] = ReadCANDTime[3] + t_DBSY + N * CAPacketTime_ns;

		EraseCANDTime[1] = t_CELCLK + M * CAPacketTime_ns;
		EraseCANDTime[2] = EraseCANDTime[1] + t_DBSY + M * CAPacketTime_ns;
		EraseCANDTime[3] = EraseCANDTime[2] + t_DBSY + M * CAPacketTime_ns;
		EraseCANDTime[4] = EraseCANDTime[3] + t_DBSY + M * CAPacketTime_ns;

		// Program CA-phase: ALL addressed planes' row/column addresses are
		// issued before the single 12h/SCE/DIN transition (Sec 5.12.5), so
		// only the LAST plane's address phase carries the full N-packet
		// count (opcode + addresses + 12h); each additional plane before it
		// contributes an (N-1)-packet address-only phase plus the inter-plane
		// tDBSY gap -- the same asymmetric shape Conventional's own
		// ProgramCommandTime already uses, carried over symbol-for-symbol.
		ProgramCANDTime[1] = t_CELCLK + N * CAPacketTime_ns;
		ProgramCANDTime[2] = t_CELCLK + (t_DBSY + N1 * CAPacketTime_ns) + N * CAPacketTime_ns;
		ProgramCANDTime[3] = t_CELCLK + 2 * (t_DBSY + N1 * CAPacketTime_ns) + N * CAPacketTime_ns;
		ProgramCANDTime[4] = t_CELCLK + 3 * (t_DBSY + N1 * CAPacketTime_ns) + N * CAPacketTime_ns;

		WriteDataInSetupTime = t_cdl;

		SuspendCANDTime = t_CELCLK + 3 * CAPacketTime_ns;

		/* M1.4a correction, M1.4d-corrected packet count -- see the class
		 * comment and each field's own comment in SCATimingProfile.h for
		 * the Table 5-9/6-2/5.9.6 spec citations and the derivation of K
		 * (same "opcode + column + row + trailing opcode" shape as N
		 * above, confirmed independently in the M1.4c/M1.4d audits against
		 * Sec 6.21's own Change Read Column Enhanced figure). */
		const sim_time_type K = (sim_time_type)column_change_packet_count;
		ReadColumnChangeTime_ns = t_CELCLK + K * CAPacketTime_ns;
		ProgramConfirmTime_ns = t_CELCLK + 1 * CAPacketTime_ns;

		SCETime_ns = t_CELCLK + 1 * CAPacketTime_ns;
		SCTTime_ns = t_CELCLK + 1 * CAPacketTime_ns;
	}
}
