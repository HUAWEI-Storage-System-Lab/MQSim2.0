#ifndef STREAM_PARAMETER_SET_H
#define STREAM_PARAMETER_SET_H

#include "../sim/ParameterSetBase.h"
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "../ssd/CachingMode.h"
#include "../ssd/SSD_Defs.h"

enum class Host_Completion_Check_Mode { POLLING, INTERRUPT };

class StreamParameterSet : public ParameterSetBase
{
public:
	SSD_Components::Caching_Mode Device_Level_Data_Caching_Mode{ SSD_Components::Caching_Mode::TURNED_OFF };
	Host_Completion_Check_Mode Host_Completion_Check_Mode_{ Host_Completion_Check_Mode::POLLING };
	sim_time_type Host_Completion_Check_Delay{ 0 };  // nanoseconds, added to end-to-end latency
	sim_time_type Host_Request_Submission_Delay{ 1000 };  // nanoseconds, delay before request can be submitted
	flash_channel_ID_type* Channel_IDs{ nullptr };							//Resource partitioning: which channel ids are allocated to this stream
	flash_chip_ID_type* Chip_IDs{ nullptr };								//Resource partitioning: which chip ids are allocated to this stream
	flash_die_ID_type* Die_IDs{ nullptr };									//Resource partitioning: which die ids are allocted to this stream
	flash_plane_ID_type* Plane_IDs{ nullptr };								//Resource partitioning: which plane ids are allocated to this stream
	unsigned int Initial_Occupancy_Percentage;//Percentage of the logical space that is written when preconditioning is performed
	int Channel_No{0}, Chip_No{ 0 }, Die_No{ 0 }, Plane_No{ 0 };
	LHA_type Address_Range_Start{ 0 };
	LHA_type Address_Range_End{ 0 };

	StreamParameterSet() = default;
	// Channel_IDs/Chip_IDs/Die_IDs/Plane_IDs are NOT always owned by this
	// object: DeserializeFromXml heap-allocates them (and marks
	// owns_id_arrays_ true), but a sizeable number of existing callers --
	// chiefly unit-test fixtures, and main.cpp's hardcoded default workload --
	// point these fields at storage they own themselves (static arrays,
	// std::vector::data()), relying on StreamParameterSet never deleting them.
	// owns_id_arrays_ records which contract this particular instance was
	// built under, so the destructor/copy operations below only delete[] or
	// deep-copy when this object itself allocated the arrays; a non-owning
	// instance is copied shallowly (aliasing the same external pointers, each
	// copy still not responsible for freeing them), exactly like the
	// compiler-generated copy this class had before.
	StreamParameterSet(const StreamParameterSet& other);
	StreamParameterSet& operator=(const StreamParameterSet& other);
	~StreamParameterSet() override;

	void SerializeToXml(Utils::XmlWriter& xmlwrite) override;
	void DeserializeFromXml(rapidxml::xml_node<>* node) override;
private:
	bool owns_id_arrays_{ false };
};

#endif // !STREAM_PARAMETER_SET_H