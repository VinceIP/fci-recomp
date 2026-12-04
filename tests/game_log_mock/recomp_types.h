/* Minimal mock of the runtime's recomp_types.h for the game-log unit test.
 *
 * fci_game_log.c includes "recomp_types.h". The real recomp_types.h is a generated header full of
 * runtime externs; this mock provides only what fci_game_log.c uses: the MEM8, MEM32 and MEMD
 * macros (byte / uint32 / double read at a guest VA) and the g_esp register. g_xbox_mem_offset is
 * the mapping offset; the test driver defines the storage and points it at a guest buffer, so guest
 * VAs are offsets into it.
 */
#ifndef RECOMP_TYPES_H
#define RECOMP_TYPES_H

#include <stdint.h>
#include <stddef.h>

extern ptrdiff_t g_xbox_mem_offset;
extern uint32_t g_esp;

#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)
#define MEM8(addr) (*(volatile uint8_t *)XBOX_PTR(addr))
#define MEM32(addr) (*(volatile uint32_t *)XBOX_PTR(addr))
#define MEMD(addr) (*(volatile double *)XBOX_PTR(addr))

#endif
