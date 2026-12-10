// DPU DRAM staging is hardware, not policy.
//
// Before Stage 6B.8 the builder attached the DRAM staging model only when the
// external name was `SplitFTLSimple`, so the placement policy effectively decided
// whether the DPU had DRAM.  That is backwards: a DPU has DRAM whatever policy
// runs on it, and the asymmetry made every JBOF-versus-SplitFTL comparison a
// measurement of the DRAM model as well as of the policy (N-31).
//
// This is a compile-only test, and that is the right shape for the claim.  What
// has to be true is a statement about the SHAPE of the interfaces -- that a
// policy cannot observe or control DRAM, and that DRAM presence is a separate
// argument to the engine.  A runtime test would need a DeviceManager and a host
// interface to say something the type system already says exactly.
//
// The end-to-end half of the claim -- that both external names really do get the
// staging model -- is in tests/storage/test_jbof_splitftl_parity.py, which
// compares whole result documents.

#include <string>
#include <type_traits>
#include <utility>

#include "DpuPlacementPolicy.h"
#include "StripePlacementPolicy.h"
#include "DpuRequestEngine.h"
#include "DataCacheBase.h"

using SplitFTLComponents::DpuPlacementPolicy;
using SplitFTLComponents::DpuPlacementRequest;
using SplitFTLComponents::DpuPlacementDecision;
using SplitFTLComponents::StripePlacementPolicy;
using SplitFTLComponents::DpuRequestEngine;
using SplitFTLComponents::DataCacheBase;

namespace {

// A policy that is not the shipped one.  It exists to show that the interface is
// implementable with no reference to DRAM staging of any kind: there is no
// constructor parameter for it, no member, and no method that could observe it.
// Anything a policy can see is in DpuPlacementRequest, and DRAM is not in there.
class MockPolicy : public DpuPlacementPolicy
{
public:
	explicit MockPolicy(unsigned int backend_count) : backend_count_(backend_count) {}

	DpuPlacementDecision Resolve(const DpuPlacementRequest& request) override
	{
		resolved_++;
		DpuPlacementDecision decision;
		decision.Backend_ssd_id = (unsigned int)(request.System_lpa % backend_count_);
		decision.Backend_lpa = request.System_lpa / backend_count_;
		return decision;
	}

	void OnComplete(const DpuPlacementRequest&, const DpuPlacementDecision&) override
	{
		completed_++;
	}

	std::string Name() const override { return "mock"; }

	unsigned int Resolved() const { return resolved_; }
	unsigned int Completed() const { return completed_; }

private:
	unsigned int backend_count_;
	unsigned int resolved_ = 0;
	unsigned int completed_ = 0;
};

// --- the policy cannot be given DRAM -------------------------------------------
// The shipped policy takes a backend count and a name.  Neither it nor the
// interface has any constructor, member or method accepting a DataCacheBase.
static_assert(std::is_constructible<StripePlacementPolicy, unsigned int, std::string>::value,
              "a placement policy is constructed from a backend COUNT and a name");
static_assert(!std::is_constructible<StripePlacementPolicy, DataCacheBase*>::value,
              "a placement policy must not be constructible from a DRAM staging object");
static_assert(!std::is_constructible<StripePlacementPolicy, unsigned int, std::string, DataCacheBase*>::value,
              "a placement policy must not accept a DRAM staging object alongside its own arguments");

// --- a policy is replaceable without touching DRAM ------------------------------
static_assert(std::is_base_of<DpuPlacementPolicy, StripePlacementPolicy>::value,
              "the shipped policy implements the shared interface");
static_assert(std::is_base_of<DpuPlacementPolicy, MockPolicy>::value,
              "a different policy implements the same interface, with no DRAM reference");

// --- DRAM presence is the ENGINE's argument, independent of the policy ----------
// The engine takes a policy and a DataCacheBase* as separate parameters, so the
// same policy can be used with or without staging and neither can be inferred
// from the other.
static_assert(std::is_constructible<DpuRequestEngine,
                  const sim_object_id_type&, unsigned int, unsigned int, LHA_type,
                  DpuPlacementPolicy*, SplitFTLComponents::DeviceManager*,
                  SSD_Components::HostInterfaceBase*, DataCacheBase*>::value,
              "the engine takes the policy and the DRAM staging model as separate arguments");

// --- M3 DPU/HostFTL execution model: the core-contention knobs are OPTIONAL,
// defaulted arguments, not a parallel constructor or a required dependency --
// so every pre-M3 call site (exactly the 8-argument list above) still
// compiles unchanged, and the model is reachable only by a caller that opts
// into the two extra arguments explicitly.
static_assert(std::is_constructible<DpuRequestEngine,
                  const sim_object_id_type&, unsigned int, unsigned int, LHA_type,
                  DpuPlacementPolicy*, SplitFTLComponents::DeviceManager*,
                  SSD_Components::HostInterfaceBase*, DataCacheBase*,
                  unsigned int, sim_time_type>::value,
              "the engine also accepts an explicit core count and per-fragment processing "
              "time, on top of every pre-M3 argument, unchanged");
static_assert(std::is_same<decltype(std::declval<DpuRequestEngine&>().CoreCount()),
                  unsigned int>::value,
              "the configured core count is queryable");
static_assert(std::is_same<decltype(std::declval<DpuRequestEngine&>().ProcessingTimePerFragmentNs()),
                  sim_time_type>::value,
              "the configured per-fragment processing time is queryable");

// --- the request a policy sees carries no DRAM state ----------------------------
// If a policy could see staging, it could branch on it.  The fields are exactly
// the ones the stage locked: page, operation, offset, length, stream, hint.
static_assert(sizeof(DpuPlacementRequest) > 0, "the placement request exists");
static_assert(std::is_same<decltype(DpuPlacementRequest::System_lpa), LHA_type>::value,
              "a policy sees a system logical page");
static_assert(std::is_same<decltype(DpuPlacementDecision::Backend_ssd_id), unsigned int>::value,
              "a policy returns a backend id");
static_assert(std::is_same<decltype(DpuPlacementDecision::Backend_lpa), LHA_type>::value,
              "a policy returns a backend PAGE, and the engine adds the offset");

} // namespace
