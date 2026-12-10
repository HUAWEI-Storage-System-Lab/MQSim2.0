#ifndef PHYSICALPAGEADDRESS_H
#define PHYSICALPAGEADDRESS_H

#include "../NVMMemoryAddress.h"
#include "FlashTypes.h"

namespace NVM
{
	namespace FlashMemory
	{
		// A physical address is six coordinates and nothing else.  It used to
		// carry `static bool block_address_constraint_for_multiplane` - whether
		// neighbouring planes must share a block address for a multiplane command,
		// which is a property of one device's NAND - as process-wide state, with a
		// public static setter.  Nothing ever called that setter and nothing ever
		// read the flag, so it described no device and constrained nothing; it is
		// removed rather than given a per-device owner it has no reader for.
		class PhysicalPageAddress : public NVMMemoryAddress
		{
		public:
			flash_channel_ID_type ChannelID;
			flash_chip_ID_type ChipID;        //The flashchip ID inside its channel
			flash_die_ID_type DieID;
			flash_plane_ID_type PlaneID;
			flash_block_ID_type BlockID;
			flash_page_ID_type PageID;

			PhysicalPageAddress(const flash_channel_ID_type channel_id = 0, const flash_chip_ID_type chip_id = 0, const flash_die_ID_type die_id = 0,
				const flash_plane_ID_type plane_id = 0, const flash_block_ID_type block_id = 0, const flash_page_ID_type page_id = 0)
			{
				ChannelID = channel_id;
				ChipID = chip_id;
				DieID = die_id;
				PlaneID = plane_id;
				BlockID = block_id;
				PageID = page_id;
			}

			/* Copying is a memberwise copy of the six coordinates, and the
			 * compiler is what says so.  The hand-written copy constructor that
			 * used to stand here assigned the six members in a body and left
			 * assignment to the implicit operator, which C++11 deprecates
			 * (N-13): one operation specified twice, in two places, one of which
			 * grows a new coordinate on its own and the other of which does not.
			 * Both agreed while the coordinates numbered six and the base carried
			 * no state, and defaulting them keeps that agreement structural
			 * rather than clerical. */
			PhysicalPageAddress(const PhysicalPageAddress&) = default;
			PhysicalPageAddress& operator=(const PhysicalPageAddress&) = default;
		};
	}
}
#endif // !PageAddress_H
