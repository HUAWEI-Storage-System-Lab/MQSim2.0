// Focused compile-only test: an SSD device has no process-wide self-pointer.
//
// THE DEFECT (N-09, alias queued defect 14).  `SSDDevice` carried
//
//     static SSDDevice* my_instance;//Used in static functions
//
// assigned in the constructor (`SSDDevice.cpp:14`), nulled in the destructor
// (`:62`), defined at `:9`, and read by nothing anywhere in the tree.  The
// comment was false as well: `SSDDevice` declares no static member function, so
// there were no static functions for it to serve.
//
// It is the last survivor of the `_my_instance` pattern that `3c9680f` removed
// from the other five classes, and `ownership_review.md` records it as the one
// remaining singleton remnant.  Being dead is what made it harmless, not being
// correct: an enclosure builds `SSD_Device_Count` backend devices
// (`StorageSubsystemBuilder.cpp:774-776`), so in a shipped JBOF/SplitFTL
// configuration the pointer names only the last device constructed, and the
// first device destroyed nulls it while every other backend is still alive.
// Measured on the parent revision with two live devices: after constructing A
// then B it held B, and after destroying A it held null -- at no point after the
// second construction did it name a device a caller could have wanted.
//
// WHAT IS ASSERTED.  That the member is gone, and therefore that device identity
// is per instance with no process-wide alias.  A private member cannot be named
// by an ordinary detector -- access checking is part of substitution, so the
// detector would answer "absent" for "inaccessible" and would pass against the
// parent -- so this translation unit is compiled with -fno-access-control, which
// is what makes the question "does it exist" rather than "may I touch it".
//
// The remaining assertions are preservation: removing a dead static must not
// change anything about the type.  `SSDDevice` must still be a concrete,
// destructible, polymorphically destroyed `StorageSubsystem`.

#include <type_traits>

#include "SSDDevice.h"
#include "StorageSubsystem.h"

namespace
{
	// Detects a static data member named my_instance.  Access checking happens
	// during substitution, so this answers honestly only in a translation unit
	// compiled with -fno-access-control; see EXTRA_test_n09_no_device_singleton.
	template <typename T, typename = void>
	struct HasDeviceSingleton : std::false_type {};

	template <typename T>
	struct HasDeviceSingleton<T, decltype((void)&T::my_instance)> : std::true_type {};

	static_assert(!HasDeviceSingleton<SSDDevice>::value,
	              "SSDDevice must not keep a process-wide pointer to an instance of itself: "
	              "device identity is per instance, nothing reads such a pointer, and with "
	              "several devices built it names the last one constructed until the first one "
	              "destroyed nulls it");

	// Preservation: the type's own contract is untouched by the removal.
	static_assert(std::is_base_of<StorageSubsystem, SSDDevice>::value,
	              "SSDDevice is still a StorageSubsystem");
	static_assert(!std::is_abstract<SSDDevice>::value,
	              "SSDDevice is still concrete");
	static_assert(std::is_destructible<SSDDevice>::value,
	              "SSDDevice is still destructible");
	static_assert(std::has_virtual_destructor<SSDDevice>::value,
	              "SSDDevice is still destroyed through its base, so its destructor stays virtual");
}
