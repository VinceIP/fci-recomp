/* Evolution's map editor at Predator's object limits. The editor keeps placed vehicles, ladders, zipline
 * anchors and mounted weapons in vectors with fixed limits; Predator's editor allows more (its ige.pe
 * compares the same vectors with 12, 32, 16 and 12), and its shipped maps use them: Fishing Village has 12
 * vehicles and 16 anchors. Over Evolution's limit the push drops the object, and a zipline whose anchor was
 * dropped is a null pointer when the map loads (0007B6C6). Gates raise the pushes and the place tool's
 * checks to Predator's limits. */
#include <stdint.h>

#include "recomp_types.h"

__attribute__((weak)) void
sub_003E3170(void); /* the vectors' push_back: ecx vector, a pointer to the value */
__attribute__((weak)) void sub_00076420(void); /* the ladder push's test of its argument (cdecl) */

enum { VEHICLES, LADDERS, ZIPLINES, MOUNTED };
static const struct {
    uint32_t vector; /* the std::vector: begin at +4, end at +8 */
    uint32_t original, limit;
} lists[] = {
        [VEHICLES] = {0x676610u, 8, 12},
        [LADDERS] = {0x676640u, 16, 32},
        [ZIPLINES] = {0x676650u, 8, 16},
        [MOUNTED] = {0x676680u, 6, 12},
};

static uint32_t count(int l)
{
    const uint32_t begin = MEM32(lists[l].vector + 4);
    return begin ? (MEM32(lists[l].vector + 8) - begin) >> 2 : 0;
}

/* push(value): the body pushes below the original limit; from there up to Predator's this does the same
 * push_back (ecx the vector, the argument's address) and the ret. `back` is the body's return point. */
static int push(int l, uint32_t back)
{
    const uint32_t n = count(l), sp = g_esp;
    if (n < lists[l].original || n >= lists[l].limit || !sub_003E3170)
        return 0;
    g_esp = sp - 8;
    MEM32(g_esp + 4) = sp + 4;
    MEM32(g_esp) = back;
    g_ecx = lists[l].vector;
    sub_003E3170(); /* ret 4 */
    g_esp = sp + 4; /* ret: the caller pops the argument */
    return 1;
}

/* the place tool's checks, plain ret: 1 when there is room (room) or when the list is full (full) */
static int room(int l)
{
    g_eax = count(l) < lists[l].limit;
    g_esp += 4;
    return 1;
}
static int full(int l)
{
    g_eax = count(l) >= lists[l].limit;
    g_esp += 4;
    return 1;
}

int fci_gate_0007B310(void) { return push(VEHICLES, 0x0007B338u); }
int fci_gate_0007B370(void) { return push(ZIPLINES, 0x0007B398u); }

/* the ladder push tests its argument first (sub_00076420, cdecl) and pushes only when that answers non-zero */
int fci_gate_0007B3E0(void)
{
    const uint32_t n = count(LADDERS), sp = g_esp;
    if (n < lists[LADDERS].original || n >= lists[LADDERS].limit || !sub_00076420)
        return 0;
    g_esp = sp - 8;
    MEM32(g_esp + 4) = MEM32(sp + 4);
    MEM32(g_esp) = 0x0007B3EAu;
    sub_00076420(); /* plain ret; the caller pops */
    g_esp = sp;
    if (!(g_eax & 0xFF)) {
        g_esp = sp + 4;
        return 1;
    }
    return push(LADDERS, 0x0007B419u);
}

int fci_gate_00076EA0(void) { return room(VEHICLES); }
int fci_gate_000644F0(void) { return full(LADDERS); }
int fci_gate_00064EF0(void) { return full(ZIPLINES); }
int fci_gate_00076F90(void) { return room(MOUNTED); }
