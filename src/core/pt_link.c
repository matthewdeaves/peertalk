/*
 * pt_link.c - the life of a TCP stream or endpoint
 */

#include "pt_internal.h"
#include "clog.h"

#define TO(state) (1 << (state))
#define ALWAYS    (TO(PT_LINK_FREE) | TO(PT_LINK_BROKEN))   /* a reset */

/* The moves allowed from each state, besides a reset. */
static const unsigned char MOVES[] = {
    /* FREE      */ TO(PT_LINK_LISTENING) | TO(PT_LINK_DIALING) |
                    TO(PT_LINK_ACCEPTING) |
                    TO(PT_LINK_OPEN),   /* a socket handed over to close */
    /* LISTENING */ TO(PT_LINK_OPEN),
    /* DIALING   */ TO(PT_LINK_OPEN),
    /* ACCEPTING */ TO(PT_LINK_OPEN),
    /* OPEN      */ TO(PT_LINK_PARTING),
    /* PARTING   */ 0,
    /* BROKEN    */ 0
};
typedef char one_row_per_state[
    sizeof(MOVES) == PT_LINK_STATES ? 1 : -1];

void pt_link_to(PT_Link *link, int state)
{
    if (!((MOVES[link->state] | ALWAYS) & TO(state))) {
        CLOG_ERR("Bad link move %d to %d", (int)link->state, state);
    }
    /* the queue's memory is no longer read once the close is over */
    if (link->state == PT_LINK_PARTING) pt_parting_release(&link->parting);
    if (state != PT_LINK_DIALING && state != PT_LINK_ACCEPTING &&
        state != PT_LINK_OPEN) {
        link->owner = NULL;
    }
    link->state = (unsigned char)state;
}

static int first_in(const PT_LinkPool *pool, int state)
{
    int i;

    for (i = 0; i < pool->count; i++) {
        const PT_Link *link = pool->at(i);
        if (link && link->state == state) return i;
    }
    return -1;
}

int pt_link_take(const PT_LinkPool *pool)
{
    int i = first_in(pool, PT_LINK_FREE);

    if (i >= 0) return i;
    i = first_in(pool, PT_LINK_PARTING);
    if (i < 0) return -1;
    pool->abort(i);
    return first_in(pool, PT_LINK_FREE);
}

/* An older close is left to finish until a new one needs its place:
   dropping a dial does not. */
static void drop_parting(const PT_LinkPool *pool,
                         const PT_Peer_Internal *peer)
{
    int i;

    for (i = 0; i < pool->count; i++) {
        const PT_Link *link = pool->at(i);
        if (link && link->state == PT_LINK_PARTING &&
            link->parting.peer == peer) {
            pool->abort(i);
        }
    }
}

int pt_close_parts(const PT_Peer_Internal *peer, int link_healthy)
{
    return link_healthy && !peer->tx_failed;
}

void pt_link_close(const PT_LinkPool *pool, int i, PT_Peer_Internal *peer,
                   int healthy)
{
    PT_Link *link = pool->at(i);

    if (!pt_close_parts(peer, healthy && link->state == PT_LINK_OPEN)) {
        pool->abort(i);         /* a dial, or the link is already gone */
        return;
    }
    drop_parting(pool, peer);
    pt_parting_begin(&link->parting, peer);
    pt_link_to(link, PT_LINK_PARTING);
    pool->step(i);
}

void pt_link_service(const PT_LinkPool *pool, int i,
                     const PT_Context_Internal *ctx)
{
    if (pt_parting_over(&pool->at(i)->parting, ctx)) pool->abort(i);
    else pool->step(i);
}

int PT_IsClosing(const PT_Context *pub_ctx)
{
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)pub_ctx;
    const PT_LinkPool *pool;
    int i;

    if (!ctx) return 0;
    pool = ctx->platform_ops->links;
    if (!pool) return 0;
    for (i = 0; i < pool->count; i++) {
        const PT_Link *link = pool->at(i);

        /* a server's pool holds those of its other contexts too */
        if (link && link->state == PT_LINK_PARTING &&
            link->parting.peer >= ctx->peers &&
            link->parting.peer < ctx->peers + ctx->max_peers) return 1;
    }
    return 0;
}
