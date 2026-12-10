// A flash write constructor that takes an FDP placement identifier must store it.
//
// N-55.  `NVMTransactionFlashWR` has five constructors.  Four accept an
// `FDPPlacementIdentifierType`; the fifth deliberately does not and initialises the
// member to `Null()` in its member-initialiser list, so the author plainly treated
// "no supplied identity" as something to state rather than leave.  Of the four that
// do accept one, the overload taking a `PhysicalPageAddress` accepted the argument
// and never assigned it.
//
// The member was therefore left at the {INVALID_VALUE, INVALID_VALUE} its own
// default constructor supplies -- a WELL-DEFINED WRONG VALUE, not indeterminate
// memory.  That distinction is why no sanitizer could ever have found this, and why
// the compiler's standing `-Wunused-parameter` on that exact argument was the only
// signal the build gave.
//
// Nothing in production observed it.  The overload's three callers are the
// garbage-collection page moves, and `GCAndWLUnitBase` rebinds the field from the
// victim block when the GC read completes -- before the write is submitted, and
// before `AllocateNewPageForGc`, its only reader, can see it.  The hazard was for a
// future caller: pass a handle through this overload, watch it silently become
// INVALID_VALUE, and land on `validateFDPInfo`'s error -- the failure N-52 exists
// to prevent.
//
// WHAT THIS TEST PINS.  The postcondition of each constructor, stated once per
// overload so a regression names the overload that broke.  It also pins the part
// that must NOT change: the constructor honouring its argument does not weaken
// garbage collection's later rebinding, which is fundamental rather than a
// workaround -- a relocated page belongs to the handle of the block it was cleaned
// out of, and that is only knowable once the read has completed.
#include <iostream>
#include <string>

#include "NVMTransactionFlashWR.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER NVMTransactionFlashWR "
	"every_constructor_taking_a_placement_identifier_stores_it";

// Deliberately distinctive and valid: a host write may name handles 0..MAXPIDS_(9)
// in reclaim group 0, so {0, 4} is a real identity that cannot be confused with
// INVALID_VALUE (0xFFFF) or with a zero-initialised field.
const uint16_t kRgi = 0, kHandle = 4;

// A second, equally valid identity, standing in for the victim block's handle that
// garbage collection rebinds onto the transaction after its read completes.
const uint16_t kRebindRgi = 0, kRebindHandle = 7;

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "          " << detail << std::endl;
		}
		++failures;
	}
	return condition;
}

std::string show(const FDPPlacementIdentifierType& p)
{
	return "{" + std::to_string(p.reclaimGroupIdentifier) + "," + std::to_string(p.placementHandle) + "}";
}

bool carries(const NVMTransactionFlashWR* t, uint16_t rgi, uint16_t handle)
{
	return t->fdpPlacementIdentifier.reclaimGroupIdentifier == rgi
		&& t->fdpPlacementIdentifier.placementHandle == handle;
}

