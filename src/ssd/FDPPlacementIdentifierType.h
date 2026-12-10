#ifndef FDP_PLACEMENT_IDENTIFIER_TYPE_H
#define FDP_PLACEMENT_IDENTIFIER_TYPE_H

#include "../sim/Sim_Defs.h"

struct FDPPlacementIdentifierType
{
    uint16_t reclaimGroupIdentifier;
    uint16_t placementHandle;

    static constexpr uint16_t INVALID_VALUE = 0xFFFF;

    /* How many reclaim unit handles this build implements, per reclaim group.
     * FlashBlockManagerFDP::NRUH_ takes its value from here so that the handle space has ONE
     * definition: the block manager allocates write frontiers against it, and DeviceStats sizes
     * its per-handle garbage-collection counters from it.  Handles 0..MAXPIDS_ are the ones a
     * host write may name; the remainder are internal (DEFAULT_RUH_). */
    static constexpr uint16_t HANDLE_COUNT = 11;

    FDPPlacementIdentifierType()
    {
        reclaimGroupIdentifier = INVALID_VALUE;
        placementHandle = INVALID_VALUE;
    }

    FDPPlacementIdentifierType(uint16_t reclaimGroupIdentifier, uint16_t placementHandle)
    {
        this->reclaimGroupIdentifier = reclaimGroupIdentifier;
        this->placementHandle = placementHandle;
    }

    static FDPPlacementIdentifierType* Null() {
        static FDPPlacementIdentifierType null_instance{ INVALID_VALUE, INVALID_VALUE };
        return &null_instance;
    }
};

#endif //!FDP_PLACEMENT_IDENTIFIER_TYPE_H