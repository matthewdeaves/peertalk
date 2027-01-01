/* The code of docs/details.md, given what a 68k or a PPC machine puts on the
   wire: the same three bytes. */
#include <stdio.h>
#include <string.h>

#include <peertalk.h>

static int g_moves;
static unsigned char g_moved[3];

static int player_of(PT_Peer *peer)
{
    (void)peer;
    return 5;
}

static void move_player(int i, const unsigned char *pos)
{
    if (i == 5) {
        g_moves++;
        memcpy(g_moved, pos, sizeof(g_moved));
    }
}

#include "guide_code.h"

int main(void)
{
    static const unsigned char first[] = { 1, 10, 20 };
    static const unsigned char newest[] = { 2, 11, 21 };
    static const unsigned char longer[] = { 3, 12, 22, 0 };

    on_pos(NULL, 1, first, sizeof(first), NULL);
    on_pos(NULL, 1, newest, sizeof(newest), NULL);
    on_pos(NULL, 1, longer, sizeof(longer), NULL);  /* not a position */
    move_players(NULL);
    move_players(NULL);                             /* nothing new */
    if (g_moves != 1 || memcmp(g_moved, newest, sizeof(newest)) != 0) {
        printf("FAIL: %d moves\n", g_moves);
        return 1;
    }
    return 0;
}
