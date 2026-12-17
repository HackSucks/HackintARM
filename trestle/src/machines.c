// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/src/machines.c - the machine descriptions (see include/machines.h).
//
// The machine data itself -- the device windows, the identity, the memory map,
// the GIC geometry and the timer -- is generated from
// machines/<id>/machine.toml by machines/gen_trestle.py into
// build/machines_gen.inc, which is compiled in at the bottom of this file.  The
// same file drives gatehouse/dt/build_adt.py, so the two trees cannot drift.
//
// What stays here is what every machine shares: the boot-entropy stand-in and
// the two setters the boot uses to make the description agree with the machine
// it actually found.
#include "machines.h"

// ---------------------------------------------------------------------------
// Boot entropy.
//
// PE_get_random_seed() (pexpert/gen/pe_gen.c) panics when /chosen
// "random-seed" is absent, empty or all zero, and its consumer (prng_random.c)
// needs the full 256 bytes.  This is a deterministic generator so that a
// bring-up run is reproducible; a machine port with real entropy -- on Apple
// Silicon iBoot takes it from the SEP -- supplies its own.
// ---------------------------------------------------------------------------
static u8  g_seed[256];
static int g_seed_ready;

static void machine_seed(u8 *out, usize size)
{
    u64 state = 0x5EED123456789ABCull;

    for (usize i = 0; i < size; i++) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        out[i] = (u8)(state >> 33);
    }
}

static void machine_seed_once(void)
{
    if (!g_seed_ready) {
        machine_seed(g_seed, sizeof(g_seed));
        g_seed_ready = 1;
    }
}

// The boot knows what memory the machine actually has; the description only
// knows what the machine usually has.  Keep the two coherent: DRAM is what
// boot_args says, and the /arm-io device window runs from the SoC base to the
// start of RAM (the tree's ranges property), so a machine that puts RAM
// somewhere else still resolves its device addresses.
void trestle_machine_set_memory(trestle_machine *m, u64 base, u64 size)
{
    if (m == 0 || size == 0)
        return;
    m->ram_base = base;
    m->ram_size = size;
    if (base > m->soc_base)
        m->soc_size = base - m->soc_base;
}

// The redistributor is a run of 128 KiB frames, one per CPU (AppleARMGICv3
// refuses a region that is not a multiple of 128K), so the count and the
// region move together.  A GICv2 machine has no redistributor; its CPU
// interface is one banked region and does not scale with the count.
void trestle_machine_set_cpus(trestle_machine *m, u32 count)
{
    if (m == 0 || count == 0)
        return;
    m->cpu_count = count;
    if (m->gic_version >= 3)
        m->gic_redist_size = (u64)count * 0x20000ull;
}

// The generated descriptions: g_<id>_windows[], g_<id>_identity,
// g_<id>_clusters[] and trestle_machine_<id>() for the machine this build is
// for, plus trestle_machine_selected().  The model tests compile the same file
// with MACHINES_INC pointing at the --all output, so they can build and compare
// every description.
#ifndef MACHINES_INC
#define MACHINES_INC "machines_gen.inc"
#endif
#include MACHINES_INC