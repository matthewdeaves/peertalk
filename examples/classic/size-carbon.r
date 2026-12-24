/*
 * The SIZE resource for Carbon builds. As size.r, and it says the program
 * takes high-level events: without that, Mac OS 9 will not open it
 * ("CarbonLib could not start up").
 */
data 'SIZE' (-1) {
    $"58C0"
    $"00280000"     /* preferred: 2.5 MB */
    $"00180000"     /* minimum:   1.5 MB */
};
