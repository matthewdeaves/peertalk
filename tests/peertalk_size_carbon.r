/*
 * As peertalk_size.r, for Carbon builds, which must also say they take
 * high-level events or Mac OS 9 will not open them (see
 * examples/classic/size-carbon.r). Not for other builds: there the Finder
 * would send a quit event that nothing answers.
 */

data 'SIZE' (-1) {
    $"58C0"
    $"00280000"  /* Preferred: 2.5 MB */
    $"00180000"  /* Minimum:   1.5 MB */
};
