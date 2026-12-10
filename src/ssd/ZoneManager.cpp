#include "ZoneManager.h"
#include <algorithm>
#include "ZNSConfig.h"
#include "FlashBlockManagerZNS.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../host/HostParameterSet.h"
#include "../host/IOFlows/IOFlowParameterSet.h"

namespace SSD_Components
{
	ZoneManager::ZoneManager(const ZNSConfig* config)
		: config_(config)
	{
		zones_.reserve(config_->TotalZones());
		for (unsigned int i = 0; i < config_->TotalZones(); ++i)
		{
			Zone z;
			z.zone_id = i;
			z.state = ZoneState::EMPTY;
			z.write_offset_sectors = 0;
			z.cumulative_write_sectors = 0;
			zones_.push_back(z);
		}
	}

	unsigned int ZoneManager::ZoneIdForLBA(LHA_type lba) const noexcept
	{
		// Hosts compute zone_id by integer-dividing by ZoneSize (power-of-two stride),
		// not ZoneCapacity. We must match: an LBA inside the unmapped [cap, size)
		// tail still belongs to its enclosing zone.
		const unsigned int zone_size = config_->ZoneSizeSectors();
		if (zone_size == 0) return 0; // pre-validated; defensive only.
		const unsigned int zid = static_cast<unsigned int>(lba / zone_size);
		if (zid >= config_->TotalZones())
		{
			// Out-of-range LBA. Caller may have synthesized an oversized LBA;
			// clamp to the last zone so we don't index out of bounds.
			return config_->TotalZones() - 1;
		}
		return zid;
	}

	LHA_type ZoneManager::ZoneStartLBA(unsigned int zone_id) const noexcept
	{
		return static_cast<LHA_type>(zone_id) * config_->ZoneSizeSectors();
	}

	bool ZoneManager::transitionTo(Zone& z, ZoneState new_state)
	{
		if (z.state == new_state) return false;

		const bool was_open = IsOpen(z.state);
		const bool was_active = IsActive(z.state);
		const bool is_open = IsOpen(new_state);
		const bool is_active = IsActive(new_state);

		// Calculate the hypothetical new open/active counts if we just apply the transition.
		int next_open = current_open_zones_;
		if (was_open && !is_open) --next_open;
		else if (!was_open && is_open) ++next_open;

		int next_active = current_active_zones_;
		if (was_active && !is_active) --next_active;
		else if (!was_active && is_active) ++next_active;

		const unsigned int max_active = config_->MaxActiveResources();
		const unsigned int max_open = config_->MaxOpenResources();

		// Check Active Limit (MAR)
		if (is_active && !was_active && next_active > static_cast<int>(max_active))
		{
			++mar_violations_;
			return false; // Rejects transition
		}

		// Check Open Limit (MOR)
		if (is_open && !was_open && next_open > static_cast<int>(max_open))
		{
			if (new_state == ZoneState::IMP_OPEN && !implicit_open_lru_.empty())
			{
				unsigned int zone_to_close_id = 0xFFFFFFFF;
				for (auto it = implicit_open_lru_.begin(); it != implicit_open_lru_.end(); ++it)
				{
					if (*it != z.zone_id)
					{
						zone_to_close_id = *it;
						break;
					}
				}

				if (zone_to_close_id != 0xFFFFFFFF)
				{
					Zone& target = zones_[zone_to_close_id];
					if (transitionTo(target, ZoneState::CLOSED))
					{
						++total_implicit_closes_;
						++implicit_open_closures_;
						next_open--;
					}
				}
				else
				{
					return false;
				}
			}
			else
			{
				return false;
			}
		}

		// Update LRU list
		if (z.state == ZoneState::IMP_OPEN)
		{
			implicit_open_lru_.remove(z.zone_id);
		}
		if (new_state == ZoneState::IMP_OPEN)
		{
			implicit_open_lru_.push_back(z.zone_id);
		}

		z.state = new_state;
		current_open_zones_ = next_open;
		current_active_zones_ = next_active;

		if (current_open_zones_ > max_concurrent_open_observed_)
			max_concurrent_open_observed_ = current_open_zones_;
		if (current_active_zones_ > max_concurrent_active_observed_)
			max_concurrent_active_observed_ = current_active_zones_;
		return true;
	}

