/* Apart from the rest of the core: a program that never asks for the
   sentences does not carry them. */
#include "peertalk.h"

const char *PT_ErrorString(PT_Status status)
{
    /* in the order of PT_Status */
    static const char *const said[] = {
        "No error",
        "PeerTalk could not start; its log says why",
        "Not connected to that machine",
        "Could not send: the link is broken or there is no network",
        "PeerTalk was given something it cannot take",
        "No room: too many machines",
        "The send queue is full; try again shortly",
        "Could not connect to that machine",
        "Quitting may wait for the network",
        "Not enough memory",
        "No network: check the network settings",
        "Another program is using a network port PeerTalk needs",
        "PeerTalk is already running in this program",
        "The message is too long"
    };

    if ((unsigned)status >= sizeof(said) / sizeof(said[0])) {
        return "Unknown error";
    }
    return said[status];
}
