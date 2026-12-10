// Focused compile-only test: polymorphic destruction safety.
//
// MQSim destroys many of its components through a pointer to a base class.
// Doing so when the static type's destructor is not virtual has undefined
// behaviour, and in practice the derived destructor does not run, so the
// resources that derived type owns are never released.
//
// Every assertion below names a base or derived class that is, somewhere in
// the simulator, deleted through a base-class pointer.  A full-system
// simulation run cannot observe this property, which is why it is checked
// here at compile time instead.
//
// Deliberately NOT asserted: the NVMTransaction / NVMTransactionFlash /
// NVMTransactionFlashRD / NVMTransactionFlashWR / NVMTransactionFlashER
// hierarchy.  Those types are also deleted through base-class pointers but
// still have no virtual destructor, so asserting on them here would report a
// known, separately tracked gap as a test failure on every run.

#include <type_traits>

#include "SimObject.h"
#include "ParameterSetBase.h"
#include "StorageSubsystem.h"
#include "NVMFirmware.h"
#include "GCAndWLUnitBase.h"
#include "NVMChannelBase.h"
#include "FTL.h"
#include "SSDDevice.h"
#include "NVMPHYBase.h"
#include "NVMPHYONFI.h"
#include "FlashChip.h"
#include "NVMChip.h"
#include "ONFIChannelBase.h"
#include "IOFlowBase.h"
#include "DPUDevice.h"

#define REQUIRE_VIRTUAL_DESTRUCTOR(T)                                          \
	static_assert(std::has_virtual_destructor<T>::value,                       \
	              #T " is destroyed through a base-class pointer and must "    \
	                 "therefore have a virtual destructor")

// Base classes that own the polymorphic destruction contract.
REQUIRE_VIRTUAL_DESTRUCTOR(MQSimEngine::SimObject);
REQUIRE_VIRTUAL_DESTRUCTOR(ParameterSetBase);
REQUIRE_VIRTUAL_DESTRUCTOR(StorageSubsystem);
REQUIRE_VIRTUAL_DESTRUCTOR(SSD_Components::NVMFirmware);
REQUIRE_VIRTUAL_DESTRUCTOR(SSD_Components::GCAndWLUnitBase);
REQUIRE_VIRTUAL_DESTRUCTOR(SSD_Components::NVMChannelBase);

// Derived classes that own resources and are destroyed through those bases.
REQUIRE_VIRTUAL_DESTRUCTOR(SSDDevice);
REQUIRE_VIRTUAL_DESTRUCTOR(SSD_Components::FTL);
REQUIRE_VIRTUAL_DESTRUCTOR(SSD_Components::NVMPHYBase);
REQUIRE_VIRTUAL_DESTRUCTOR(SSD_Components::NVMPHYONFI);
REQUIRE_VIRTUAL_DESTRUCTOR(SSD_Components::ONFIChannelBase);
REQUIRE_VIRTUAL_DESTRUCTOR(NVM::NVMChip);
REQUIRE_VIRTUAL_DESTRUCTOR(NVM::FlashMemory::FlashChip);
REQUIRE_VIRTUAL_DESTRUCTOR(Host_Components::IOFlowBase);
REQUIRE_VIRTUAL_DESTRUCTOR(SplitFTLComponents::DPUDevice);