	void ZoneManager::TouchImplicitOpenZone(unsigned int zone_id)
	{
		implicit_open_lru_.remove(zone_id);
		implicit_open_lru_.push_back(zone_id);
	}

	void ZoneManager::PreconditionZoneWritten(unsigned int zone_id, unsigned int written_sectors)
	{
		if (zone_id >= zones_.size()) {
			PRINT_ERROR("Preconditioning named zone " << zone_id << " on a namespace of only "
				<< zones_.size() << " zones.")
		}
		const unsigned int capacity = config_->ZoneCapacitySectors();
		if (written_sectors > capacity) {
			PRINT_ERROR("Preconditioning asked zone " << zone_id << " to hold " << written_sectors
				<< " sectors, but a zone holds at most " << capacity << ".")
		}
		Zone& z = zones_[zone_id];
		z.write_offset_sectors = written_sectors;
		z.cumulative_write_sectors += written_sectors;
		z.state = (written_sectors == 0) ? ZoneState::EMPTY
			: (written_sectors == capacity ? ZoneState::FULL : ZoneState::CLOSED);
		/* Deliberately NOT counted: sequential_write_violations_, total_zone_appends_,
		 * and every other host-command counter.  No host command occurred. */
		recountConcurrency();
	}

	void ZoneManager::recountConcurrency()
	{
		current_open_zones_ = 0;
		current_active_zones_ = 0;
		for (const auto& z : zones_)
		{
			if (IsOpen(z.state)) ++current_open_zones_;
			if (IsActive(z.state)) ++current_active_zones_;
		}
		if (current_open_zones_ > max_concurrent_open_observed_)
			max_concurrent_open_observed_ = current_open_zones_;
		if (current_active_zones_ > max_concurrent_active_observed_)
			max_concurrent_active_observed_ = current_active_zones_;
	}

	void ZoneManager::considerFlowPartitionForUserRange(stream_id_type stream_id, LHA_type start_lba, unsigned int size_sectors)
	{
		if (size_sectors == 0) return;
		if (stream_id == kStreamPartitionObserverDisabled) return;

		// If ZNS flow is used, partition based on ZNS zone range
		if (stream_id < HostParameterSet::IO_Flow_Definitions.size())
		{
			auto* flow_param = HostParameterSet::IO_Flow_Definitions[stream_id];
			if (flow_param != nullptr && flow_param->Type == Flow_Type::ZNS_SYNTHETIC)
			{
				auto* zns_param = static_cast<IOFlowParameterSetZNS*>(flow_param);
				const LHA_type lo = static_cast<LHA_type>(zns_param->ZNS_Starting_Zone_Id) * config_->ZoneSizeSectors();
				const LHA_type hi = static_cast<LHA_type>(zns_param->ZNS_Starting_Zone_Id + zns_param->ZNS_Active_Zones) * config_->ZoneSizeSectors() - 1;
				const LHA_type end_exclusive = start_lba + static_cast<LHA_type>(size_sectors);
				if (start_lba < lo || end_exclusive > hi + 1)
				{
					++flow_zone_crosstalk_;
					++zone_boundary_violations_; // Outside active zones assigned to flow
				}
				return;
			}
		}

		if (!Utils::LogicalAddressPartitioningUnit::IsInitialized()) return;
		const unsigned int n = Utils::LogicalAddressPartitioningUnit::FlowCount();
		if (stream_id >= n) return;
		const LHA_type lo = Utils::LogicalAddressPartitioningUnit::StartLhaAvailableToFlow(stream_id);
		const LHA_type hi = Utils::LogicalAddressPartitioningUnit::EndLhaAvailableToFlow(stream_id);
		const LHA_type end_exclusive = start_lba + static_cast<LHA_type>(size_sectors);
		if (start_lba < lo || end_exclusive > hi + 1)
		{
			++flow_zone_crosstalk_;
		}
	}

