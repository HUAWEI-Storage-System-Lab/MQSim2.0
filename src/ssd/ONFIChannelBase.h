#ifndef ONFICHANNELBASE_H
#define ONFICHANNELBASE_H

#include "../nvm_chip/FlashMemory/FlashChip.h"
#include "NVMChannelBase.h"
#include "ONFIConventionalTimingProfile.h"
#include "SCAChannelArbiter.h"
#include "SCATimingProfile.h"

namespace SSD_Components
{
	/* M1.2c.  This is the PUBLIC interface-family identifier (it is exactly
	 * DeviceParameterSet::Flash_Comm_Protocol's type), not a description of the
	 * wire mechanism: NVDDR2 and NVLPDDR4 both drive a single shared
	 * Conventional bus (CE#/CLE/ALE/WE#/RE#) and differ only in which
	 * ONFIConventionalTimingProfile a channel was built with. NVDDR2 is
	 * MQSim's original, legacy NV-DDR2 constants; NVLPDDR4 is the ONFI
	 * 5.0/6.0 NV-LPDDR4 interface family (see ONFITimingProfiles.h for which
	 * revision/timing-mode selects which actual numbers). SCA (M1.3) is a
	 * genuinely different wire mechanism -- separate CA/DQ buses -- and is
	 * NOT a value of this enum: it is instead recorded by this channel
	 * carrying a non-null ScaArbiter (below) alongside Type==NVLPDDR4, since
	 * SCA is still the NVLPDDR4 interface family, just a different protocol
	 * mode on top of it (ONFI_Protocol_Mode, see ONFITimingProfiles.h). */
	enum class ONFI_Protocol {NVDDR2, NVLPDDR4};

	class ONFIChannelBase : public NVMChannelBase
	{
	public:
		/* dieCountPerChip/enableSCA/scaTiming trail with defaults that
		 * reproduce exactly what every pre-M1.3 call site already does
		 * (dieCountPerChip is irrelevant and ScaArbiter/ScaTiming stay
		 * null): neither existing ONFIChannelNVDDR2 (legacy) nor the
		 * NVLPDDR4-Conventional construction path added in M1.2c need to
		 * change their call sites. Only the new SCA construction path
		 * (M1.3) passes the real die count, true, and a profile. scaTiming
		 * is a pointer (not a reference) precisely so non-SCA callers pass
		 * nothing new at all; when non-null it is COPIED into a new
		 * heap-owned SCATimingProfile, not aliased. */
		ONFIChannelBase(flash_channel_ID_type channelID, unsigned int chipCount, NVM::FlashMemory::FlashChip** flashChips, ONFI_Protocol type,
			unsigned int channelWidth, const ONFIConventionalTimingProfile& timing,
			unsigned int dieCountPerChip = 1, bool enableSCA = false,
			const SCATimingProfile* scaTiming = nullptr);
		~ONFIChannelBase() override;
		flash_channel_ID_type ChannelID;
		NVM::FlashMemory::FlashChip** Chips;
		ONFI_Protocol Type;

		/* M1.3.  Both non-null only for a channel built with enableSCA=true
		 * (ONFI_Protocol_Mode=SCA); both null for every legacy NVDDR2 and
		 * every NVLPDDR4-Conventional channel, which continue to use
		 * GetStatus/SetStatus/Timing below exactly as before. Owned by this
		 * channel. ScaTiming is a SEPARATE type from Timing (below) rather
		 * than forced into its shape: SCA's command/address and DQ-setup
		 * constants (SCATimingProfile.h) have no one-for-one correspondence
		 * to Conventional's (t_CS, t_ADL, ...), so sharing one struct would
		 * either leave most of its fields unused for one protocol or the
		 * other, or misname what a field actually means. The data-burst
		 * RATE, which Table 4-36/4-38 state applies to both protocols
		 * identically at a given timing mode, is still read from Timing
		 * (DataInTransferTime/DataOutTransferTime below) even for an SCA
		 * channel -- only the command/address and setup-overhead constants
		 * are SCA-specific. */
		SCAChannelArbiter* ScaArbiter;
		SCATimingProfile* ScaTiming;

		/* M1.2a: the resolved interface timing for this channel, and the channel
		 * width its data-burst durations are computed against.  These live on the
		 * base rather than on a protocol-specific subclass so the shared execution
		 * core can schedule against any Conventional-protocol channel without
		 * knowing which ONFI revision produced the numbers. */
		unsigned int ChannelWidth; //channel width in bytes
		ONFIConventionalTimingProfile Timing;

		/* Data-burst durations.  These return double, not sim_time_type: every
		 * caller either adds the result to a sim_time_type (converting once, at
		 * the caller) or accumulates it into one.  Rounding the result here
		 * instead would move that single conversion earlier and change event
		 * timestamps, so the double is deliberately carried out to the call site
		 * exactly as the NVDDR2DataIn/OutTransferTime macros these replaced did. */
		double DataInTransferTime(unsigned int data_size_in_byte) const
		{
			return (((double)data_size_in_byte / (double)ChannelWidth / 2.0) * (double)Timing.TwoUnitDataInTime);
		}

		double DataOutTransferTime(unsigned int data_size_in_byte) const
		{
			return (((double)data_size_in_byte / (double)ChannelWidth / 2.0) * (double)Timing.TwoUnitDataOutTime);
		}

		/* M1.3.  Identical expression to the two methods above, reading
		 * ScaTiming's TwoUnitData*Time instead of Timing's -- the data-burst
		 * RATE math is unchanged between protocols (see ScaTiming's own
		 * comment); only command/address and setup timing differ. Callable
		 * only on a channel with ScaArbiter/ScaTiming non-null. */
		double DataInTransferTimeSCA(unsigned int data_size_in_byte) const
		{
			return (((double)data_size_in_byte / (double)ChannelWidth / 2.0) * (double)ScaTiming->TwoUnitDataInTime);
		}

		double DataOutTransferTimeSCA(unsigned int data_size_in_byte) const
		{
			return (((double)data_size_in_byte / (double)ChannelWidth / 2.0) * (double)ScaTiming->TwoUnitDataOutTime);
		}

		BusChannelStatus GetStatus()
		{
			return status;
		}

		void SetStatus(BusChannelStatus new_status, NVM::FlashMemory::FlashChip* target_chip)
		{
			if (((status == BusChannelStatus::IDLE && new_status == BusChannelStatus::IDLE)
				|| (status == BusChannelStatus::BUSY && new_status == BusChannelStatus::BUSY))
				&& (current_active_chip != target_chip)) {
				PRINT_ERROR("Bus " << ChannelID << ": illegal bus status transition!")
			}

			status = new_status;
			if (status == BusChannelStatus::BUSY) {
				current_active_chip = target_chip;
			} else {
				current_active_chip = nullptr;
			}
		}
	private:
		BusChannelStatus status;
		NVM::FlashMemory::FlashChip* current_active_chip;
		unsigned int chip_count;
	};
}

#endif // !CHANNEL_H
