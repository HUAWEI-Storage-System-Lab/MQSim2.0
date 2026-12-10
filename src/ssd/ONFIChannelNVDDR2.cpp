#include "ONFIChannelNVDDR2.h"

namespace SSD_Components
{
	ONFIChannelNVDDR2::ONFIChannelNVDDR2(flash_channel_ID_type channelID, unsigned int chipCount, NVM::FlashMemory::FlashChip** flashChips, unsigned int ChannelWidth,
                                         double t_RC, double t_DSC,
		sim_time_type t_DBSY, sim_time_type t_CS, sim_time_type t_RR,
		sim_time_type t_WB, sim_time_type t_WC, sim_time_type t_ADL, sim_time_type t_CALS,
		sim_time_type t_DQSRE, sim_time_type t_RPRE, sim_time_type t_RHW, sim_time_type t_CCS,
		sim_time_type t_WPST, sim_time_type t_WPSTH)
		: ONFIChannelBase(channelID, chipCount, flashChips, ONFI_Protocol::NVDDR2, ChannelWidth,
			ONFIConventionalTimingProfile(t_RC, t_DSC, t_DBSY, t_CS, t_RR, t_WB, t_WC, t_ADL, t_CALS,
				t_DQSRE, t_RPRE, t_RHW, t_CCS, t_WPST, t_WPSTH))
	{
	}
}