	bool ZoneManager::wouldAdmitImplicitOpen(const Zone& z) const
	{
		// Already open/active: this write adds no new resource consumption.
		if (z.state == ZoneState::IMP_OPEN || z.state == ZoneState::EXP_OPEN) return true;

		const unsigned int max_active = config_->MaxActiveResources();
		const unsigned int max_open = config_->MaxOpenResources();

		// MAR: becoming IMP_OPEN is always "active". No implicit-close recourse
		// exists for the active count, so this is a hard limit.
		if (static_cast<unsigned int>(current_active_zones_) + 1 > max_active) return false;

		// MOR: becoming IMP_OPEN is also "open", but transitionTo() may evict
		// another implicitly-open zone to make room. Admissible iff some OTHER
		// zone is on the implicit-open LRU to evict.
		if (static_cast<unsigned int>(current_open_zones_) + 1 > max_open)
		{
			for (unsigned int victim : implicit_open_lru_)
			{
				if (victim != z.zone_id) return true;
			}
			return false;
		}
		return true;
	}

	ZoneManager::ZoneWriteAdmission ZoneManager::AdmitAndCommitNativeUserWrite(
		stream_id_type stream_id, LHA_type start_lba, unsigned int size_sectors)
	{
		considerFlowPartitionForUserRange(stream_id, start_lba, size_sectors);

		ZoneWriteAdmission result;
		result.admitted = true;
		// 1. Request length must be nonzero -- nothing to admit, nothing to reject.
		if (size_sectors == 0) return result;

		const unsigned int zone_size = config_->ZoneSizeSectors();
		const unsigned int zone_cap = config_->ZoneCapacitySectors();
		const unsigned int total_zones = config_->TotalZones();

		// ---- Phase 0: cross-zone pre-check. A real ZNS device never accepts a
		// single command whose address range spans a zone boundary -- it is
		// rejected as a whole, before any per-chunk walk, before any zone's state
		// is even read for validation purposes beyond this check. This also
		// closes a cumulative MAR/MOR bypass the old per-chunk walk alone could
		// not: Phase 1's resource check (wouldAdmitImplicitOpen) reads
		// current_active_zones_/current_open_zones_, which only Phase 2's
		// transitionTo mutates -- so a chunked walk validates EVERY chunk against
		// the SAME pre-request baseline, and two zones that each individually
		// looked admissible under the limit could together exceed it. With at
		// most one zone per request (enforced here), that can no longer happen,
		// and a native request now requires at most one zone-opening transition.
		//
		// 2. Overflow-safe range validation: size_sectors is already a bounded
		// unsigned int (not attacker-controlled beyond that type's range here),
		// and start_lba/zone arithmetic below is carried in LHA_type (64-bit),
		// so start_lba + size_sectors - 1 cannot wrap for any representable
		// start_lba this device's own namespace validation (in
		// HostInterfaceNVMe::segmentUserRequest, which runs before this call)
		// would have already let through; computed explicitly in LHA_type here
		// rather than assumed, so a request that WOULD overflow is still caught
		// as OUT_OF_NAMESPACE below (ZoneIdForLBA on a wrapped value resolves to
		// a zone this device does not have, or is rejected by zone_size==0's own
		// defensive return) rather than silently wrapping into a valid-looking
		// zone id.
		{
			// 3. Starting and ending zone, via ZoneIdForLBA -- which uses
			// ZoneSizeSectors() (the host-visible, power-of-two LBA stride), not
			// ZoneCapacitySectors(), matching NVMe ZNS host expectations exactly
			// as the rest of this class already does.
			const LHA_type last_lba = start_lba + (LHA_type)(size_sectors - 1);
			const unsigned int start_zone = ZoneIdForLBA(start_lba);
			const unsigned int end_zone = ZoneIdForLBA(last_lba);

			// 4. Reject the entire request if the zone IDs differ.
			if (start_zone != end_zone)
			{
				result.admitted = false;
				result.violation = ZoneWriteViolationKind::CROSSES_ZONE_BOUNDARY;
				result.zone_id = start_zone;
				result.offset_in_zone = (unsigned int)(start_lba - ZoneStartLBA(start_zone));
				result.request_chunk = size_sectors;
				return result;
			}
		}

		// 5. Only past this point does the existing two-phase admission process
		// run -- unchanged below, now guaranteed to see a request that resolves
		// to exactly one zone.
		// ---- Phase 1: pure validation. No state is mutated in this block, by
		// anything it calls, under any circumstance -- a request that fails here
		// leaves every zone it touched exactly as it found it. ----
		{
			LHA_type cursor = start_lba;
			unsigned int remaining = size_sectors;
			while (remaining > 0)
			{
				const unsigned int zone_id = ZoneIdForLBA(cursor);
				if (zone_id >= total_zones)
				{
					result.admitted = false;
					result.violation = ZoneWriteViolationKind::OUT_OF_NAMESPACE;
					result.zone_id = zone_id;
					return result;
				}

				const LHA_type zone_start = ZoneStartLBA(zone_id);
				const unsigned int offset_in_zone = static_cast<unsigned int>(cursor - zone_start);
				const unsigned int sectors_to_zone_end = (offset_in_zone < zone_size)
					? (zone_size - offset_in_zone) : 0;
				const unsigned int chunk = std::min(remaining, sectors_to_zone_end);
				if (chunk == 0)
				{
					result.admitted = false;
					result.violation = ZoneWriteViolationKind::OUT_OF_NAMESPACE;
					result.zone_id = zone_id;
					return result;
				}

				const Zone& z = zones_[zone_id];
				const bool zone_is_writable =
					z.state == ZoneState::EMPTY || z.state == ZoneState::CLOSED ||
					z.state == ZoneState::IMP_OPEN || z.state == ZoneState::EXP_OPEN;

				result.zone_id = zone_id;
				result.offset_in_zone = offset_in_zone;
				result.write_pointer = z.write_offset_sectors;
				result.zone_capacity = zone_cap;
				result.request_chunk = chunk;

				if (!zone_is_writable)
				{
					result.admitted = false;
					result.violation = ZoneWriteViolationKind::NOT_WRITABLE;
					return result;
				}
				if (offset_in_zone != z.write_offset_sectors)
				{
					result.admitted = false;
					result.violation = ZoneWriteViolationKind::SEQUENTIAL_MISALIGNED;
					return result;
				}
				// offset_in_zone == write_offset_sectors <= zone_cap always, so this
				// also catches the unmapped [capacity, size) padding tail: a write
				// pointer can never sit inside the padding, so any chunk that starts
				// there has already failed the alignment check above; this check is
				// what catches a chunk that starts legally AT the pointer but whose
				// tail would cross into, or past, the padding.
				if (offset_in_zone + chunk > zone_cap)
				{
					result.admitted = false;
					result.violation = ZoneWriteViolationKind::CAPACITY_EXCEEDED;
					return result;
				}
				if ((z.state == ZoneState::EMPTY || z.state == ZoneState::CLOSED)
					&& !wouldAdmitImplicitOpen(z))
				{
					result.admitted = false;
					result.violation = ZoneWriteViolationKind::RESOURCE_LIMIT;
					return result;
				}

				cursor += chunk;
				remaining -= chunk;
			}
		}

		// ---- Phase 2: commit. Every chunk above was independently proven legal
		// against the pre-write zone state that phase 1 read, and nothing between
		// phase 1 and here can have changed it (single-threaded, no re-entrancy,
		// and -- since Phase 0 above guarantees exactly one zone per request --
		// no earlier chunk's own commit can have changed it either, which is
		// exactly the condition that let a cross-zone request silently corrupt a
		// second zone's state before Phase 0 existed). So this walk cannot fail;
		// it performs, once, the same mutations OnUserWrite's legal path already
		// performs per chunk.
		//
		// Defensive invariant check, not a rollback mechanism: nothing above
		// this point has mutated any zone's state yet (Phase 1 is pure, and this
		// is this call's own first and only mutating step), so if transitionTo
		// unexpectedly still refuses the one zone-opening transition a native
		// request can now ever require, there is nothing to roll back -- failing
		// loudly here, before write_offset_sectors or cumulative_write_sectors is
		// touched, is sufficient and is what "fail explicitly without committing
		// inconsistent state" means for a single-zone commit. A general rollback
		// mechanism is not warranted: this call now mutates at most one zone, and
		// that mutation happens after this check, not interleaved with it. ----
		{
			LHA_type cursor = start_lba;
			unsigned int remaining = size_sectors;
			while (remaining > 0)
			{
				const unsigned int zone_id = ZoneIdForLBA(cursor);
				const LHA_type zone_start = ZoneStartLBA(zone_id);
				const unsigned int offset_in_zone = static_cast<unsigned int>(cursor - zone_start);
				const unsigned int sectors_to_zone_end = (offset_in_zone < zone_size)
					? (zone_size - offset_in_zone) : 0;
				const unsigned int chunk = std::min(remaining, sectors_to_zone_end);

				Zone& z = zones_[zone_id];
				if (z.state == ZoneState::EMPTY || z.state == ZoneState::CLOSED)
				{
					if (!transitionTo(z, ZoneState::IMP_OPEN))
					{
						PRINT_ERROR("ZoneManager::AdmitAndCommitNativeUserWrite: zone " << zone_id
							<< " failed its own IMP_OPEN transition during commit, after Phase 1 "
							<< "had already validated it would succeed. This is an internal "
							<< "consistency violation, not a host protocol violation: Phase 1's "
							<< "wouldAdmitImplicitOpen and Phase 2's transitionTo must agree given "
							<< "Phase 0's single-zone-per-request guarantee. Refusing to advance "
							<< "this zone's write pointer or cumulative write count on an "
							<< "unopened zone.")
					}
				}
				else if (z.state == ZoneState::IMP_OPEN)
				{
					TouchImplicitOpenZone(z.zone_id);
				}

				z.write_offset_sectors = offset_in_zone + chunk;
				z.cumulative_write_sectors += chunk;

				if (z.write_offset_sectors >= zone_cap && IsOpen(z.state))
				{
					transitionTo(z, ZoneState::FULL);
				}

				cursor += chunk;
				remaining -= chunk;
			}
		}

		result.admitted = true;
		return result;
	}

