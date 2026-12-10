#ifndef GCANDWLUNITBASE_H
#define GCANDWLUNITBASE_H

#include <queue>
#include "../sim/SimObject.h"
#include "../nvm_chip/FlashMemory/FlashChip.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "../utils/RandomGenerator.h"
#include "NVMPHYONFI.h"
#include "Stats.h"
/* M6 closure.  AddressMappingUnitBase.h/FlashBlockManagerBase.h/TSUBase.h
 * are deliberately NOT included here -- every use in this header is a
 * raw pointer parameter or member, and the forward declarations below
 * already cover each. Each of those three headers included this one
 * right back, which is exactly the circular-dependency class M6's own
 * audit found; removing the redundant side here (not either of theirs)
 * breaks it without touching their own, equally one-directional need for
 * this header's types. */


namespace SSD_Components
{
	enum class GC_Block_Selection_Policy_Type {
		GREEDY,
		RGA,						/*The randomized-greedy algorithm described in: "B. Van Houdt, A Mean Field Model
									for a Class of Garbage Collection Algorithms in Flash - based Solid State Drives,
									SIGMETRICS, 2013" and "Stochastic Modeling of Large-Scale Solid-State Storage
									Systems: Analysis, Design Tradeoffs and Optimization, SIGMETRICS, 2013".*/
		RANDOM, RANDOM_P, RANDOM_PP,/*The RANDOM, RANDOM+, and RANDOM++ algorithms described in: "B. Van Houdt, A Mean
									Field Model  for a Class of Garbage Collection Algorithms in Flash - based Solid
									State Drives, SIGMETRICS, 2013".*/
		FIFO						/*The FIFO algortihm described in P. Desnoyers, "Analytic  Modeling  of  SSD Write
									Performance, SYSTOR, 2012".*/
	};

	/* For diagnostics only (e.g. a rejected preconditioning
	 * distribution needs to name which policy produced it); not used by any
	 * simulation logic. */
	const char* ToCString(GC_Block_Selection_Policy_Type policy);

	class AddressMappingUnitBase;
	class FlashBlockManagerBase;
	class TSUBase;
	class NVMPHYONFI;
	class PlaneBookKeepingType;
	class BlockPoolSlotType;

	/*
	* This class implements thet the Garbage Collection and Wear Leveling module of MQSim.
	*/
	class GCAndWLUnitBase : public MQSimEngine::SimObject
	{
	public:
		GCAndWLUnitBase(
                const sim_object_id_type& id,
                AddressMappingUnitBase* address_mapping_unit,
                FlashBlockManagerBase* block_manager,
                TSUBase* tsu,
                NVMPHYONFI* flash_controller,
                GC_Block_Selection_Policy_Type block_selection_policy,
                double gc_threshold,
                bool preemptible_gc_enabled,
                double gc_hard_threshold,
                unsigned int channel_count,
                unsigned int chipsPerChannel,
                unsigned int die_no_per_chip,
                unsigned int plane_no_per_die,
                unsigned int block_no_per_plane,
                unsigned int page_no_per_block,
                unsigned int sector_no_per_page,
                bool use_copyback,
                double rho,
                unsigned int max_ongoing_gc_reqs_per_plane,
                bool dynamic_wearleveling_enabled,
                bool static_wearleveling_enabled,
                unsigned int static_wearleveling_threshold, int seed,
                // This device's counters.  A garbage collection or wear levelling
                // execution belongs to the device whose blocks it moved, so the unit
                // records into the counters of the device it serves.
                DeviceStats& device_stats);
		virtual ~GCAndWLUnitBase() = default;
		void SetupTriggers();
		void StartSimulation();
		void ValidateSimulationConfig();
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*);

