/*
 * The SIZE resource: the memory the application asks for. Retro68's default
 * of 1 MB is too small with PeerTalk and the network drivers in.
 */
data 'SIZE' (-1) {
    $"5880"         /* suspend/resume, runs in background, 32-bit clean */
    $"00280000"     /* preferred: 2.5 MB */
    $"00180000"     /* minimum:   1.5 MB */
};
