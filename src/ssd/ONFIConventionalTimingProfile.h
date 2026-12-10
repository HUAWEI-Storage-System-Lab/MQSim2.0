#ifndef ONFICONVENTIONALTIMINGPROFILE_H
#define ONFICONVENTIONALTIMINGPROFILE_H

#include "../sim/Sim_Defs.h"

namespace SSD_Components
{
	/* Interface-timing constants for the ONFI *Conventional* protocol, and the
	 * command/address and data-burst durations derived from them.
	 *
	 * The Conventional protocol drives one shared bus with CE#/CLE/ALE/WE#/RE#,
	 * and its command/address sequencing is structurally the same across the
	 * NV-DDR2 and NV-LPDDR4 interface families: what changes between ONFI
	 * revisions and timing modes is the *value* of each parameter and which
	 * rates are legal, not the shape of the equations.  So one profile type
	 * with several instances is the whole mechanism -- there is deliberately no
	 * class hierarchy here.
	 *
	 * Introduced in M1.1 by lifting these equations out of ONFIChannelNVDDR2's
	 * constructor unchanged (same constants, same operation order); generalized
	 * in M1.2a from NVDDR2TimingProfile to this name when the execution core
	 * stopped depending on the concrete NV-DDR2 channel type.
	 *
	 * Every value must come from a cited specification table or a documented
	 * device datasheet -- see ONFIConventionalTimingProfile.cpp for the
	 * per-revision profiles and their sourcing. */
	struct ONFIConventionalTimingProfile
	{
		/* model_confirm_command (M1.4b, default false): the Conventional
		 * Program sequence is "80h-Addr-DIN-10h-tPROG" (ONFI 6.0 Table
		 * 5-1's own Conv.-column entry) -- a confirm command (10h) that
		 * this profile, like SCA's equivalent before M1.4a/b, never
		 * charged any CA-bus/command-cycle time for. Unlike SCA, the
		 * Conventional channel is one SINGLE combined resource held for
		 * the whole dispatch-to-array-execution span (no release/
		 * re-acquire in between), so no fresh t_CS re-assertion is needed
		 * for 10h -- just its own one-byte transfer time, t_WC, appended
		 * once per command (not per plane) to whichever plane count's
		 * ProgramCommandTime[n] ends the sequence. Defaults to false so
		 * every existing call site (in particular NVDDR2's own hardcoded,
		 * frozen legacy instantiation) is completely unaffected unless it
		 * explicitly opts in; only BuildConventionalProfile's ONFI 5/6
		 * construction (ONFITimingProfiles.cpp) passes true. */
		/* read_program_packet_count / erase_packet_count (M1.4d, default 6
		 * and 4): the number of command+address+confirm byte-cycles
		 * (t_WC units) a Read/Program and an Erase address phase
		 * transmit. ONFI 6.0 leaves the actual address-cycle count
		 * device-dependent (Sec 6.7.1.19, Parameter Page Byte 101) --
		 * these were previously hardcoded literals (6, 4) with no
		 * documented derivation; M1.4d makes them explicit parameters so
		 * ONFI 5/6 NV-LPDDR4 profiles can compute them from the
		 * configured (or reference-default) column/row address-cycle
		 * counts (BuildConventionalProfile, ONFITimingProfiles.cpp),
		 * while every pre-existing call site -- in particular NVDDR2's
		 * own hardcoded, frozen legacy instantiation -- is byte-for-byte
		 * unaffected by defaulting to the exact literals it always used. */
		ONFIConventionalTimingProfile(double t_RC, double t_DSC,
			sim_time_type t_DBSY, sim_time_type t_CS, sim_time_type t_RR,
			sim_time_type t_WB, sim_time_type t_WC, sim_time_type t_ADL, sim_time_type t_CALS,
			sim_time_type t_DQSRE, sim_time_type t_RPRE, sim_time_type t_RHW, sim_time_type t_CCS,
			sim_time_type t_WPST, sim_time_type t_WPSTH, bool model_confirm_command = false,
			unsigned int read_program_packet_count = 6, unsigned int erase_packet_count = 4);

		//Data input/ouput timing parameters related to bus frequency
		double t_RC; //Average RE cycle time, e.g. 6ns
		double t_DSC; //Average DQS cycle time, e.g. 6ns

		//flash timing parameters
		sim_time_type t_DBSY; //Dummy busy time, e.g. 500ns

		//ONFI command and address protocol timing parameters
		sim_time_type t_CS; //CE setup, e.g. 20ns
		sim_time_type t_RR; //Ready to data output, e.g. 20ns
		sim_time_type t_WB; //CLK HIGH to R/B LOW, e.g. 100ns
		sim_time_type t_WC; //WE cycle time, e.g. 25ns
		sim_time_type t_ADL; //ALE to data loading time, e.g. 70ns
		sim_time_type t_CALS; //ALE, CLE setup with ODT disabled, e.g. 15

		//ONFI data output protocol timing paramters
		sim_time_type t_DQSRE; //Access window of DQS from RE, e.g. 15ns
		sim_time_type t_RPRE; //Read preamble, e.g. 15ns
		sim_time_type t_RHW; //Data output to command, address, or data input, 100ns
		sim_time_type t_CCS; //Change column setup time to data in/out or next command, 300ns

		//ONFI data input protocol timing paramters
		sim_time_type t_WPST; //DQS write postamble, e.g. 6ns
		sim_time_type t_WPSTH; //DQS write postamble hold time, e.g. 15ns

		double TwoUnitDataOutTime; //The DDR delay for two-unit device data out
		sim_time_type ReadCommandTime[5];//Read command transfer time for different number of planes
		sim_time_type ReadDataOutSetupTime, ReadDataOutSetupTime_TwoPlane, ReadDataOutSetupTime_ThreePlane, ReadDataOutSetupTime_FourPlane;

		double TwoUnitDataInTime; //The DDR delay for two-unit device data in
		sim_time_type ProgramCommandTime[5];//Program command transfer time for different number of planes
		sim_time_type ProgramSuspendCommandTime;

		sim_time_type EraseCommandTime[5];
		sim_time_type EraseSuspendCommandTime;

		/* M1.4d.  The resolved packet counts this instance was actually
		 * built with, carried for provenance disclosure (so a reader can
		 * see WHY ReadCommandTime/ProgramCommandTime/EraseCommandTime have
		 * the values they do, not just the values themselves). */
		unsigned int ReadProgramPacketCount;
		unsigned int EraseResolvedPacketCount;
	};
}

#endif // !ONFICONVENTIONALTIMINGPROFILE_H
