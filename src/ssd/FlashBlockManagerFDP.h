#ifndef FLASHBLOCKMANAGERFDP_H
#define FLASHBLOCKMANAGERFDP_H

#include <list>
#include "FlashBlockManagerBase.h"
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"

namespace SSD_Components
{

    /// Reclaim Unit Handle (RUH) isolation behavior for NVMe FDP.
    enum class RUHIsolationModes{
        INITIALLY_ISOLATED,   // Isolation only on first write; GC may co-locate data later.
        PERSISTENTLY_ISOLATED // Isolation persists across GC; data remains separated.
    };

    class FlashBlockManagerFDP : public FlashBlockManagerBase
    {
    public:
        FlashBlockManagerFDP(GCAndWLUnitBase* gc_and_wl_unit,
            unsigned int max_allowed_block_erase_count,
            unsigned int total_concurrent_streams_no,
            unsigned int channel_count,
            unsigned int chip_no_per_channel,
            unsigned int die_no_per_chip,
            unsigned int plane_no_per_die,
            unsigned int block_no_per_plane,
            unsigned int page_no_per_block,
            RUHIsolationModes ruhIsolationType,
            // M2.2 Checkpoint 1, Task 3 -- forwarded to FlashBlockManagerBase.
            // Defaulted so any existing caller that omits it is unaffected;
            // StorageSubsystemBuilder.cpp passes the device's real,
            // configured technology explicitly, not this default.
            Flash_Technology_Type flash_technology = Flash_Technology_Type::QLC,
            // M2.7 Checkpoint B.  Forwarded to FlashBlockManagerBase, which has
            // supported these generically since M2.4/M2.5 -- FDP's own
            // construction call site in StorageSubsystemBuilder.cpp does not
            // pass them yet (that wiring, and the real per-RUH acquisition
            // logic these enable, is Checkpoint C), so every existing caller
            // that omits them is unaffected: PslcEnabled() stays false and
            // initializeBookkeepingData() allocates no PSLC_Data_wf shell at
            // all, byte-identical to before this checkpoint. A unit test may
            // pass pslc_enabled=true directly to exercise the new shell in
            // isolation, as docs/pslc/M2.7_FDP_PSLC_ARCHITECTURE.md Sec 9
            // Checkpoint B's own test requirement describes.
            bool pslc_enabled = false,
            unsigned int pslc_reservation_percent = 0,
            unsigned int pslc_fold_high_watermark_percent = 100,
            unsigned int pslc_fold_low_watermark_percent = 0,
            unsigned int pslc_foldback_reserve_blocks_per_plane = 0,
            unsigned int pslc_max_erase_count = 0);
        ~FlashBlockManagerFDP() override;
        void AllocateBlockPageForNonexistingUserRead(NVMTransactionFlashRD* readTransaction) override;
        bool NonexistingUserReadWouldConsumeFreeBlock(NVMTransactionFlashRD* readTransaction) override;
        void AllocateBlockPageUserWrite(NVMTransactionFlashWR* flashWriteTransaction) override;
        void AllocateBlockPageForGcWrite(NVMTransactionFlashWR* flashWriteTransaction, const NVM::FlashMemory::PhysicalPageAddress& oldAddress) override;
        void AllocatePagesAndInvalidateRemainingPreconditioning(const stream_id_type stream_id, const NVM::FlashMemory::PhysicalPageAddress& plane_address, std::vector<NVM::FlashMemory::PhysicalPageAddress>& page_addresses, const FDPPlacementIdentifierType& placement) override;
        void AllocateBlockPageForAddrTranslationWrite(NVMTransactionFlashWR* transaction, bool is_for_gc) override;
        void SealOneShotWordline(const NVMTransactionFlashWR* transaction, unsigned int one_shot_bundle_size) override;
        // M2.7 Checkpoint C.  See FlashBlockManagerBase.h's own declarations
        // of AllocateBlockPagePslcUserWrite/ResolvePslcFrontierIndex/
        // PslcAllowsLazyFrontierAcquisition for the overridden contract.
        void AllocateBlockPagePslcUserWrite(NVMTransactionFlashWR* flashWriteTransaction) override;
        int ResolvePslcFrontierIndex(const NVMTransactionFlashWR* transaction) const override;
        bool PslcAllowsLazyFrontierAcquisition() const override { return true; }
        inline FDPPlacementIdentifierType* DefaultFDPInfo() override
        {
            // Non-owning: returns this instance's own cached default_fdp_info_
            // (see its declaration below), not a fresh heap allocation -- the
            // same non-owning-pointer convention FDPPlacementIdentifierType::
            // Null() already uses for the base class's own default.
            return &default_fdp_info_;
        }
        /* B2b no-hint FDP.  See FlashBlockManagerBase.h's own declaration for the
         * contract (called once, before any mapping mutation, foreground writes
         * only). Idempotent: a transaction whose fdpPlacementValidated is already
         * true returns immediately, unexamined -- this is what makes a second,
         * later call (e.g. a retried overfull write revisiting this same
         * dispatcher) safe rather than re-validating an already-resolved
         * DEFAULT_RUH_ value against the host-facing MAXPIDS_ bound a second
         * time, which would incorrectly reject it. */
        void ResolveForegroundPlacementIdentifier(NVMTransactionFlashWR* transaction) override;
    private:
        uint16_t NRG_ = 1; //Number of Reclaim Groups used for FDP
        uint16_t NRUH_ = FDPPlacementIdentifierType::HANDLE_COUNT; //Number of Reclaim Unit Handles used for FDP
        uint16_t MAXPIDS_ = 9; //Max Placement Identifier used for FDP
        uint16_t DEFAULT_RUH_ = 10;
        uint16_t DEFAULT_RGI_ = 0;
        // Backing storage for DefaultFDPInfo() below: a fixed value for this
        // instance's lifetime (DEFAULT_RGI_/DEFAULT_RUH_ are never reassigned
        // after construction), so one cached instance can be returned by
        // pointer on every call instead of heap-allocating a fresh one each
        // time with no caller able to free it safely (see DefaultFDPInfo()'s
        // own comment and AddressMappingUnitPageLevel.cpp's own note on why a
        // caller cannot take ownership of what this returns).
        FDPPlacementIdentifierType default_fdp_info_{ DEFAULT_RGI_, DEFAULT_RUH_ };
        // Confirmed dead -- no reference anywhere in this class.
        RUHIsolationModes RuhIsolationMode_;
        unsigned int totalConcurrentStreamsNo_;
        void initializeBookkeepingData();
        /* `rgi` is a genuinely, deliberately unused parameter, not an
         * oversight -- see FlashBlockManagerFDP.cpp's own
         * ResolvePslcFrontierIndex comment for the full explanation (the
         * one-reclaim-group assumption, enforced by validateFDPInfo
         * before this is ever called; a real fix for the day NRG_ > 1 is
         * supported is left for future work). Kept named, not unnamed, so the formula's own
         * missing rgi term stays visible to a reader rather than silently
         * disappearing from the signature. */
        inline int managementId(stream_id_type streamId, [[maybe_unused]] uint16_t rgi, uint16_t ruh) const
        {
            uint16_t total_ruh = NRG_ * NRUH_;
            return streamId * total_ruh + ruh;
        }
        /* B2b no-hint FDP.  `already_resolved` distinguishes two distinct
         * validation responsibilities that used to be conflated into one call:
         * (A) the raw host-request placement intent (already_resolved=false,
         * the default -- every PRE-EXISTING call site is unaffected) and (B) the
         * device-resolved physical placement identity (already_resolved=true,
         * passed ONLY from inside the two user-write allocators, carrying
         * transaction->fdpPlacementValidated). The complete absent-hint pair
         * -- BOTH rgi AND ruh equal to INVALID_VALUE -- is recognized FIRST,
         * before any numeric bound, and is not an error: it is the caller's
         * (ResolveForegroundPlacementIdentifier's) job to resolve it, not this
         * function's. A PARTIAL sentinel (exactly one of the two fields is
         * INVALID_VALUE) deliberately does NOT match that check and falls
         * through to the ordinary bounds below, where it is correctly rejected
         * without any new branch: ruh==INVALID_VALUE fails the structural
         * ruh>=NRUH_ bound (0xFFFF is never < NRUH_), and rgi==INVALID_VALUE
         * fails the existing rgi>=NRG_ bound.
         *
         * The structural ruh>=NRUH_ bound (fixed from the prior ruh>NRUH_,
         * which let ruh==NRUH_==11 -- one past the last valid array index --
         * through unrejected) runs UNCONDITIONALLY, every call, regardless of
         * already_resolved: it protects managementId()/array indexing from any
         * caller, present or future, not only from a host-supplied value. The
         * host-facing policy bound (source==USERIO && (ruh>MAXPIDS_ ||
         * rgi>=NRG_)) is skipped only when already_resolved is true, since that
         * value was not host-named -- it was resolved by this same class's own
         * ResolveForegroundPlacementIdentifier, which is the only code that may
         * ever set fdpPlacementValidated, and never from an SQE-decoded field. */
        inline void validateFDPInfo(Transaction_Source_Type source, uint16_t rgi, uint16_t ruh, bool already_resolved = false)
        {
            if (ruh == FDPPlacementIdentifierType::INVALID_VALUE && rgi == FDPPlacementIdentifierType::INVALID_VALUE)
            {
                return; // a genuine, complete absent hint -- not an error.
            }

            if (ruh >= NRUH_)
            {
                PRINT_ERROR("The RUH value is out of the allocated handle range!");
            }

            if (already_resolved)
            {
                return;
            }

            if (source == Transaction_Source_Type::USERIO && (ruh > MAXPIDS_ || rgi >= NRG_))
            {
                PRINT_ERROR("The specified RUH or RGI in the host IO request is greater than the allowed maximum value.");
            }
        }
    };
}

#endif // !FLASHBLOCKMANAGERFDP_H