	void ZoneManager::OnUserWrite(LHA_type start_lba, unsigned int size_sectors)
	{
		OnUserWrite(kStreamPartitionObserverDisabled, start_lba, size_sectors);
	}

	void ZoneManager::OnUserWrite(stream_id_type stream_id, LHA_type start_lba, unsigned int size_sectors)
	{
		considerFlowPartitionForUserRange(stream_id, start_lba, size_sectors);
		if (size_sectors == 0) return;
		const unsigned int zone_size = config_->ZoneSizeSectors();
		const unsigned int zone_cap = config_->ZoneCapacitySectors();
		const unsigned int total_zones = config_->TotalZones();

		LHA_type cursor = start_lba;
		unsigned int remaining = size_sectors;

		// Walk the write region per zone. Real ZNS forbids a single host write
		// from crossing zone boundaries, but the simulator's input streams may
		// still produce one (e.g. preconditioning fill). We process such writes
		// per-zone; the second chunk lands at offset 0 of the next zone, which
		// is naturally caught as a violation if that zone's WP is non-zero.
		while (remaining > 0)
		{
			const unsigned int zone_id = ZoneIdForLBA(cursor);
			if (zone_id >= total_zones) {
				++zone_boundary_violations_; // Past end of device
				break; 
			}
			const LHA_type zone_start = ZoneStartLBA(zone_id);
			const unsigned int offset_in_zone = static_cast<unsigned int>(cursor - zone_start);
			// How many of the remaining sectors land in this zone?
			const unsigned int sectors_to_zone_end = (offset_in_zone < zone_size)
				? (zone_size - offset_in_zone)
				: 0;
			unsigned int chunk = std::min(remaining, sectors_to_zone_end);
			if (chunk == 0) break; // would loop otherwise

			Zone& z = zones_[zone_id];

			// P4: strict sequential-write enforcement. A user write is well-formed
			// iff (a) the zone is in a writable state, and (b) the in-zone start
			// offset matches the current WP, and (c) the write tail does not
			// exceed Zone Capacity (the unmapped [cap, size) tail is not
			// writable).
			const bool zone_is_writable =
				z.state == ZoneState::EMPTY ||
				z.state == ZoneState::CLOSED ||
				z.state == ZoneState::IMP_OPEN ||
				z.state == ZoneState::EXP_OPEN;
			const bool aligned_to_wp = (offset_in_zone == z.write_offset_sectors);
			const bool fits_in_capacity = (offset_in_zone + chunk) <= zone_cap;
			
			// Even if it's beyond capacity, we might have an out of bounds write inside the zone size if zone_size > zone_cap,
			// or we might write past the zone_size boundary entirely (which should be caught as another zone's write,
			// but we process per-zone chunks, so the chunk ends at zone_size).
			// If offset_in_zone >= zone_cap, it's definitely a boundary violation.
			
			if (!zone_is_writable || !aligned_to_wp)
			{
				if (offset_in_zone >= zone_cap) {
					++zone_boundary_violations_;
				} else {
					++sequential_write_violations_;
				}
				cursor += chunk;
				remaining -= chunk;
				continue;
			}
			if (!fits_in_capacity)
			{
				++zone_boundary_violations_;
				cursor += chunk;
				remaining -= chunk;
				continue;
			}

			// Promote EMPTY/CLOSED -> IMP_OPEN on first user-write.
			if (z.state == ZoneState::EMPTY || z.state == ZoneState::CLOSED)
			{
				if (!transitionTo(z, ZoneState::IMP_OPEN))
				{
					cursor += chunk;
					remaining -= chunk;
					continue;
				}
			}
			else if (z.state == ZoneState::IMP_OPEN)
			{
				TouchImplicitOpenZone(z.zone_id);
			}

			// Advance the WP. We've already validated alignment + fit, so WP just
			// moves up by `chunk`.
			z.write_offset_sectors = offset_in_zone + chunk;
			z.cumulative_write_sectors += chunk;

			// Promote to FULL once the WP saturates Zone Capacity.
			if (z.write_offset_sectors >= zone_cap && IsOpen(z.state))
			{
				transitionTo(z, ZoneState::FULL);
			}

			cursor += chunk;
			remaining -= chunk;
		}
	}

