#include "SCAChannelArbiter.h"

namespace SSD_Components
{
	SCAChannelArbiter::SCAChannelArbiter(unsigned int chipCount, unsigned int dieCountPerChip)
		/* Reordered to match the header's own declaration order
		 * (previously -Wreorder-ctor flagged ca_last_release_time_ being
		 * initialized dead last despite being declared 6th). No member's
		 * own initializer expression ever reads another member -- every one
		 * uses only the constructor's own parameters or a literal -- so
		 * this reorder is purely cosmetic, confirmed to change no behavior. */
		: die_count_per_chip_(dieCountPerChip),
		  ca_status_(SCACABusStatus::IDLE), ca_owner_set_(false), ca_owner_chip_(0), ca_owner_die_(0),
		  ca_last_release_time_(chipCount * dieCountPerChip, INVALID_TIME),
		  dq_status_(SCADQBurstStatus::IDLE), dq_owner_set_(false), dq_owner_chip_(0), dq_owner_die_(0),
		  outstanding_dq_command_(chipCount * dieCountPerChip, false),
		  dq_paused_(chipCount * dieCountPerChip, false),
		  dq_paused_remaining_time_(chipCount * dieCountPerChip, 0)
	{
	}

	bool SCAChannelArbiter::CABusOwnedBy(flash_chip_ID_type chipId, flash_die_ID_type dieId) const
	{
		return ca_owner_set_ && ca_owner_chip_ == chipId && ca_owner_die_ == dieId;
	}

	void SCAChannelArbiter::AcquireCABus(flash_chip_ID_type chipId, flash_die_ID_type dieId)
	{
		if (ca_status_ == SCACABusStatus::BUSY && !CABusOwnedBy(chipId, dieId)) {
			PRINT_ERROR("SCA CA bus: acquiring a busy CA bus for a different LUN (chip "
				<< chipId << ", die " << dieId << ") while chip " << ca_owner_chip_
				<< ", die " << ca_owner_die_ << " still owns it!")
		}
		ca_status_ = SCACABusStatus::BUSY;
		ca_owner_set_ = true;
		ca_owner_chip_ = chipId;
		ca_owner_die_ = dieId;
	}

	void SCAChannelArbiter::ReleaseCABus(sim_time_type now)
	{
		if (ca_owner_set_) {
			ca_last_release_time_[index(ca_owner_chip_, ca_owner_die_)] = now;
		}
		ca_status_ = SCACABusStatus::IDLE;
		ca_owner_set_ = false;
	}

	bool SCAChannelArbiter::IsImmediateContinuation(flash_chip_ID_type chipId, flash_die_ID_type dieId, sim_time_type now) const
	{
		const sim_time_type last = ca_last_release_time_[index(chipId, dieId)];
		return last != INVALID_TIME && last == now;
	}

	sim_time_type SCAChannelArbiter::EarliestLegalReassertionTime(flash_chip_ID_type chipId, flash_die_ID_type dieId,
		sim_time_type turnaround_ns) const
	{
		const sim_time_type last = ca_last_release_time_[index(chipId, dieId)];
		if (last == INVALID_TIME) {
			return 0;
		}
		return last + turnaround_ns;
	}

	bool SCAChannelArbiter::DQBusOwnedBy(flash_chip_ID_type chipId, flash_die_ID_type dieId) const
	{
		return dq_owner_set_ && dq_owner_chip_ == chipId && dq_owner_die_ == dieId;
	}

	bool SCAChannelArbiter::StartOrResumeDQBurst(flash_chip_ID_type chipId, flash_die_ID_type dieId)
	{
		if (dq_status_ == SCADQBurstStatus::ACTIVE && !DQBusOwnedBy(chipId, dieId)) {
			// Sec 5.9.2: "Consecutive issuance of SCE packet without SCP
			// packet is not allowed." The caller must pause the current
			// owner first; this is not silently arbitrated here.
			return false;
		}
		dq_status_ = SCADQBurstStatus::ACTIVE;
		dq_owner_set_ = true;
		dq_owner_chip_ = chipId;
		dq_owner_die_ = dieId;
		// Resuming clears this LUN's own paused state, if it had one; a
		// fresh start from IDLE finds it already false.
		dq_paused_[index(chipId, dieId)] = false;
		return true;
	}

	void SCAChannelArbiter::PauseDQBurst(flash_chip_ID_type chipId, flash_die_ID_type dieId, sim_time_type remaining_time)
	{
		if (dq_status_ != SCADQBurstStatus::ACTIVE || !DQBusOwnedBy(chipId, dieId)) {
			PRINT_ERROR("SCA DQ bus: pausing (SCP) chip " << chipId << ", die " << dieId
				<< ", but that LUN does not currently own an ACTIVE DQ burst!")
		}
		dq_status_ = SCADQBurstStatus::IDLE;
		dq_owner_set_ = false;
		const unsigned int i = index(chipId, dieId);
		dq_paused_[i] = true;
		dq_paused_remaining_time_[i] = remaining_time;
	}

	bool SCAChannelArbiter::IsDQBurstPaused(flash_chip_ID_type chipId, flash_die_ID_type dieId) const
	{
		return dq_paused_[index(chipId, dieId)];
	}

	sim_time_type SCAChannelArbiter::GetPausedRemainingTime(flash_chip_ID_type chipId, flash_die_ID_type dieId) const
	{
		const unsigned int i = index(chipId, dieId);
		if (!dq_paused_[i]) {
			PRINT_ERROR("SCA DQ bus: querying paused remaining time for chip " << chipId
				<< ", die " << dieId << ", but that LUN does not currently have a paused DQ burst!")
		}
		return dq_paused_remaining_time_[i];
	}

	void SCAChannelArbiter::TerminateDQBurst(flash_chip_ID_type chipId, flash_die_ID_type dieId)
	{
		if (dq_status_ != SCADQBurstStatus::ACTIVE || !DQBusOwnedBy(chipId, dieId)) {
			// Sec 5.9.3: a paused burst must be resumed (SCE) before it may
			// be terminated; this is not done silently on the caller's
			// behalf.
			PRINT_ERROR("SCA DQ bus: terminating (SCT) chip " << chipId << ", die " << dieId
				<< ", but that LUN does not currently own an ACTIVE DQ burst "
				"(a paused burst must be resumed via SCE before SCT)!")
		}
		dq_status_ = SCADQBurstStatus::IDLE;
		dq_owner_set_ = false;
		dq_paused_[index(chipId, dieId)] = false;
	}

	bool SCAChannelArbiter::HasOutstandingDQCommand(flash_chip_ID_type chipId, flash_die_ID_type dieId) const
	{
		return outstanding_dq_command_[index(chipId, dieId)];
	}

	void SCAChannelArbiter::SetOutstandingDQCommand(flash_chip_ID_type chipId, flash_die_ID_type dieId, bool value)
	{
		outstanding_dq_command_[index(chipId, dieId)] = value;
	}
}
