/*
 * test_lifecycle.c -- PeerTalk lifecycle test app
 *
 * Proves: Discovery, connection, disconnect reasons, reconnection (US1+US4)
 *
 * Both sides auto-connect on discovery. After connecting, wait 5s,
 * disconnect. After first disconnect, reconnect: a machine is reported found
 * only once, so the program dials again by itself, once a second.
 * After 2nd disconnect, done.
 *
 * PASS criteria: connect_count >= 2, disconnect_count >= 2, then the other
 * peer reported lost, and no failed check.
 */

#include "test_common.h"

static const char *test_state_str(PT_PeerState state)
{
    switch (state) {
        case PT_PEER_DISCOVERED:  return "DISCOVERED";
        case PT_PEER_CONNECTED:   return "CONNECTED";
        case PT_PEER_DISCONNECTED: return "DISCONNECTED";
        default: return "UNKNOWN";
    }
}

static PT_Context *g_ctx;
static int g_connect_count = 0;
static int g_disconnect_count = 0;
static unsigned long g_connect_time = 0;
static int g_stop_phase_done = 0;
static unsigned long g_stop_phase_start = 0;
static unsigned long g_redial_time = 0;
static int g_peers_lost = 0;
static int g_waiting_peer_lost = 0;
static unsigned long g_peer_lost_wait_start = 0;

static int has_dot(const char *s)
{
    while (*s) { if (*s == '.') return 1; s++; }
    return 0;
}

static void connect_to(PT_Peer *peer)
{
    if (test_should_connect(peer)) {
        TEST_LOG("  -> Connecting to %s...", PT_GetPeerName(peer));
        if (PT_Connect(g_ctx, peer) != PT_OK) TEST_LOG("  -> not now");
    }
}

static void on_discovered(PT_Peer *peer, void *data)
{
    const char *addr = PT_GetPeerAddress(peer);
    (void)data;
    TEST_LOG("[DISCOVERED] %s@%s", PT_GetPeerName(peer), addr);

    if (!addr[0] || !has_dot(addr)) {
        TEST_FAIL("PT_GetPeerAddress empty or invalid for discovered peer");
    }

    connect_to(peer);
}

/* After the break and the new name, until the second link stands. */
static void redial(void)
{
    PT_Peer *peer = PT_GetPeer(g_ctx, 0);
    unsigned long now = test_time_sec();

    if (!g_stop_phase_done || g_connect_count != 1 || now == g_redial_time)
        return;
    g_redial_time = now;
    if (peer) connect_to(peer);
}

static void on_peer_lost(PT_Peer *peer, void *data)
{
    (void)data;
    g_peers_lost++;
    TEST_LOG("[PEER LOST] %s (count=%d)", PT_GetPeerName(peer), g_peers_lost);
}

static void on_connected(PT_Peer *peer, void *data)
{
    const char *addr = PT_GetPeerAddress(peer);
    (void)data;
    g_connect_count++;
    g_connect_time = test_time_sec();
    test_mark_connected();

    TEST_LOG("[CONNECTED] %s@%s (#%d, state: %s)",
             PT_GetPeerName(peer), addr, g_connect_count,
             test_state_str(PT_GetPeerState(peer)));

    if (!addr[0] || !has_dot(addr)) {
        TEST_FAIL("PT_GetPeerAddress empty or invalid for connected peer");
    }
}

static void on_disconnected(PT_Peer *peer,
                             PT_DisconnectReason reason,
                             void *data)
{
    (void)data;
    g_disconnect_count++;
    TEST_LOG("[DISCONNECTED] %s (reason: %s, #%d)",
             PT_GetPeerName(peer), test_reason_str(reason),
             g_disconnect_count);

    /* After 2 disconnects, wait for peer-lost */
    if (g_disconnect_count >= 2) {
        TEST_LOG("All lifecycle phases complete.");
        if (!g_waiting_peer_lost) {
            g_waiting_peer_lost = 1;
            g_peer_lost_wait_start = test_time_sec();
            PT_StopAnnouncing(g_ctx);
            TEST_LOG("Waiting for peer-lost timeout...");
        }
    }
}

static int lifecycle_done(void)
{
    return g_connect_count >= 2 && g_disconnect_count >= 2 && g_peers_lost > 0;
}

int main(int argc, char **argv)
{
    const char *name = test_parse_name(argc, argv);
    unsigned long poll_count = 0;
    int passed;

    if (!test_start(&g_ctx, name, "test_lifecycle")) return 1;

    PT_OnPeerDiscovered(g_ctx, on_discovered, NULL);
    PT_OnPeerLost(g_ctx, on_peer_lost, NULL);
    PT_OnConnected(g_ctx, on_connected, NULL);
    PT_OnDisconnected(g_ctx, on_disconnected, NULL);

    if (!test_discover(g_ctx)) return 1;
    test_mark_start();

    while (g_running && test_poll(g_ctx, &poll_count)) {

        /* Disconnect after 5 seconds connected */
        if (g_connect_count > 0 &&
            g_disconnect_count < g_connect_count &&
            g_connect_time > 0 &&
            test_time_sec() - g_connect_time >= 5) {

            PT_Peer *peer = PT_GetPeer(g_ctx, 0);
            if (peer && PT_GetPeerState(peer) == PT_PEER_CONNECTED) {
                TEST_LOG("--- Disconnecting (#%d) ---",
                         g_disconnect_count + 1);
                PT_Disconnect(g_ctx, peer);
            }
        }

        /* Peer-lost wait: exit after peer-lost fires or 20s timeout */
        if (g_waiting_peer_lost) {
            if (g_peers_lost > 0) {
                TEST_LOG("Peer-lost received! Count: %d", g_peers_lost);
                g_running = 0;
            } else if (g_peer_lost_wait_start > 0 &&
                       test_time_sec() - g_peer_lost_wait_start >= 20) {
                TEST_LOG("Peer-lost wait timed out (20s).");
                g_running = 0;
            }
        }

        /* Stop/start discovery phase (after 1st disconnect, before reconnect) */
        if (g_disconnect_count == 1 && !g_stop_phase_done &&
            g_connect_count == g_disconnect_count) {
            if (g_stop_phase_start == 0) {
                TEST_LOG("--- Stop discovery phase ---");
                PT_StopAnnouncing(g_ctx);
                g_stop_phase_start = test_time_sec();
            } else if (test_time_sec() - g_stop_phase_start >= 5) {
                PT_SetName(g_ctx, "Renamed");
                TEST_LOG("Name changed to 'Renamed'");
                test_said("PT_StartDiscovery", PT_StartDiscovery(g_ctx));
                g_stop_phase_done = 1;
                TEST_LOG("Discovery restarted");
            }
        }

        redial();
        test_sleep_ms(16);
    }

    /* Verdict */
    TEST_LOG("=== Summary ===");
    TEST_LOG("Connects: %d, Disconnects: %d",
             g_connect_count, g_disconnect_count);

    passed = test_verdict(lifecycle_done());

    if (passed) {
        TEST_LOG("*** PASS ***");
    } else if (!g_ever_connected) {
        TEST_LOG("*** FAIL: no peer connected ***");
    } else {
        TEST_LOG("*** FAIL: conn=%d disc=%d lost=%d failed=%d ***",
                 g_connect_count, g_disconnect_count, g_peers_lost, g_test_failures);
    }

    PT_Shutdown(g_ctx);
    test_shutdown_logging();
    return passed ? 0 : 1;
}