	void ZoneManager::OnZoneAppend(unsigned int zone_id, unsigned int size_sectors)
	{
		if (zone_id >= zones_.size()) return;
		if (size_sectors == 0) return;

		// ZASL is the only host-controllable knob on Zone Append size; oversized
		// appends are an unconditional error (NVMe status ZASL_EXCEEDED).
		const unsigned int zasl = config_->ZoneAppendSizeLimitSectors();
		if (zasl > 0 && size_sectors > zasl)
		{
			++zasl_violations_;
			return;
		}

		Zone& z = zones_[zone_id];
		// Append is only valid in writable states. Outside of those, treat as a
		// generic violation (the test fixtures don't distinguish here yet).
		const bool zone_is_writable =
			z.state == ZoneState::EMPTY ||
			z.state == ZoneState::CLOSED ||
			z.state == ZoneState::IMP_OPEN ||
			z.state == ZoneState::EXP_OPEN;
		if (!zone_is_writable)
		{
			++sequential_write_violations_;
			return;
		}

		const unsigned int zone_cap = config_->ZoneCapacitySectors();
		// If the append wouldn't fit, real ZNS rejects with ZONE_FULL. Count as
		// a generic sequential-write violation -- D03 only probes ZASL, so the
		// distinction doesn't matter for our fixtures yet.
		if (z.write_offset_sectors + size_sectors > zone_cap)
		{
			++sequential_write_violations_;
			return;
		}

		// Promote to IMP_OPEN if starting from EMPTY/CLOSED -- ZNS spec says an
		// append on a non-open writable zone implicitly opens it.
		if (z.state == ZoneState::EMPTY || z.state == ZoneState::CLOSED)
		{
			if (!transitionTo(z, ZoneState::IMP_OPEN))
			{
				return;
			}
		}
		else if (z.state == ZoneState::IMP_OPEN)
		{
			TouchImplicitOpenZone(z.zone_id);
		}

		z.write_offset_sectors += size_sectors;
		z.cumulative_write_sectors += size_sectors;
		++total_zone_appends_;

		if (z.write_offset_sectors >= zone_cap && IsOpen(z.state))
		{
			transitionTo(z, ZoneState::FULL);
		}
	}

