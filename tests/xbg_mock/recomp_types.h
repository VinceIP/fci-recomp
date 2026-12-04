/* Minimal mock of the runtime's recomp_types.h for the xbg-compat unit test.
 *
 * fci_xbg_compat.c includes "recomp_types.h". The real recomp_types.h is a generated header full
 * of runtime externs; this mock provides only what fci_xbg_compat.c uses: the MEM32 macro (a
 * uint32 read/write at a guest VA) and the g_esp register. g_xbox_mem_offset is the mapping
 * offset; the test driver defines the storage and points it at a guest buffer, so guest VAs are
 * offsets into it.
 */
#ifndef RECOMP_TYPES_H
#define RECOMP_TYPES_H

#include <stdint.h>
#include <stddef.h>

extern ptrdiff_t g_xbox_mem_offset;
extern uint32_t g_esp;

#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)
#define MEM32(addr) (*(volatile uint32_t *)XBOX_PTR(addr))

#endif
