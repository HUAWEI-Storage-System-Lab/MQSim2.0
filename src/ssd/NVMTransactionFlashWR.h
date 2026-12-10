#ifndef NVMTRANSACTIONFLASHWR_H
#define NVMTRANSACTIONFLASHWR_H

#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "../nvm_chip/NVM_Types.h"
#include "NVMTransactionFlash.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashER.h"

namespace SSD_Components
{
	class NVMTransactionFlashER;
	enum class WriteExecutionModeType { SIMPLE, COPYBACK };
	
	class NVMTransactionFlashWR : public NVMTransactionFlash
	{
	public:
		NVMTransactionFlashWR(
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
			page_status_type write_sectors_bitmap,
			data_timestamp_type data_timestamp);
		NVMTransactionFlashWR(
			Transaction_Source_Type source,
			stream_id_type stream_id,
			unsigned int data_size_in_byte,
			LPA_type lpa,
			PPA_type ppa,
			SSD_Components::UserRequest* user_io_request,
			FDPPlacementIdentifierType fdpPlacementIdentifier,
			NVM::memory_content_type content,
			NVMTransactionFlashRD* related_read,
			page_status_type write_sectors_bitmap,
			data_timestamp_type data_timestamp);
		NVMTransactionFlashWR(
			Transaction_Source_Type source,
			stream_id_type stream_id,
			unsigned int data_size_in_byte,
			LPA_type lpa,
			SSD_Components::UserRequest* user_io_request,
			IOFlowPriorityClass::Priority priority_class,
			FDPPlacementIdentifierType fdpPlacementIdentifier,
			NVM::memory_content_type content,
			page_status_type write_sectors_bitmap
			, data_timestamp_type data_timestamp);
		NVMTransactionFlashWR(
			Transaction_Source_Type source,
			stream_id_type stream_id,
			unsigned int data_size_in_byte,
			LPA_type lpa,
			SSD_Components::UserRequest* user_io_request,
			NVM::memory_content_type content,
			page_status_type write_sectors_bitmap,
			data_timestamp_type data_timestamp);
		NVMTransactionFlashWR(Transaction_Source_Type source,
			stream_id_type stream_id,
			unsigned int data_size_in_byte,
			LPA_type lpa,
			SSD_Components::UserRequest* user_io_request,
			IOFlowPriorityClass::Priority priority_class,
			FDPPlacementIdentifierType fdpPlacementIdentifier,
			NVM::memory_content_type content,
			NVMTransactionFlashRD* related_read,
			page_status_type write_sectors_bitmap,
			data_timestamp_type data_timestamp);
		NVM::memory_content_type Content; //The content of this transaction
		NVMTransactionFlashRD* RelatedRead; //If this write request must be preceded by a read (for partial page write), this variable is used to point to the corresponding read request
		NVMTransactionFlashER* RelatedErase;
		page_status_type write_sectors_bitmap;
		data_timestamp_type DataTimeStamp;
		WriteExecutionModeType ExecutionMode;
		FDPPlacementIdentifierType fdpPlacementIdentifier;
		/* B2b no-hint FDP.  True once ResolveForegroundPlacementIdentifier (called
		 * once, at the top of allocatePageInPlaneForUserWrite, before any mapping
		 * mutation) has validated this transaction's placement identity -- an
		 * explicit handle 0-9 as-is, or a genuine absent-hint pair resolved to the
		 * device's internal default. Pure object state: never set from an SQE
		 * field, never round-tripped through NVMe encode/decode, so a host can
		 * never forge it. Lets validateFDPInfo's allocator-level re-checks (never
		 * removed, see FlashBlockManagerFDP.cpp) skip ONLY the host-facing policy
		 * bound a second time, while the structural ruh>=NRUH_ bound still runs
		 * unconditionally regardless of this flag. Defaults false for every
		 * transaction, including every GC relocation (which never goes through
		 * resolution at all, since it reads identity from the victim block's own
		 * stored fields, never from a host hint). */
		bool fdpPlacementValidated{ false };
		int id;
		static unsigned int lastId_;
		bool IsOneShotProgram;
		unsigned int OneShotProgramBundleSize;
		/* Write-staging data-transfer dependency (see
		 * DataCacheManagerFlashSimple's own write-staging comment). True from
		 * the moment this transaction's bytes are reserved into SRAM/DRAM
		 * staging until its modeled transfer into that staging area
		 * completes; TSUBase::transactionIsReady refuses to dispatch a WRITE
		 * while this is true, so physical NAND programming cannot start
		 * consuming data the model has not yet finished transferring in.
		 * Defaults false for every transaction, including every transaction
		 * no write-staging path ever touches (reads, GC, WRITE_CACHE
		 * destage/eviction, erases) -- those are never set true, so this
		 * never gates them. */
		bool StagingTransferPending{ false };
	};
}

#endif // !WRITE_TRANSACTION_H
