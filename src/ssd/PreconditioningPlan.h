#ifndef PRECONDITIONINGPLAN_H
#define PRECONDITIONINGPLAN_H

#include <cstdint>
#include <map>

#include "SSD_Defs.h"
#include "FDPPlacementIdentifierType.h"
#include "PreconditioningSelector.h"
#include "Host_Interface_Defs.h"

namespace SSD_Components
{
	/* What one device is asked to initialize, and what it reports back.
	 *
	 * Preconditioning is INITIALIZATION, not workload.  Nothing on this path
	 * enqueues a timed command, advances simulated time, produces a host
	 * completion or touches a workload statistic; it writes the persistent
	 * metadata a populated device would already have.
	 *
	 * The division of labour is deliberate and is the substance of Stage 6B.11:
	 *
	 *   the ENCLOSURE  owns the workload-visible aggregate namespace, computes the
	 *                  exact target, selects the logical state globally, and uses
	 *                  the active placement policy to decide which backend each
	 *                  selected page belongs to;
	 *   each SSD       owns realization -- its own FTL structures, its own
	 *                  valid/free/invalid bookkeeping, its own placement-handle
	 *                  and reclaim-unit behaviour.
	 *
	 * The enclosure never manufactures backend FTL internals, and an SSD never
	 * decides how much of the aggregate occupancy is its share.
	 *
	 * WHY THE PLAN CARRIES NO PAGE LIST.  Selection is a bounded-memory permutation
	 * (PreconditioningSelector), so a plan describes the selection by its
	 * parameters rather than by enumerating it.  For an enclosure the pages are
	 * delivered one at a time as the enclosure walks the global selection in
	 * canonical order, so no per-backend list of every selected page is ever built
	 * by the planner.  The map the FTL realizes from is the pre-existing
	 * realization structure, not something this contract introduces. */
	struct PreconditioningPlan
	{
		LHA_type Usable_logical_pages = 0;   // the namespace this device exposes
		LHA_type Target_pages = 0;           // exactly how many to populate
		PreconditioningStrategy Strategy = PreconditioningStrategy::RANDOM;
		uint64_t Seed = 0;                   // this device's derived local seed
		/* The placement intent the workload would have supplied.  Propagated to the
		 * SSD, which owns the handle-to-reclaim-unit decision; the enclosure never
		 * chooses a reclaim unit itself.  Left at its default when the
		 * configuration expresses no intent, in which case the SSD applies whatever
		 * it does by default. */
		FDPPlacementIdentifierType Placement_hint;
		bool Has_placement_hint = false;
	};

	struct PreconditioningResult
	{
		LHA_type Usable_logical_pages = 0;
		LHA_type Populated_logical_pages = 0;
		/* Technology-specific summaries.  Zero when the mode does not apply. */
		unsigned int Zones_written = 0;         // ZNS
		unsigned int Zones_partially_written = 0;
		unsigned int Placement_handles_used = 0; // FDP
	};

	/* Seeds.  ONE authoritative configured seed drives everything; a backend's
	 * local seed is derived from it and the backend's index, never chosen
	 * independently, so the result cannot depend on the order backends happen to
	 * be visited or stored in. */
	/* Expand a selection made over PLACEMENT UNITS into the logical pages it covers.
 *
 * The selector chooses units, never pages.  For a page-mapped device the unit is
 * one page and this is the identity: unit i contributes exactly page i.  For ZNS
 * the unit is a whole zone, and unit i contributes the zone's pages in ascending
 * order, because a zone may hold a sequential prefix but never a set with holes.
 *
 * The exact page target is preserved at every percentage by truncating the LAST
 * unit in selection order -- the only unit that may be partially filled.  So the
 * target is met exactly, and the state stays one the device could have reached.
 *
 * `units` must already be ceil(target_pages / unit_capacity_pages); the caller
 * sizes the selector, because it also owns the strategy and the seed.
 *
 * unit_capacity_pages vs. unit_stride_pages (Option A, approved repair): a unit's
 * writable CAPACITY may be smaller than its logical STRIDE -- the LBA distance to
 * the next unit's own start -- whenever that stride is padded to a host-required
 * power of two (ZNS's ZoneSizeSectors() >= ZoneCapacitySectors()). Each unit
 * therefore contributes at most unit_capacity_pages, but successive units' bases
 * are unit_stride_pages apart, matching FlashBlockManagerZNS::getAddressFromLPA's
 * own zone_id recovery (lpa / zone_size_pages) exactly. A page-mapped device's
 * unit_capacity_pages == unit_stride_pages == 1, so this is unchanged for it.
 *
 * unit_offset shifts every selected unit by this stream's own starting unit
 * index -- 0 for a page-mapped device (whose selection is already stream-scoped
 * by the caller's own 0-based LPA convention) and for a ZNS stream that happens
 * to start at zone 0; otherwise the stream's own global starting zone, so this
 * stream's preconditioning lands in its own zones, not another stream's.
 */
inline void ExpandPreconditioningSelection(const PreconditioningSelector& selector,
	uint64_t unit_capacity_pages, uint64_t unit_stride_pages, uint64_t unit_offset,
	uint64_t target_pages, std::map<LPA_type, page_status_type>& out)
{
	if (unit_capacity_pages == 0) {
		PRINT_ERROR("A preconditioning placement unit of zero pages cannot be expanded.")
	}
	uint64_t remaining = target_pages;
	for (uint64_t i = 0; i < selector.Count() && remaining > 0; i++) {
		const uint64_t unit = selector.At(i);
		const uint64_t pages_here = (remaining < unit_capacity_pages) ? remaining : unit_capacity_pages;
		const uint64_t base = (unit_offset + unit) * unit_stride_pages;
		for (uint64_t k = 0; k < pages_here; k++) {
			out[(LPA_type)(base + k)] = FULL_PROGRAMMED_PAGE;
		}
		remaining -= pages_here;
	}
	if (remaining != 0) {
		PRINT_ERROR("A preconditioning selection of " << selector.Count() << " units of "
			<< unit_capacity_pages << " pages could not cover the target of " << target_pages
			<< " pages; " << remaining << " remained.")
	}
}

inline uint64_t DerivePreconditioningSeed(uint64_t global_seed, unsigned int backend_id)
	{
		uint64_t x = global_seed ^ (0x9e3779b97f4a7c15ULL * (uint64_t)(backend_id + 1));
		x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
		x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
		return x ^ (x >> 31);
	}
}

#endif // !PRECONDITIONINGPLAN_H