		virtual bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) = 0;
		virtual void CheckGcRequired(const unsigned int BlockPoolSize, const NVM::FlashMemory::PhysicalPageAddress& planeAddress) = 0;
		GC_Block_Selection_Policy_Type GetGcPolicy();
		unsigned int GetGCPolicySpecificParameter();//Returns the parameter specific to the GC block selection policy: threshold for random_pp, set_size for RGA
		/* Returns the number of free BLOCKS in a plane's pool below which garbage
		 * collection is triggered: block_pool_gc_threshold is
		 * `GC_Exec_Threshold * block_no_per_plane`.  It was named
		 * ...FreePages..., which is how Stage 6B.2 came to record a non-existent
		 * block-minus-page unit mismatch at its one arithmetic use site (N-19).
		 * The arithmetic was always consistent; only the name was wrong. */
		unsigned int GetMinimumNumberOfFreeBlocksBeforeGC();
		bool UseDynamicWearleveling();
		bool UseStaticWearleveling();
		bool StopServicingWrites(const NVM::FlashMemory::PhysicalPageAddress& plane_address);

		/* M2.5 Checkpoint 4 (Stage 2-6).  pSLC fold-back: isolated GREEDY victim
		 * selection scoped to the pSLC pool only (never the native pool GC/WL
		 * above serves), native-destination reservation (Stage 3), and
		 * migration reusing the EXACT SAME barrier/dispatch/completion
		 * machinery as native GC/WL (Transaction_Source_Type::GC_WL, Locked_LPAs,
		 * SetBarrierForAccessingPhysicalBlock, AllocateNewPageForGc) -- see
		 * handleTransactionServicedSignalFromPHY below, which distinguishes a
		 * fold-back episode from a native one purely by the SOURCE block's own
		 * Mode, not by a second transaction-source tag or a second locking
		 * protocol. NOT virtual: Stage 2 requires GREEDY unconditionally,
		 * regardless of the device's own configured native GC policy, so there
		 * is exactly one implementation, not a per-subclass override. Checked
		 * on every pSLC write (AllocateBlockPagePslcUserWrite), mirroring
		 * CheckGcRequired's own call-site pattern but triggered on occupancy
		 * percent rather than free-block count, since occupancy is page-, not
		 * block-, granular. */
		void CheckFoldbackRequired(const NVM::FlashMemory::PhysicalPageAddress& plane_address);
		/* M5 Phase 2 (occ50 accounting).  Independent of any configured
		 * selection policy's own sampling: an exhaustive scan of this plane's
		 * blocks using the exact same eligibility predicate GREEDY's own
		 * scan and the RGA fallback scan already use
		 * (isSafeGcWlCandidate && at least one invalid page to reclaim).
		 * Answers "does a genuinely eligible victim exist on this plane right
		 * now", independent of whether RANDOM/RGA sampling would currently
		 * find it. Read-only; never consulted by CheckGcRequired itself. */
		bool HasEligibleGcVictim(const NVM::FlashMemory::PhysicalPageAddress& plane_address);
		unsigned int MaxOngoingGcReqsPerPlane() const { return max_ongoing_gc_reqs_per_plane; }
		/* ZNS deferred physical erase.  FlashBlockManagerZNS submits its
		 * own erase transactions directly (zone reset has no page movement to
		 * plan, so it needs none of GCAndWLUnitBase's own candidate-selection
		 * machinery) but is not related to this class by inheritance, so `tsu`
		 * being `protected` above is otherwise unreachable from it. */
		TSUBase* GetTsu() const { return tsu; }
	protected:
		GC_Block_Selection_Policy_Type block_selection_policy;
		AddressMappingUnitBase* address_mapping_unit;
		FlashBlockManagerBase* block_manager;
		TSUBase* tsu;
		NVMPHYONFI* flash_controller;
		// Borrowed, never owned; the SSDDevice that holds it outlives this unit.
		DeviceStats& device_stats_;
		bool force_gc;
		double gc_threshold;//As the ratio of free pages to the total number of physical pages
		unsigned int block_pool_gc_threshold;
		static void handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction);
		bool isSafeGcWlCandidate(const PlaneBookKeepingType* pbke, const flash_block_ID_type gc_wl_candidate_block_id);//Checks if block_address is a safe candidate for gc execution, i.e., 1) it is not a write frontier, and 2) there is no ongoing program operation
		/* Whether a block may be CHOSEN as the victim of a static wear-levelling
		 * migration.  Composed from the mechanisms that already exist rather than from a
		 * new rule set: the block must hold no free page, must have no erase already in
		 * flight, and must pass isSafeGcWlCandidate.  Used as the predicate of
		 * FlashBlockManagerBase::GetColdestEligibleBlockId, so ineligible blocks are
		 * passed over while the plane is scanned instead of being selected and rejected.
		 *
		 * This is the SELECTION test.  It does not replace the commit-time checks in
		 * runStaticWearleveling, which are kept and re-run on the block this chooses. */
		bool isStaticWlVictimEligible(const PlaneBookKeepingType* pbke, const flash_block_ID_type candidate_block_id);
		bool checkStaticWlRequired(const NVM::FlashMemory::PhysicalPageAddress plane_address);
		void runStaticWearleveling(const NVM::FlashMemory::PhysicalPageAddress plane_address);

		/* M2.5 Checkpoint 4 (Stage 2).  The pSLC-pool counterpart of
		 * isSafeGcWlCandidate: true only for a PSLC-mode block that is none of
		 * this plane's PSLC_Data_wf frontiers, has no ongoing user program, and
		 * has no GC/WL (native OR fold-back -- Has_ongoing_gc_wl is the one
		 * shared flag) already running on it. The two predicates are therefore
		 * mutually exclusive by construction (isSafeGcWlCandidate already
		 * requires Mode != PSLC), which is what keeps native GC and fold-back
		 * victim selection structurally disjoint with no further check needed. */
		bool isSafeFoldbackCandidate(const PlaneBookKeepingType* pbke, const flash_block_ID_type candidate_block_id);
		bool use_copyback;
		bool dynamic_wearleveling_enabled;
		bool static_wearleveling_enabled;
		unsigned int static_wearleveling_threshold;

		//Used to implement: "Preemptible I/O Scheduling of Garbage Collection for Solid State Drives", TCAD 2013.
		bool preemptible_gc_enabled;
		double gc_hard_threshold;
		unsigned int block_pool_gc_hard_threshold;
		unsigned int max_ongoing_gc_reqs_per_plane;//This value has two important usages: 1) maximum number of concurrent gc operations per plane, and 2) the value that determines urgent GC execution when there is a shortage of flash blocks. If the block bool size drops below this value, all incomming user writes should be blocked

		//Following variabels are used based on the type of GC block selection policy
		unsigned int rga_set_size;//The number of random flash blocks that are radnomly selected 
		Utils::RandomGenerator random_generator;
		std::queue<BlockPoolSlotType*> block_usage_fifo;
		unsigned int random_pp_threshold;

		unsigned int channel_count;
		unsigned int chipsPerChannel;
		unsigned int die_no_per_chip;
		unsigned int plane_no_per_die;
		unsigned int block_no_per_plane;
		unsigned int pages_no_per_block;
		unsigned int sector_no_per_page;
	};
}

#endif // !GCANDWLUNITBASE_H
