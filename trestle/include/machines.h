// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/include/machines.h - the machine descriptions.
#ifndef TRESTLE_MACHINES_H
#define TRESTLE_MACHINES_H

#include "trestle.h"

// A machine description is the whole of "where this machine's hardware is and
// what it calls itself".  The device models, the platform and the tree builder
// are machine-independent: moving Trestle to another machine means writing
// another one of these, not another set of device models.
//
// trestle_machine_qemu_virt()
//     the bring-up target.  QEMU's virt machine under an AAVMF firmware is
//     where the port is developed and tested: it has the platform's *shape*
//     (a PL011 console, a PL031, a GICv3, a PL061) and none of the AVP's
//     paravirtual devices.
//
// trestle_machine_avp()
//     the Apple virtual platform (VMA2MACOSAP): the device windows the
//     reference device tree describes.  The devices behind them are Trestle's
//     to emulate; see docs/design.md.
//
// Both return a pointer to a static description that stays valid for the life
// of the program.  Note which fields a machine can and cannot know: the device
// windows, the SoC and the identity belong to the machine, while where the tree
// is placed, how much RAM the boot provided and where the panic log was
// reserved come from the *boot* (boot_args).  Those the caller -- Gatehouse --
// fills in on the returned description before calling trestle_main(), which is
// why it is writable.
trestle_machine *trestle_machine_qemu_virt(void);
trestle_machine *trestle_machine_avp(void);

// The planned bare-metal boards (docs/baremetal.md).  They describe the
// hardware the port is heading for, and the tests build their trees to keep
// the GICv2 and heterogeneous paths honest.  Their addresses are marked
// "planned" until the board is on the bench.
trestle_machine *trestle_machine_pi4(void);
trestle_machine *trestle_machine_pi5(void);
trestle_machine *trestle_machine_rk3588(void);

// The machine this build was configured for.  Gatehouse is built for one
// machine at a time (MACHINE=<id>), and this returns that machine's
// description; a build that has not chosen one defaults to the bring-up
// machine.  Trestle's tests compile every description and use the named
// functions above.
trestle_machine *trestle_machine_selected(void);

// Fill in the boot's memory facts.  Gatehouse reads the firmware memory map
// and passes the largest usable run; the /arm-io window is kept ending where
// RAM begins.  A boot with no firmware map leaves the description's defaults,
// which describe the machine the description was written for.
void trestle_machine_set_memory(trestle_machine *m, u64 base, u64 size);

// Fill in the boot's CPU count.  The published CPU nodes, the GIC
// redistributor region and the cpus= boot argument all follow from it, so the
// boot has to state it: it is the number of vCPUs the machine actually runs,
// and a tree claiming more or fewer makes AppleARMGICv3 panic or XNU wait for
// CPUs that never come online.
void trestle_machine_set_cpus(trestle_machine *m, u32 count);

#endif // TRESTLE_MACHINES_H
