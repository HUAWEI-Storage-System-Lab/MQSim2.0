#ifndef ZONESTATE_H
#define ZONESTATE_H

#include <string>

namespace SSD_Components
{
	// Zone states per the NVMe ZNS specification (TP4053).
	// Transition graph:
	//   EMPTY ---write/append---> IMP_OPEN
	//   EMPTY ---OPEN---> EXP_OPEN
	//   IMP_OPEN/EXP_OPEN ---WP==zone_capacity OR FINISH---> FULL
	//   IMP_OPEN/EXP_OPEN ---CLOSE---> CLOSED
	//   CLOSED ---write/append---> IMP_OPEN
	//   CLOSED ---OPEN---> EXP_OPEN
	//   * ---RESET---> EMPTY (resets write pointer; physically erases the backing blocks)
	//   * ---OFFLINE_set---> OFFLINE (admin op; not used in P2)
	//   FULL ---ZONE_READ_ONLY admin---> READ_ONLY (not used in P2)
	enum class ZoneState : unsigned int
	{
		EMPTY = 0,
		IMP_OPEN,
		EXP_OPEN,
		CLOSED,
		READ_ONLY,
		FULL,
		OFFLINE,
		COUNT // sentinel for histogram sizing -- not a real state
	};

	inline const char *ToCString(ZoneState s) noexcept
	{
		switch (s)
		{
		case ZoneState::EMPTY: return "EMPTY";
		case ZoneState::IMP_OPEN: return "IMP_OPEN";
		case ZoneState::EXP_OPEN: return "EXP_OPEN";
		case ZoneState::CLOSED: return "CLOSED";
		case ZoneState::READ_ONLY: return "READ_ONLY";
		case ZoneState::FULL: return "FULL";
		case ZoneState::OFFLINE: return "OFFLINE";
		default: return "UNKNOWN";
		}
	}

	// "Active" zones are everything except EMPTY/OFFLINE. MAR (Max Active
	// Resources) tracks the count of zones in active states.
	inline bool IsActive(ZoneState s) noexcept
	{
		return s != ZoneState::EMPTY && s != ZoneState::OFFLINE;
	}

	// "Open" zones are IMP_OPEN/EXP_OPEN -- they hold buffer resources.
	// MOR (Max Open Resources) tracks the count of zones in open states.
	inline bool IsOpen(ZoneState s) noexcept
	{
		return s == ZoneState::IMP_OPEN || s == ZoneState::EXP_OPEN;
	}
}

#endif // !ZONESTATE_H
