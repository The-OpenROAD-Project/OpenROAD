// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

// VTune's hotspots collector instruments the executable's _init() and aborts
// when there is none. The hermetic LLVM toolchain links without the crti.o
// that normally provides it, so define an empty one. The linker finds it by
// name and records it as the ELF DT_INIT entry.
// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-use-internal-linkage)
extern "C" void _init()
{
}
