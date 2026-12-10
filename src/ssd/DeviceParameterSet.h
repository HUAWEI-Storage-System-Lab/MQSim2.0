#ifndef DEVICE_PARAMETER_SET_H
#define DEVICE_PARAMETER_SET_H

#include "../ssd/SSD_Defs.h"
#include "../ssd/Host_Interface_Defs.h"
#include "../ssd/HostInterfaceBase.h"
#include "../ssd/DataCacheManagerBase.h"
#include "../ssd/FlashBlockManagerFDP.h"
#include "../ssd/AddressMappingUnitBase.h"
#include "../ssd/TSUBase.h"
#include "../ssd/ONFIChannelBase.h"
#include "../ssd/ONFITimingProfiles.h"
#include "../ssd/GCAndWLUnitPageLevel.h"
#include "../nvm_chip/NVM_Types.h"
#include "../sim/ParameterSetBase.h"
#include "../nvm_chip/FlashMemory/FlashParameterSet.h"
#include "../ssd/FlashBlockManagerBase.h"

class DeviceParameterSet : public ParameterSetBase
{
public:
	static int Seed;//Seed for random number generation (used in device's random number generators)
	static bool Enabled_Preconditioning;
	static NVM::NVM_Type Memory_Type;
	static HostInterface_Types HostInterface_Type;
	static SSD_Components::BlockAllocationSchemeType Block_Management_Mode;
	static bool NVMeFDPEnabled;
	static SSD_Components::RUHIsolationModes NVMeFDPMode;
	// --- ZNS parameters (only consulted when Block_Management_Mode == ZNS) ---
	// Stripe geometry: a zone consists of (channels * chips * dies * planes * blocks_per_zone)
	// physical blocks. The product of the stripe dimensions must evenly divide the
	// corresponding flash dimension; see ValidateAndAbortOnError().
	static unsigned int ZNS_Stripe_Channels;
	static unsigned int ZNS_Stripe_Chips;
	static unsigned int ZNS_Stripe_Dies;
	static unsigned int ZNS_Stripe_Planes;
	static unsigned int ZNS_Blocks_Per_Zone;
	// Resource limits exposed by the controller. MOR <= MAR per NVMe ZNS spec.
	static unsigned int ZNS_Max_Open_Resources;
	static unsigned int ZNS_Max_Active_Resources;
	// Zone Append Size Limit in KiB. 0 means "no limit" (same as ZASL=ZoneCap).
	static unsigned int ZNS_Zone_Append_Size_Limit_KB;
	static uint16_t IO_Queue_Depth;//For NVMe, it determines the size of the submission/completion queues; for SATA, it determines the size of NCQControlStructure
	/* How many commands this SSD's own NVMe host-interface consumer may have
	 * fetched and in progress at once.  It is the SSD's property: an enclosure's
	 * DPU has its own DPUParameterSet::Queue_Fetch_Size, and neither value affects
	 * the other. */
	static uint16_t Queue_Fetch_Size;
	static sim_time_type Host_Interface_Request_Processing_Delay;//Request processing delay within the controller, in nanoseconds
	/* One-way flight time on the HOST-FACING PCIe link, in nanoseconds, added to
	 * every message after the link has serialized it -- see
	 * communication/DelayParameter.h for the units and what a message is.
	 *
	 * It governs the link in a SingleSSD subsystem. A JBOF or SplitFTL frontend
	 * reaches its host over RDMA rather than this link, and its timing is
	 * RDMA_Latency's; the backend PCIe links have their own parameter,
	 * DPUParameterSet::Backend_PCIe_Propagation_Delay, so the two PCIe roles are
	 * configured independently.
	 *
	 * It lives with the device rather than with the host's lane configuration
	 * because it is physical-model configuration: the physical-configuration
	 * digest covers this parameter set, so a run's provenance records the
	 * transport latency it actually resolved. */
	static sim_time_type Host_PCIe_Propagation_Delay;
	static sim_time_type Write_Completion_Coalescing_Delay;//NVMe write CQE coalescing timeout, in nanoseconds (0 disables)
	static uint16_t Write_Completion_Coalescing_Threshold;//Flush pending write CQEs at this count (0 disables)
	static uint16_t Write_Completion_Coalescing_Min_InFlight;//Only coalesce when this many commands are in flight
	static SSD_Components::Caching_Mechanism Caching_Mechanism;
	static SSD_Components::Cache_Sharing_Mode Data_Cache_Sharing_Mode;//Data cache sharing among concurrently running I/O flows, if NVMe host interface is used
	static unsigned int Data_Cache_Capacity;//Data cache capacity in bytes
	static unsigned int Data_Cache_DRAM_Row_Size;//The row size of DRAM in the data cache, the unit is bytes
	static unsigned int Data_Cache_DRAM_Data_Rate;//Data access rate to access DRAM in the data cache, the unit is MT/s
	static unsigned int Data_Cache_DRAM_Data_Busrt_Size;//The number of bytes that are transferred in one burst (it depends on the number of DRAM chips)
	static sim_time_type Data_Cache_DRAM_tRCD;//tRCD parameter to access DRAM in the data cache, the unit is nano-seconds
	static sim_time_type Data_Cache_DRAM_tCL;//tCL parameter to access DRAM in the data cache, the unit is nano-seconds
	static sim_time_type Data_Cache_DRAM_tRP;//tRP parameter to access DRAM in the data cache, the unit is nano-seconds
	static double Data_Cache_Dirty_Writeback_High_Watermark;//Fraction of cache capacity that triggers proactive dirty writeback (0.0-1.0)
	static double Data_Cache_Dirty_Writeback_Low_Watermark;//Fraction of cache capacity at which proactive dirty writeback stops (0.0-1.0)
	/* Finite write-staging capacity for Device_Level_Data_Caching_Mode=TURNED_OFF
	 * streams: a write is acknowledged once its data has been transferred into
	 * this staging area, not at physical NAND program completion -- see
	 * DataCacheManagerFlashSimple's own write-staging comment. Logically
	 * distinct from Data_Cache_Capacity above: a WRITE_CACHE stream's own cache
	 * occupancy is unaffected by these fields, and vice versa. */
	static unsigned int Write_Staging_SRAM_Capacity;//Finite SRAM write-staging capacity in bytes; always enabled
	static unsigned int Write_Staging_SRAM_Bandwidth_MBps;//SRAM write-staging transfer bandwidth, decimal MB/s (1 MB = 1,000,000 bytes)
	static unsigned int Write_Staging_DRAM_Capacity;//Optional additional battery-backed DRAM write-staging capacity in bytes; 0 disables it
	static SSD_Components::Flash_Address_Mapping_Type Address_Mapping;
	static bool Ideal_Mapping_Table;//If mapping is ideal, then all the mapping entries are found in the DRAM and there is no need to read mapping entries from flash
	static unsigned int CMT_Capacity;//Size of SRAM/DRAM space that is used to cache address mapping table, the unit is bytes
	static SSD_Components::CMT_Sharing_Mode CMT_Sharing_Mode;//How the entire CMT space is shared among concurrently running flows
	static SSD_Components::Flash_Plane_Allocation_Scheme_Type Plane_Allocation_Scheme;
	static SSD_Components::Flash_Scheduling_Type Transaction_Scheduling_Policy;
	static double Overprovisioning_Ratio;//The ratio of spare space with respect to the whole available storage space of SSD
	static double GC_Exec_Threshold;//The threshold for the ratio of free pages that used to trigger GC
	static SSD_Components::GC_Block_Selection_Policy_Type GC_Block_Selection_Policy;
	static bool Use_Copyback_for_GC;
	static bool Preemptible_GC_Enabled;
	static double GC_Hard_Threshold;//The hard gc execution threshold, used to stop preemptible gc execution
	static bool Dynamic_Wearleveling_Enabled;
	static bool Static_Wearleveling_Enabled;
	static unsigned int Static_Wearleveling_Threshold;
	static sim_time_type Preferred_suspend_erase_time_for_read;//in nano-seconds, if the remaining time of the ongoing erase is smaller than Prefered_suspend_erase_time_for_read, then the ongoing erase operation will be suspended
	static sim_time_type Preferred_suspend_erase_time_for_write;//in nano-seconds, if the remaining time of the ongoing erase is smaller than Prefered_suspend_erase_time_for_write, then the ongoing erase operation will be suspended
	static sim_time_type Preferred_suspend_write_time_for_read;//in nano-seconds, if the remaining time of the ongoing write is smaller than Prefered_suspend_write_time_for_read, then the ongoing erase operation will be suspended
	static unsigned int Flash_Channel_Count;
	static unsigned int Flash_Channel_Width;//Channel width in byte
	static unsigned int Channel_Transfer_Rate;//MT/s
	/* M1.2c.  Tracks whether Channel_Transfer_Rate was actually stated in the
	 * XML, as opposed to silently holding its default.  LEGACY
	 * (Flash_Comm_Protocol=NVDDR2) construction always uses the field's value
	 * regardless, exactly as before; a modern (Flash_Comm_Protocol=NVLPDDR4)
	 * configuration instead derives its rate from ONFI_Timing_Mode, so an
	 * explicitly-stated Channel_Transfer_Rate there is redundant information
	 * that must exactly agree with the resolved mode's rate (see
	 * ValidateAndAbortOnError) rather than being silently ignored or allowed
	 * to silently win. */
	static bool Channel_Transfer_Rate_Seen;
	static unsigned int Chip_No_Per_Channel;
	/* M1.2c.  Flash_Comm_Protocol is now the PUBLIC interface-family selector:
	 * NVDDR2 names MQSim's original legacy NV-DDR2 constants (default,
	 * omitting every field below reproduces every pre-M1.1 configuration
	 * exactly); NVLPDDR4 names the ONFI 5.0/6.0 NV-LPDDR4 interface and
	 * requires ONFI_Revision to say which. (M1.2b introduced a separate
	 * ONFI_Data_Interface field for this; M1.2c retires it as redundant now
	 * that Flash_Comm_Protocol itself names the interface.) See
	 * ValidateAndAbortOnError for the combinations this rejects explicitly. */
	static SSD_Components::ONFI_Protocol Flash_Comm_Protocol;
	static SSD_Components::ONFI_Revision Onfi_Revision;
	static SSD_Components::ONFI_Protocol_Mode Onfi_Protocol_Mode;
	static bool Onfi_Protocol_Mode_Seen;
	static unsigned int Onfi_Timing_Mode;
	static bool Onfi_Timing_Mode_Seen;
	static SSD_Components::ONFITimingOverrides Onfi_Overrides;
	/* M1.4d.  The number of column/row address cycles a command's address
	 * phase transmits is device-dependent (ONFI 6.0 Parameter Page Byte
	 * 101, Sec 6.7.1.19) -- NVLPDDR4 (ONFI 5.0/6.0, Conventional or SCA)
	 * profiles now represent it explicitly instead of assuming a fixed
	 * packet count for every device. 0 means "not explicitly stated";
	 * ValidateAndAbortOnError resolves an unstated value to the
	 * specification's own documented reference default (2 column, 3 row
	 * -- "Throughout this specification examples are shown with 2-byte
	 * column addresses and 3-byte row addresses", Sec 6.7.1.19) rather
	 * than silently defaulting to 0, and that resolution -- reference
	 * default vs. explicit override -- is itself recorded in the
	 * Physical_Configuration_Provenance element (see SerializeToXml).
	 * Legacy (Flash_Comm_Protocol=NVDDR2) rejects these fields exactly
	 * like every other ONFI_* field -- NVDDR2's own fixed 6/4-packet
	 * convention is untouched and these fields have no meaning there. */
	static unsigned int Onfi_Column_Address_Cycles;
	static bool Onfi_Column_Address_Cycles_Seen;
	static unsigned int Onfi_Row_Address_Cycles;
	static bool Onfi_Row_Address_Cycles_Seen;
	static FlashParameterSet Flash_Parameters;

