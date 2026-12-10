#ifndef DPUPLACEMENTPOLICY_H
#define DPUPLACEMENTPOLICY_H

#include <string>

#include "../ssd/SSD_Defs.h"
#include "../ssd/UserRequest.h"
#include "../ssd/FDPPlacementIdentifierType.h"

namespace SplitFTLComponents
{
	/* Where one system logical page belongs.
	 *
	 * This is the ONLY thing a placement policy decides.  Everything else about a
	 * host request -- cutting it at page boundaries, preserving the offset and
	 * length inside a page, building the backend children, dispatching them
	 * concurrently, tracking their lifetime, joining their completions into one
	 * host completion, validating the aggregate namespace -- belongs to
	 * DpuRequestEngine and is shared by every policy.
	 *
	 * The interface is deliberately small, and deliberately carries only what is
	 * naturally available at the DPU: which system page, what operation, where in
	 * the page and how far, whose stream, and any placement hint the host request
	 * already carried.  It carries no KV prefix, no object identity, no lifetime
	 * class and no reuse score.  Those belong to future policy extensions and are
	 * not modelled here.
	 */
	struct DpuPlacementRequest
	{
		LHA_type System_lpa = 0;
		SSD_Components::UserRequestType Operation = SSD_Components::UserRequestType::READ;
		unsigned int Offset_in_page = 0;   // logical blocks into the page
		unsigned int Length = 0;           // logical blocks, always >= 1
		stream_id_type Stream_id = 0;
		FDPPlacementIdentifierType Placement_hint;
	};

	struct DpuPlacementDecision
	{
		unsigned int Backend_ssd_id = 0;
		LHA_type Backend_lpa = 0;          // a PAGE index on that backend, not a block address
	};

	class DpuPlacementPolicy
	{
	public:
		virtual ~DpuPlacementPolicy() = default;

		/* Must return both the backend and the backend-local PAGE.  The engine
		 * converts that page into a block address by adding the offset within the
		 * page, so a policy never has to think about partial pages.
		 *
		 * A policy must not submit a backend command, must not complete a host
		 * request, and must not own any queue state.  The engine validates what it
		 * returns before acting on it. */
		virtual DpuPlacementDecision Resolve(const DpuPlacementRequest& request) = 0;

		/* Called once per fragment, after that fragment's backend command has
		 * completed.  A stateless policy ignores it.
		 *
		 * MODELLING BOUNDARY, stated because it is easy to over-build: a stateful
		 * policy may update its state here, and each page becomes visible to that
		 * state after its own completion.  There are no transactional updates, no
		 * locks, no rollback, no generations, no atomic multi-page commit and no
		 * crash-consistency protocol -- this is a simulator, and normal event
		 * ordering resolves concurrency.  The parent host request still completes
		 * only after every fragment completes, which is the engine's job, not the
		 * policy's. */
		virtual void OnComplete(const DpuPlacementRequest& request,
			const DpuPlacementDecision& decision)
		{
			(void)request;
			(void)decision;
		}

		/* NON-TIMED placement during preconditioning.
		 *
		 * Deliberately a separate entry point from Resolve.  Preconditioning is
		 * initialization: it must not be expressed as resolve -> timed backend I/O
		 * -> on_complete, because that would advance simulated time and produce host
		 * completions for state that simply exists before the workload starts.
		 *
		 * A policy that keeps mapping state establishes it HERE, in the same call
		 * that names the destination, so its state and the backend's agree from the
		 * first host request onwards.  A stateless policy -- both shipped policies
		 * today -- just answers the question, and the default below does exactly
		 * that by deferring to Resolve. */
		virtual DpuPlacementDecision Precondition(const DpuPlacementRequest& request)
		{
			return Resolve(request);
		}

		virtual std::string Name() const = 0;
	};
}

#endif // !DPUPLACEMENTPOLICY_H
