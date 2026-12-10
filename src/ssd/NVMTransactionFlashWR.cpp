#include "NVMTransactionFlashWR.h"


namespace SSD_Components
{
	unsigned int NVMTransactionFlashWR::lastId_ = 0;
	NVMTransactionFlashWR::NVMTransactionFlashWR(
		Transaction_Source_Type source, 
		stream_id_type stream_id,
		unsigned int data_size_in_byte,
		LPA_type lpa,
		PPA_type ppa,
		const NVM::FlashMemory::PhysicalPageAddress& address,
		SSD_Components::UserRequest* user_io_request,
		FDPPlacementIdentifierType fdpPlacementIdentifier,
		NVM::memory_content_type content,
		NVMTransactionFlashRD* related_read,
		page_status_type written_sectors_bitmap,
		data_timestamp_type data_timestamp)
		: NVMTransactionFlash(source, Transaction_Type::WRITE, stream_id, data_size_in_byte, lpa, ppa, address, user_io_request, IOFlowPriorityClass::UNDEFINED),
		  Content(content),
		  RelatedRead(related_read),
		  write_sectors_bitmap(written_sectors_bitmap),
		  DataTimeStamp(data_timestamp),
		  ExecutionMode(WriteExecutionModeType::SIMPLE),
		  IsOneShotProgram(false),
		  OneShotProgramBundleSize(1)
	{
		/* N-55.  This overload accepted the placement identifier and then dropped it,
		 * alone among the four that take one, so the member kept the
		 * {INVALID_VALUE, INVALID_VALUE} its own default constructor gives it -- a
		 * well-defined wrong value rather than indeterminate memory, which is why no
		 * sanitizer could flag it and the compiler's -Wunused-parameter on this very
		 * argument was the only standing signal.
		 *
		 * Its three callers are the garbage-collection page moves, and all were
		 * masked: GCAndWLUnitBase rebinds this field from the victim block when the
		 * GC read completes, which happens before the write is submitted and before
		 * AllocateNewPageForGc -- its only reader -- can see it.  That rebinding is
		 * deliberate and unchanged here: a relocated page belongs to the handle of
		 * the block it was cleaned out of, and that is only knowable once the read
		 * has completed.  This assignment fixes the constructor's own postcondition
		 * and nothing else, so the later rebinding still wins. */
		this->fdpPlacementIdentifier = fdpPlacementIdentifier;
		id = lastId_++;
	}

	NVMTransactionFlashWR::NVMTransactionFlashWR(
		Transaction_Source_Type source,
		stream_id_type stream_id,
		unsigned int data_size_in_byte,
		LPA_type lpa,
		PPA_type ppa,
		SSD_Components::UserRequest* user_io_request,
		FDPPlacementIdentifierType fdpPlacementIdentifier,
		NVM::memory_content_type content,
		NVMTransactionFlashRD* related_read,
		page_status_type written_sectors_bitmap,
		data_timestamp_type data_timestamp)
		: NVMTransactionFlash(source, Transaction_Type::WRITE, stream_id, data_size_in_byte, lpa, ppa, user_io_request, IOFlowPriorityClass::UNDEFINED),
		  Content(content),
		  RelatedRead(related_read),
		  write_sectors_bitmap(written_sectors_bitmap),
		  DataTimeStamp(data_timestamp),
		  ExecutionMode(WriteExecutionModeType::SIMPLE),
		  IsOneShotProgram(false),
		  OneShotProgramBundleSize(1)
	{
		this->fdpPlacementIdentifier = fdpPlacementIdentifier;
		id = lastId_++;
	}

	NVMTransactionFlashWR::NVMTransactionFlashWR(
		Transaction_Source_Type source,
		stream_id_type stream_id,
		unsigned int data_size_in_byte,
		LPA_type lpa,
		SSD_Components::UserRequest* user_io_request,
		IOFlowPriorityClass::Priority priority_class,
		FDPPlacementIdentifierType fdpPlacementIdentifier,
		NVM::memory_content_type content,
		page_status_type written_sectors_bitmap,
		data_timestamp_type data_timestamp)
		: NVMTransactionFlash(source, Transaction_Type::WRITE, stream_id, data_size_in_byte, lpa, NO_PPA, user_io_request, priority_class),
		  Content(content),
		  RelatedRead(nullptr),
		  write_sectors_bitmap(written_sectors_bitmap),
		  DataTimeStamp(data_timestamp),
		  ExecutionMode(WriteExecutionModeType::SIMPLE),
		  IsOneShotProgram(false),
		  OneShotProgramBundleSize(1)
	{
		this->fdpPlacementIdentifier = fdpPlacementIdentifier;
		id = lastId_++;
	}

	NVMTransactionFlashWR::NVMTransactionFlashWR(
		Transaction_Source_Type source,
		stream_id_type stream_id,
		unsigned int data_size_in_byte,
		LPA_type lpa,
		SSD_Components::UserRequest* user_io_request,
		NVM::memory_content_type content,
		page_status_type written_sectors_bitmap,
		data_timestamp_type data_timestamp)
		: NVMTransactionFlash(source, Transaction_Type::WRITE, stream_id, data_size_in_byte, lpa, NO_PPA, user_io_request, IOFlowPriorityClass::UNDEFINED),
		  Content(content),
		  RelatedRead(nullptr),
		  write_sectors_bitmap(written_sectors_bitmap),
		  DataTimeStamp(data_timestamp),
		  ExecutionMode(WriteExecutionModeType::SIMPLE),
		  fdpPlacementIdentifier(*FDPPlacementIdentifierType::Null()),
		  IsOneShotProgram(false),
		  OneShotProgramBundleSize(1)
	{
		id = lastId_++;
	}

	NVMTransactionFlashWR::NVMTransactionFlashWR(
		Transaction_Source_Type source,
		stream_id_type stream_id,
		unsigned int data_size_in_byte,
		LPA_type lpa,
		SSD_Components::UserRequest* user_io_request,
		IOFlowPriorityClass::Priority priority_class,
		FDPPlacementIdentifierType fdpPlacementIdentifier,
		NVM::memory_content_type content,
		NVMTransactionFlashRD* related_read,
		page_status_type written_sectors_bitmap,
		data_timestamp_type data_timestamp)
		: NVMTransactionFlash(source, Transaction_Type::WRITE, stream_id, data_size_in_byte, lpa, NO_PPA, user_io_request, priority_class),
		Content(content),
		RelatedRead(related_read),
		write_sectors_bitmap(written_sectors_bitmap),
		DataTimeStamp(data_timestamp),
		ExecutionMode(WriteExecutionModeType::SIMPLE),
		IsOneShotProgram(false),
		OneShotProgramBundleSize(1)
	{
		this->fdpPlacementIdentifier = fdpPlacementIdentifier;
		id = lastId_++;
	}
}