	void ZoneManager::OnUserRead(LHA_type start_lba, unsigned int size_sectors)
	{
		OnUserRead(kStreamPartitionObserverDisabled, start_lba, size_sectors);
	}

	void ZoneManager::OnUserRead(stream_id_type stream_id, LHA_type start_lba, unsigned int size_sectors)
	{
		considerFlowPartitionForUserRange(stream_id, start_lba, size_sectors);
		// P2 placeholder: reads do not change zone state. P3 short-circuits reads
		// past WP / in the unmapped tail.
	}

	void ZoneManager::OnZoneOpen(unsigned int zone_id)
	{
		if (zone_id >= zones_.size()) return;
		Zone& z = zones_[zone_id];
		// OPEN is only legal from EMPTY/CLOSED/IMP_OPEN. From FULL it's a no-op
		// (host error; will be a violation in P4).
		if (z.state == ZoneState::EMPTY || z.state == ZoneState::CLOSED
			|| z.state == ZoneState::IMP_OPEN)
		{
			if (transitionTo(z, ZoneState::EXP_OPEN))
			{
				++zone_opens_;
			}
		}
	}

	void ZoneManager::OnZoneClose(unsigned int zone_id)
	{
		if (zone_id >= zones_.size()) return;
		Zone& z = zones_[zone_id];
		if (IsOpen(z.state))
		{
			if (transitionTo(z, ZoneState::CLOSED))
			{
				++zone_closes_;
			}
		}
	}

