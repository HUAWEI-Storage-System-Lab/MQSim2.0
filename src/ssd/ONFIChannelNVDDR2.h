#ifndef ONFICHANNELNVDDR2_H
#define ONFICHANNELNVDDR2_H

#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "ONFIChannelBase.h"
#include "ONFIConventionalTimingProfile.h"

namespace SSD_Components
{
	/* M1.2a: this type now only *selects* a timing profile -- the legacy NV-DDR2
	 * one, built from the same constants and defaults it has always used -- and
	 * hands it to ONFIChannelBase, which owns the channel resource and the
	 * durations the execution core schedules against.  It deliberately adds no
	 * state and no behaviour of its own: a second Conventional-protocol revision
	 * is a different profile passed to the same base, not another subclass. */
	class ONFIChannelNVDDR2 : public ONFIChannelBase
	{
	public:
		ONFIChannelNVDDR2(flash_channel_ID_type channelID, unsigned int chipCount, NVM::FlashMemory::FlashChip** flashChips, unsigned int ChannelWidth,
                          double t_RC = 6, double t_DSC = 6,
			sim_time_type t_DBSY = 500, sim_time_type t_CS = 20, sim_time_type t_RR = 20,
			sim_time_type t_WB = 100, sim_time_type t_WC = 25, sim_time_type t_ADL = 70, sim_time_type t_CALS = 15,
			sim_time_type t_DQSRE = 15, sim_time_type t_RPRE = 15, sim_time_type t_RHW = 100, sim_time_type t_CCS = 300,
			sim_time_type t_WPST = 6, sim_time_type t_WPSTH = 15);
	};
}

#endif // !ONFICHANNELNVDDR2_H
