// Focused compile-only test: a physical address copies as a plain value.
//
// THE DEFECT (N-13).  `PhysicalPageAddress` provided a hand-written copy
// constructor -- six member assignments in a body -- and no copy-assignment
// operator, so assignment used the compiler's implicit one.  C++11 deprecates
// that pairing, and the project's own `-Wall -Wextra -Wpedantic` build emits it:
//
//     PhysicalPageAddress.h:39:4: warning: definition of implicit copy
//     assignment operator for 'PhysicalPageAddress' is deprecated because it
//     has a user-provided copy constructor
//     [-Wdeprecated-copy-with-user-provided-copy]
//
// It is not a warning about today's values.  The two operations agreed: the
// hand-written constructor copied all six coordinates, and the base
// `NVMMemoryAddress` is empty, so the base subobject the constructor silently
// left out of its initialiser list carried nothing to lose.  The hazard is that
// they are two separate specifications of one operation.  Add a seventh
// coordinate and the implicit assignment grows to copy it while the hand-written
// constructor does not, and the divergence is silent -- on a type that live
// production code assigns by value to a transaction's physical address
// (`FlashBlockManagerMultiStream.cpp:121`, `FlashBlockManagerFDP.cpp:138`,
// `FlashBlockManagerZNS.cpp:155`).
//
// WHAT IS ASSERTED.  Not "a copy-assignment operator is declared" -- that would
// pin the syntax of the repair and would be satisfied by a second hand-written
// body, which is the defect again.  What is asserted is the property that only a
// compiler-generated pair can have: the type is TRIVIALLY copyable, and both
// copy operations are trivial.  A hand-written copy constructor destroys
// triviality, so this cannot pass while either operation is written out by hand,
// and it cannot pass while the two are specified separately.
//
// The remaining assertions are preservation: the type stays copyable, stays a
// standard-layout `NVMMemoryAddress`, and stays trivially destructible.  They
// are traits rather than a value round trip because the class's constructors are
// not constexpr, so no instance of it can be built during constant evaluation;
// the values themselves are covered by the whole-program evidence recorded with
// the repair, where `./MQSim` is byte-identical across it.

#include <type_traits>

#include "PhysicalPageAddress.h"
#include "NVMMemoryAddress.h"

namespace
{
	using NVM::FlashMemory::PhysicalPageAddress;

	// -- the property the repair establishes ------------------------------

	static_assert(std::is_trivially_copyable<PhysicalPageAddress>::value,
	              "PhysicalPageAddress is six coordinates and nothing else, so copying it must "
	              "be the memberwise copy the compiler generates, not a hand-written body that "
	              "a later coordinate can be forgotten from");

	static_assert(std::is_trivially_copy_constructible<PhysicalPageAddress>::value,
	              "copy-constructing a physical address must be the generated memberwise copy");

	static_assert(std::is_trivially_copy_assignable<PhysicalPageAddress>::value,
	              "copy-assigning a physical address must be the generated memberwise copy, so "
	              "that it cannot drift from copy construction");

	// -- preservation ------------------------------------------------------

	static_assert(std::is_copy_constructible<PhysicalPageAddress>::value,
	              "a physical address is still copy-constructible");
	static_assert(std::is_copy_assignable<PhysicalPageAddress>::value,
	              "a physical address is still copy-assignable, which the block managers rely on "
	              "when they publish an allocation into a transaction");
	static_assert(std::is_base_of<NVM::NVMMemoryAddress, PhysicalPageAddress>::value,
	              "a physical address is still an NVMMemoryAddress");
	static_assert(std::is_standard_layout<PhysicalPageAddress>::value,
	              "a physical address is still standard layout");
	static_assert(std::is_destructible<PhysicalPageAddress>::value
	              && std::is_trivially_destructible<PhysicalPageAddress>::value,
	              "a physical address still owns nothing, so its destructor stays trivial");
}