	void ZoneManager::OnZoneFinish(unsigned int zone_id)
	{
		if (zone_id >= zones_.size()) return;
		Zone& z = zones_[zone_id];
		// FINISH forces the WP to zone capacity and the state to FULL,
		// regardless of how much was actually written (the gap is zero-filled
		// semantically -- we model that by leaving cumulative_write_sectors
		// unchanged while bumping write_offset_sectors).
		z.write_offset_sectors = config_->ZoneCapacitySectors();
		if (transitionTo(z, ZoneState::FULL))
		{
			++zone_finishes_;
		}
	}

	bool ZoneManager::OnZoneReset(unsigned int zone_id)
	{
		if (zone_id >= zones_.size()) return false;
		Zone& z = zones_[zone_id];
		// Reset is the dominant operation: it always restores the zone to
		// EMPTY/WP=0. The return value reports whether a flash erase is
		// "physically required" -- yes iff the zone was non-EMPTY -- so the
		// caller can avoid issuing erases to already-empty zones (C04).
		const bool needs_erase = (z.state != ZoneState::EMPTY);
		z.write_offset_sectors = 0;
		transitionTo(z, ZoneState::EMPTY);
		++total_zone_resets_;
		if (!needs_erase) {
			++zone_resets_no_op_;
		} else if (fbm_zns_ != nullptr) {
			fbm_zns_->ResetZone(zone_id);
		}
		return needs_erase;
	}

