/* RECOMP_FCI_GAME_LOG=1 (fci.ini key: game-log): mirror the game's own log and script errors to
 * stderr as "[FCI] game: <text>" lines. Default off.
 *
 * The hook point is the CRT vsprintf wrapper the engine routes every log message through
 * (Instincts sub_0029EBD0, Evolution sub_0039CBB5). It is also on the path that builds file
 * names and piece names, so the hook emits only messages that look like logs (fci_gamelog_is_log)
 * and rejects bare paths/names. The Lua script-error handler ("stack traceback:") calls the same
 * wrapper, so script errors are captured too.
 */
#ifndef FCI_GAME_LOG_H
#define FCI_GAME_LOG_H

#include <stdint.h>
#include <stddef.h>

/* Read the format string at guest address fmt_va and the variadic arguments starting at guest
 * address args_base, and format them into out (at most cap bytes, NUL-terminated). Returns the
 * number of bytes written (excluding the NUL), or -1 if the format string is missing/unreadable.
 * Bounded: the format string is read up to 511 chars and each %s up to 255, so a corrupt guest
 * pointer cannot run past its bounds. Portable (no Windows calls) so the tests compile it natively.
 */
int fci_gamelog_vformat(char *out, size_t cap, uint32_t fmt_va, uint32_t args_base);

/* 1 if msg is a game log line rather than a file path or piece name being built: it contains a
 * space. Paths (levels\M01\M01.fat) and names (piece01) do not. */
int fci_gamelog_is_log(const char *msg);

/* Read RECOMP_FCI_GAME_LOG once at start. 1/true/yes turns the mirror on. */
void fci_gamelog_init(void);

#endif