void expectStored(const std::string& label, NVMTransactionFlashWR* t)
{
	check(carries(t, kRgi, kHandle),
		label + ": stores the placement identifier it was given",
		"supplied {" + std::to_string(kRgi) + "," + std::to_string(kHandle) + "}, carries "
			+ show(t->fdpPlacementIdentifier)
			+ (t->fdpPlacementIdentifier.placementHandle == FDPPlacementIdentifierType::INVALID_VALUE
				? " -- the value its default constructor leaves, i.e. the argument was dropped" : ""));
	delete t;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	const FDPPlacementIdentifierType given(kRgi, kHandle);
	PhysicalPageAddress at(0, 0, 0, 0, 5, 7);

	// ---- the four overloads that accept a placement identifier -----------------

	// 1.  The PhysicalPageAddress overload -- N-55's subject, and the only one of
	//     the four that used to drop the argument.
	expectStored("address overload",
		new NVMTransactionFlashWR(Transaction_Source_Type::GC_WL, /*stream*/ 0, /*bytes*/ 4096,
			/*lpa*/ 11, /*ppa*/ 22, at, /*user_io_request*/ nullptr, given,
			/*content*/ 0, /*related_read*/ nullptr, /*sectors*/ 0, /*timestamp*/ 0));

	// 2.  Same shape without an address.
	expectStored("ppa overload",
		new NVMTransactionFlashWR(Transaction_Source_Type::GC_WL, 0, 4096,
			/*lpa*/ 11, /*ppa*/ 22, /*user_io_request*/ nullptr, given,
			/*content*/ 0, /*related_read*/ nullptr, /*sectors*/ 0, /*timestamp*/ 0));

	// 3.  The priority-class overload with no related read.
	expectStored("priority overload",
		new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, 0, 4096,
			/*lpa*/ 11, /*user_io_request*/ nullptr,
			IOFlowPriorityClass::Priority::UNDEFINED, given,
			/*content*/ 0, /*sectors*/ 0, /*timestamp*/ 0));

	// 4.  The priority-class overload that also takes a related read.
	expectStored("priority + related-read overload",
		new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, 0, 4096,
			/*lpa*/ 11, /*user_io_request*/ nullptr,
			IOFlowPriorityClass::Priority::UNDEFINED, given,
			/*content*/ 0, /*related_read*/ nullptr, /*sectors*/ 0, /*timestamp*/ 0));

	// ---- the one that accepts no placement identity ----------------------------
	// It initialises the member to Null() on purpose, so the documented semantics
	// are INVALID_VALUE in both fields -- not an accident, and not something a
	// caller should read as a handle.
	{
		NVMTransactionFlashWR* t = new NVMTransactionFlashWR(
			Transaction_Source_Type::USERIO, 0, 4096, /*lpa*/ 11,
			/*user_io_request*/ nullptr, /*content*/ 0, /*sectors*/ 0, /*timestamp*/ 0);
		check(carries(t, FDPPlacementIdentifierType::INVALID_VALUE,
				FDPPlacementIdentifierType::INVALID_VALUE),
			"no-identity overload: carries Null(), the documented absence of a placement identity",
			"carries " + show(t->fdpPlacementIdentifier));
		delete t;
	}

	// ---- garbage collection's rebinding must still win -------------------------
	// This is the half that must NOT change.  A GC page move constructs the write
	// through the address overload with the victim block's identity as known at
	// selection time, and GCAndWLUnitBase overwrites it from the block again when
	// the read completes, immediately before AllocateNewPageForGc reads it.  The
	// constructor now honouring its argument must not make that rebinding a no-op
	// or let the construction-time value survive it.
	{
		NVMTransactionFlashWR* gc_write = new NVMTransactionFlashWR(
			Transaction_Source_Type::GC_WL, 0, 4096, NO_LPA, NO_PPA, at,
			nullptr, given, 0, nullptr, 0, 0);

		check(carries(gc_write, kRgi, kHandle),
			"GC rebinding: the write starts out carrying the identity it was constructed with",
			"carries " + show(gc_write->fdpPlacementIdentifier));

		// Exactly what GCAndWLUnitBase does at read completion, field by field.
		gc_write->fdpPlacementIdentifier.reclaimGroupIdentifier = kRebindRgi;
		gc_write->fdpPlacementIdentifier.placementHandle = kRebindHandle;

		check(carries(gc_write, kRebindRgi, kRebindHandle),
			"GC rebinding: the identity read back from the victim block replaces it, so the "
			"value a later allocation observes is the rebound one, not the constructed one",
			"carries " + show(gc_write->fdpPlacementIdentifier) + ", expected {"
				+ std::to_string(kRebindRgi) + "," + std::to_string(kRebindHandle) + "}");
		check(gc_write->fdpPlacementIdentifier.placementHandle != kHandle,
			"GC rebinding: the construction-time handle does not survive the rebind");

		delete gc_write;
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