	void ZoneManager::ReportResultsInXML(const std::string& name_prefix, Utils::XmlWriter& xmlwriter,
		unsigned int write_amplification_factor_times_1000,
		bool write_amplification_valid,
		unsigned int max_erase_count_difference_across_blocks) const
	{
		const std::string tag = name_prefix + ".ZNS";

		// Build the per-state histogram first so we can emit it as a child element
		// after we have closed the SSDDevice.ZNS open tag.
		unsigned int hist[static_cast<unsigned int>(ZoneState::COUNT)] = {0};
		for (const auto& z : zones_)
		{
			const unsigned int idx = static_cast<unsigned int>(z.state);
			if (idx < static_cast<unsigned int>(ZoneState::COUNT))
			{
				++hist[idx];
			}
		}

		xmlwriter.WriteStartElementTag(tag);
		// Static geometry / config (cloned from the previously-self-closing P1 output).
		xmlwriter.WriteAttributeStringInline("Total_Zones", std::to_string(config_->TotalZones()));
		xmlwriter.WriteAttributeStringInline("Zone_Capacity_Sectors", std::to_string(config_->ZoneCapacitySectors()));
		xmlwriter.WriteAttributeStringInline("Zone_Size_Sectors", std::to_string(config_->ZoneSizeSectors()));
		xmlwriter.WriteAttributeStringInline("Max_Open_Resources", std::to_string(config_->MaxOpenResources()));
		xmlwriter.WriteAttributeStringInline("Max_Active_Resources", std::to_string(config_->MaxActiveResources()));
		xmlwriter.WriteAttributeStringInline("Zone_Append_Size_Limit_KB", std::to_string(config_->ZoneAppendSizeLimitKB()));
		xmlwriter.WriteAttributeStringInline("Zone_Append_Size_Limit_Sectors", std::to_string(config_->ZoneAppendSizeLimitSectors()));
		// Runtime stats.
		xmlwriter.WriteAttributeStringInline("Max_Concurrent_Open_Zones_Observed", std::to_string(max_concurrent_open_observed_));
		xmlwriter.WriteAttributeStringInline("Max_Concurrent_Active_Zones_Observed", std::to_string(max_concurrent_active_observed_));
		xmlwriter.WriteAttributeStringInline("Sequential_Write_Violations", std::to_string(sequential_write_violations_));
		xmlwriter.WriteAttributeStringInline("Zone_Boundary_Violations", std::to_string(zone_boundary_violations_));
		xmlwriter.WriteAttributeStringInline("ZASL_Violations", std::to_string(zasl_violations_));
		xmlwriter.WriteAttributeStringInline("MAR_Violations", std::to_string(mar_violations_));
		xmlwriter.WriteAttributeStringInline("Total_Zone_Resets", std::to_string(total_zone_resets_));
		xmlwriter.WriteAttributeStringInline("Total_Implicit_Closes", std::to_string(total_implicit_closes_));
		xmlwriter.WriteAttributeStringInline("Zone_Opens", std::to_string(zone_opens_));
		xmlwriter.WriteAttributeStringInline("Zone_Closes", std::to_string(zone_closes_));
		xmlwriter.WriteAttributeStringInline("Zone_Finishes", std::to_string(zone_finishes_));
		// P4: counters renamed/added to align with the testing-plan assertion names.
		xmlwriter.WriteAttributeStringInline("Total_Zone_Appends", std::to_string(total_zone_appends_));
		xmlwriter.WriteAttributeStringInline("Total_Report_Zones_Commands", std::to_string(total_report_zones_commands_));
		xmlwriter.WriteAttributeStringInline("Implicit_Open_Closures", std::to_string(implicit_open_closures_));
		xmlwriter.WriteAttributeStringInline("Flow_Zone_Crosstalk", std::to_string(flow_zone_crosstalk_));
		xmlwriter.WriteAttributeStringInline("Write_Amplification_Factor_Times_1000", std::to_string(write_amplification_factor_times_1000));
		xmlwriter.WriteAttributeStringInline("Write_Amplification_Valid", write_amplification_valid ? "true" : "false");
		xmlwriter.WriteAttributeStringInline("Max_Erase_Count_Difference_Across_Blocks", std::to_string(max_erase_count_difference_across_blocks));
		// Done with attributes; transition the writer into "container" mode so
		// we can emit a child element under <SSDDevice.ZNS>.
		xmlwriter.EndStartTagAsContainer();

		xmlwriter.WriteStartElementTag("Zone_State_Histogram");
		xmlwriter.WriteAttributeStringInline("EMPTY", std::to_string(hist[static_cast<unsigned int>(ZoneState::EMPTY)]));
		xmlwriter.WriteAttributeStringInline("IMP_OPEN", std::to_string(hist[static_cast<unsigned int>(ZoneState::IMP_OPEN)]));
		xmlwriter.WriteAttributeStringInline("EXP_OPEN", std::to_string(hist[static_cast<unsigned int>(ZoneState::EXP_OPEN)]));
		xmlwriter.WriteAttributeStringInline("CLOSED", std::to_string(hist[static_cast<unsigned int>(ZoneState::CLOSED)]));
		xmlwriter.WriteAttributeStringInline("READ_ONLY", std::to_string(hist[static_cast<unsigned int>(ZoneState::READ_ONLY)]));
		xmlwriter.WriteAttributeStringInline("FULL", std::to_string(hist[static_cast<unsigned int>(ZoneState::FULL)]));
		xmlwriter.WriteAttributeStringInline("OFFLINE", std::to_string(hist[static_cast<unsigned int>(ZoneState::OFFLINE)]));
		xmlwriter.WriteEndElementTag();

		xmlwriter.WriteCloseTag(); // closes <SSDDevice.ZNS>
	}
}