	/* M2.2 Checkpoint 1 (docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md §5).
	 * pSLC_Enabled defaults false and every field below is parsed
	 * unconditionally regardless of its value (the existing NVMeFDPMode
	 * precedent, "ignored-if-present when the feature is off, never
	 * rejected-if-present"), EXCEPT that the four latency/endurance fields
	 * use the _Seen pattern (ValidateAndAbortOnError rejects pSLC_Enabled=true
	 * with any of them unstated -- D5 permits no implicit default at all,
	 * unlike NVMeFDPMode's own optional default). */
	static bool pSLC_Enabled;
	static unsigned int pSLC_Reservation_Percent;
	static bool pSLC_Reservation_Percent_Seen;
	static sim_time_type pSLC_Read_Latency_ns;
	static bool pSLC_Read_Latency_ns_Seen;
	static sim_time_type pSLC_Program_Latency_ns;
	static bool pSLC_Program_Latency_ns_Seen;
	static sim_time_type pSLC_Erase_Latency_ns;
	static bool pSLC_Erase_Latency_ns_Seen;
	static unsigned int pSLC_Max_Erase_Count;
	static bool pSLC_Max_Erase_Count_Seen;
	// Policy defaults (not mandatory -- see M2.1 §5.1's "policy default"
	// column); real behavior for these is checkpoint 5's own scope, but the
	// values are parsed/validated now so the configuration surface is
	// complete and round-trips through SerializeToXml from this checkpoint on.
	static unsigned int pSLC_Fold_High_Watermark_Percent;
	static unsigned int pSLC_Fold_Low_Watermark_Percent;
	static bool pSLC_Idle_Fold_Enabled;
	/* M5 Phase 3B.  True only when the XML explicitly sets this element, so
	 * validation can tell "the user asked for idle-time background folding"
	 * from "this is just the compiled-in default" -- see
	 * ValidateDeviceParameters's own pSLC block for the diagnostic this
	 * gates. */
	static bool pSLC_Idle_Fold_Enabled_Seen;
	static unsigned int pSLC_Foldback_Reserve_Blocks_Per_Plane;

	void SerializeToXml(Utils::XmlWriter& xmlwriter);
	void DeserializeFromXml(rapidxml::xml_node<> *node);

	// Cross-cuts the per-element XML deserialization to catch mode/geometry/resource
	// errors as early as possible. Prints all detected issues to stdout (so the test
	// harness's stdout_contains assertions can see them) and aborts via exit(1) if
	// any error fired. Safe to call multiple times; idempotent.
	static void ValidateAndAbortOnError();
};

#endif // !DEVICE_PARAMETER_SET_H
